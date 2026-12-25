/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "mem/cache/prefetch/fdip.hh"

#include <algorithm>
#include <limits>
#include <utility>

#include "cpu/thread_context.hh"
#include "debug/FDIP.hh"
#include "sim/system.hh"

namespace gem5
{

namespace prefetch
{

namespace
{

constexpr Request::FlagsType kPageAttrFlags =
    Request::SECURE | Request::UNCACHEABLE | Request::STRICT_ORDER;

} // namespace

void
FDIPPrefetcher::PendingTranslation::finish(const Fault &fault,
                                           const RequestPtr &,
                                           ThreadContext *,
                                           BaseMMU::Mode)
{
    owner->onTranslationFinish(this, fault != NoFault);
}

FDIPPrefetcher::FDIPStats::FDIPStats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(hintsQueued, statistics::units::Count::get(),
               "FDIP lines accepted into the translation pipeline"),
      ADD_STAT(hintsDeduplicated, statistics::units::Count::get(),
               "FDIP lines skipped because they were already queued"),
      ADD_STAT(hintsCanceled, statistics::units::Count::get(),
               "FDIP queue entries canceled by a squash, TLB flush, or drain"),
      ADD_STAT(hintsDroppedStale, statistics::units::Count::get(),
               "FDIP bundles rejected due to stale generation"),
      ADD_STAT(s0StalledQueueFull, statistics::units::Count::get(),
               "S0 attempts stalled because the prefetch queue was full"),
      ADD_STAT(s0StalledTranslationFull, statistics::units::Count::get(),
               "S0 attempts stalled because the translation queue was full"),
      ADD_STAT(pfInCache, statistics::units::Count::get(),
               "FDIP lines dropped at S1 because already in cache or MSHR"),
      ADD_STAT(staleFillsDropped, statistics::units::Count::get(),
               "Returned pure-FDIP fills dropped due to stale generation"),
      ADD_STAT(staleMshrsCanceled, statistics::units::Count::get(),
               "Unissued pure-FDIP MSHRs canceled due to stale generation"),
      ADD_STAT(twoPrefetchCases, statistics::units::Count::get(),
               "FDIP bundles accepted by RTL TwoPrefetchCase")
{
    twoPrefetchCases.init(6);
    twoPrefetchCases.subname(0, "Conflict");
    twoPrefetchCases.subname(1, "SameLine");
    twoPrefetchCases.subname(2, "Overlap1");
    twoPrefetchCases.subname(3, "Overlap2");
    twoPrefetchCases.subname(4, "Interleave");
    twoPrefetchCases.subname(5, "SingleTarget");
}

FDIPPrefetcher::FDIPPrefetcher(const FDIPPrefetcherParams &p)
    : Base(p),
      latency(p.latency),
      queueSize(p.queue_size),
      pendingTranslationQueueSize(
          p.max_prefetch_requests_with_pending_translation),
      lookaheadEntries(p.lookahead_entries),
      dropStaleRefill(p.drop_stale_refill),
      globalGeneration(0),
      generations(),
      pendingTranslations(),
      readyQueue(),
      tlbReqEvent([this] { processPendingTranslations(); }, name()),
      stats(this)
{
}

void
FDIPPrefetcher::addTLB(BaseTLB *t, bool functional)
{
    Base::addTLB(t, functional);
    if (t != nullptr) {
        t->addInvalidationCallback([this]() { onTlbInvalidation(); });
    }
}

uint64_t
FDIPPrefetcher::currentGeneration(ThreadID tid) const
{
    const auto it = generations.find(tid);
    const uint64_t tid_gen = (it != generations.end()) ? it->second : 0;
    return std::max(globalGeneration, tid_gen);
}

void
FDIPPrefetcher::advanceGlobalGeneration()
{
    uint64_t next_global = globalGeneration + 1;
    for (const auto &entry : generations) {
        next_global = std::max(next_global, entry.second + 1);
    }
    globalGeneration = next_global;
    for (auto &entry : generations) {
        entry.second = next_global;
    }
}

void
FDIPPrefetcher::onTlbInvalidation()
{
    advanceGlobalGeneration();
    stats.hintsCanceled += squashEntries(std::nullopt, globalGeneration);
}

bool
FDIPPrefetcher::isQueued(const FDIPPrefetchHint &hint) const
{
    const bool in_ready = std::any_of(
        readyQueue.begin(), readyQueue.end(), [&hint](const ReadyEntry &e) {
            return e.tid == hint.tid && e.generation == hint.generation &&
                e.vaddr == hint.vaddr;
        });
    if (in_ready) {
        return true;
    }
    return std::any_of(
        pendingTranslations.begin(), pendingTranslations.end(),
        [&hint](const PendingTranslation &e) {
            return !e.isSquashed && e.tid == hint.tid &&
                e.generation == hint.generation &&
                (e.vaddr == hint.vaddr ||
                 (e.hasCompanion && e.companionVaddr == hint.vaddr));
        });
}

size_t
FDIPPrefetcher::activePendingTranslationLineCount() const
{
    size_t lines = 0;
    for (const auto &entry : pendingTranslations) {
        if (!entry.isSquashed) {
            lines += entry.hasCompanion ? 2 : 1;
        }
    }
    return lines;
}

void
FDIPPrefetcher::enqueueTranslation(const FDIPPrefetchHint &primary,
                                   const FDIPPrefetchHint *companion)
{
    ThreadContext *tc = system->threads[primary.contextId];
    RequestPtr trans_req = std::make_shared<Request>();
    trans_req->setVirt(primary.vaddr, blkSize,
                       Request::INST_FETCH | Request::PREFETCH,
                       requestorId, primary.pc);
    trans_req->setContext(primary.contextId);
    trans_req->setXsMetadata(Request::XsMetadata(PrefetchSourceType::FDIP, 0));

    pendingTranslations.emplace_back(
        this, primary, companion, tc, std::move(trans_req));
    if (!tlbReqEvent.scheduled()) {
        schedule(tlbReqEvent, nextCycle());
    }
}

void
FDIPPrefetcher::processPendingTranslations()
{
    if (tlb == nullptr) {
        return;
    }
    while (true) {
        auto it = std::find_if(
            pendingTranslations.begin(), pendingTranslations.end(),
            [](const PendingTranslation &entry) {
                return !entry.ongoing && !entry.isSquashed;
            });
        if (it == pendingTranslations.end()) {
            break;
        }
        if (!functionalTLB && !tlb->timingRequestReady(it->req)) {
            // Keep the bundle pending while the shared ITLB port is busy.
            // A port conflict is not a translation failure or a stale hint.
            if (!tlbReqEvent.scheduled())
                schedule(tlbReqEvent, nextCycle());
            break;
        }
        it->ongoing = true;
        if (functionalTLB) {
            tlb->translateFunctional(it->req, it->tc, &(*it),
                                     BaseMMU::Execute);
        } else {
            tlb->translateTiming(it->req, it->tc, &(*it), BaseMMU::Execute);
        }
    }
}

bool
FDIPPrefetcher::enqueueTranslatedLine(Addr vaddr, Addr paddr, Addr pc,
                                      ContextID context_id, ThreadID tid,
                                      uint64_t generation,
                                      const RequestPtr &attr_req)
{
    const bool secure = attr_req->isSecure();
    if (inCache(paddr, secure) || inMissQueue(paddr, secure)) {
        stats.pfInCache++;
        DPRINTF(FDIP, "S1 drop already in cache/MSHR vaddr=%#lx paddr=%#lx\n",
                vaddr, paddr);
        return false;
    }
    if (!system->isMemAddr(paddr) ||
        paddr > std::numeric_limits<Addr>::max() - (blkSize - 1) ||
        !system->isMemAddr(paddr + (blkSize - 1)) ||
        attr_req->isUncacheable() ||
        attr_req->isStrictlyOrdered() || attr_req->isLocalAccess()) {
        DPRINTF(FDIP, "S1 drop non-cacheable/invalid vaddr=%#lx paddr=%#lx\n",
                vaddr, paddr);
        return false;
    }
    if (readyQueue.size() >= queueSize) {
        return false;
    }

    const Tick ready_tick = curTick() + clockPeriod() * latency;
    const Request::FlagsType flags =
        static_cast<Request::FlagsType>(attr_req->getFlags()) & kPageAttrFlags;
    auto insert_pos = std::find_if(
        readyQueue.begin(), readyQueue.end(),
        [ready_tick](const ReadyEntry &e) { return e.tick > ready_tick; });
    readyQueue.insert(insert_pos, ReadyEntry{
        ready_tick, vaddr, paddr, pc, context_id, tid, generation, flags});
    return true;
}

void
FDIPPrefetcher::onTranslationFinish(PendingTranslation *entry, bool failed)
{
    auto it = std::find_if(
        pendingTranslations.begin(), pendingTranslations.end(),
        [entry](const PendingTranslation &cand) { return &cand == entry; });
    assert(it != pendingTranslations.end());

    bool enqueued_any = false;
    if (!it->isSquashed && !failed &&
        it->generation >= currentGeneration(it->tid)) {
        const Addr paddr = it->req->getPaddr();
        enqueued_any |= enqueueTranslatedLine(
            it->vaddr, paddr, it->pc, it->contextId, it->tid,
            it->generation, it->req);

        if (it->hasCompanion && !it->req->isLocalAccess()) {
            const Addr comp_paddr =
                pageAddress(paddr) | pageOffset(it->companionVaddr);
            const Request::FlagsType page_flags =
                static_cast<Request::FlagsType>(it->req->getFlags()) &
                kPageAttrFlags;
            RequestPtr comp_req = std::make_shared<Request>();
            comp_req->setVirt(
                it->companionVaddr, blkSize,
                Request::INST_FETCH | Request::PREFETCH | page_flags,
                requestorId, it->companionPC);
            comp_req->setContext(it->contextId);
            comp_req->setPaddr(comp_paddr);
            const Fault comp_fault = (tlb != nullptr && it->tc != nullptr)
                ? tlb->checkPhysicalAccess(comp_req, it->tc, BaseMMU::Execute)
                : NoFault;
            if (comp_fault == NoFault) {
                enqueued_any |= enqueueTranslatedLine(
                    it->companionVaddr, comp_paddr, it->companionPC,
                    it->contextId, it->tid, it->generation, comp_req);
            } else {
                DPRINTF(FDIP,
                        "Companion physical check failed vaddr=%#lx "
                        "paddr=%#lx\n",
                        it->companionVaddr, comp_paddr);
            }
        }
    }

    pendingTranslations.erase(it);
    if (enqueued_any && !readyQueue.empty() && packetReady) {
        packetReady(readyQueue.front().tick);
    }
    if (drainState() == DrainState::Draining && pendingTranslations.empty()) {
        signalDrainDone();
    }
}

size_t
FDIPPrefetcher::squashEntries(std::optional<ThreadID> tid, uint64_t min_gen)
{
    size_t canceled = 0;

    for (auto it = readyQueue.begin(); it != readyQueue.end(); ) {
        if ((!tid || it->tid == *tid) && it->generation < min_gen) {
            it = readyQueue.erase(it);
            ++canceled;
        } else {
            ++it;
        }
    }

    for (auto it = pendingTranslations.begin();
         it != pendingTranslations.end(); ) {
        if (!it->isSquashed && (!tid || it->tid == *tid) &&
            it->generation < min_gen) {
            canceled += it->hasCompanion ? 2 : 1;
            if (it->ongoing) {
                it->isSquashed = true;
                ++it;
            } else {
                it = pendingTranslations.erase(it);
            }
        } else {
            ++it;
        }
    }

    return canceled;
}

Tick
FDIPPrefetcher::nextPrefetchReadyTime() const
{
    return readyQueue.empty() ? MaxTick : readyQueue.front().tick;
}

bool
FDIPPrefetcher::hasPendingPacket()
{
    return !readyQueue.empty() && readyQueue.front().tick <= curTick();
}

PacketPtr
FDIPPrefetcher::getPacket()
{
    while (hasPendingPacket()) {
        const ReadyEntry entry = readyQueue.front();
        readyQueue.pop_front();
        if (entry.generation < currentGeneration(entry.tid)) {
            stats.hintsCanceled++;
            continue;
        }

        RequestPtr req = std::make_shared<Request>(
            entry.vaddr, blkSize,
            Request::PREFETCH | Request::INST_FETCH | entry.flags,
            requestorId, entry.pc, entry.contextId);
        req->setPaddr(entry.paddr);
        req->taskId(context_switch_task_id::Prefetcher);
        Request::XsMetadata xs_meta(PrefetchSourceType::FDIP, 0);
        xs_meta.fdipTid = entry.tid;
        xs_meta.fdipGeneration = entry.generation;
        req->setXsMetadata(xs_meta);

        PacketPtr pkt = new Packet(req, MemCmd::HardPFReq);
        pkt->allocate();
        if (issueStatsAreAtForwarder()) {
            recordPrefetchDequeued(pkt);
        } else {
            recordIssuedPrefetch(pkt);
        }
        DPRINTF(FDIP, "S2 issue tid=%u gen=%llu vaddr=%#lx paddr=%#lx\n",
                entry.tid, static_cast<unsigned long long>(entry.generation),
                entry.vaddr, entry.paddr);
        return pkt;
    }
    return nullptr;
}

bool
FDIPPrefetcher::submitFDIPBundle(const std::vector<FDIPPrefetchHint> &hints)
{
    if (hints.empty() || hints.size() > 2 ||
        tlb == nullptr || system == nullptr ||
        drainState() != DrainState::Running) {
        return false;
    }

    // S0 is an atomic handshake: verify context, generation, and queue
    // capacity for the whole bundle before enqueueing any line. MSHR limits
    // are enforced at S2 so already-cached bundles are not stalled at S0.
    size_t deduplicated = 0;
    std::vector<const FDIPPrefetchHint *> to_enqueue;
    to_enqueue.reserve(hints.size());

    for (const auto &hint : hints) {
        if (hint.contextId == InvalidContextID ||
            hint.contextId >= system->threads.size() ||
            system->threads[hint.contextId] == nullptr) {
            return false;
        }
        if (hint.generation < currentGeneration(hint.tid)) {
            stats.hintsDroppedStale++;
            return false;
        }
        const bool bundle_dup = std::any_of(
            to_enqueue.begin(), to_enqueue.end(), [&hint](const auto *queued) {
                return queued->tid == hint.tid &&
                    queued->generation == hint.generation &&
                    queued->vaddr == hint.vaddr;
            });
        if (bundle_dup || isQueued(hint)) {
            ++deduplicated;
        } else {
            to_enqueue.push_back(&hint);
        }
    }

    const size_t new_lines = to_enqueue.size();
    const bool share_translation = new_lines == 2 &&
        to_enqueue[0]->tid == to_enqueue[1]->tid &&
        to_enqueue[0]->generation == to_enqueue[1]->generation &&
        samePage(to_enqueue[0]->vaddr, to_enqueue[1]->vaddr);
    const size_t new_trans_entries = share_translation ? 1 : new_lines;

    if (new_lines > 0) {
        const size_t reserved_lines =
            readyQueue.size() + activePendingTranslationLineCount();
        if (reserved_lines + new_lines > queueSize) {
            stats.s0StalledQueueFull++;
            return false;
        }
        if (pendingTranslations.size() + new_trans_entries >
            pendingTranslationQueueSize) {
            stats.s0StalledTranslationFull++;
            return false;
        }
    }

    stats.hintsDeduplicated += deduplicated;
    if (share_translation) {
        enqueueTranslation(*to_enqueue[0], to_enqueue[1]);
        stats.hintsQueued += 2;
        DPRINTF(FDIP,
                "S0 accept dual tid=%u ftq=%llu/%llu gen=%llu lines=%#lx,%#lx\n",
                to_enqueue[0]->tid,
                static_cast<unsigned long long>(to_enqueue[0]->ftqId),
                static_cast<unsigned long long>(to_enqueue[1]->ftqId),
                static_cast<unsigned long long>(to_enqueue[0]->generation),
                to_enqueue[0]->vaddr, to_enqueue[1]->vaddr);
    } else {
        for (const auto *hint : to_enqueue) {
            enqueueTranslation(*hint, nullptr);
            stats.hintsQueued++;
            DPRINTF(FDIP,
                    "S0 accept tid=%u ftq=%llu gen=%llu pc=%#lx line=%#lx\n",
                    hint->tid,
                    static_cast<unsigned long long>(hint->ftqId),
                    static_cast<unsigned long long>(hint->generation),
                    hint->pc, hint->vaddr);
        }
    }
    stats.twoPrefetchCases[static_cast<unsigned>(
        hints.front().twoPrefetchCase)]++;
    return true;
}

void
FDIPPrefetcher::squashThread(ThreadID tid)
{
    const uint64_t next_gen = currentGeneration(tid) + 1;
    generations[tid] = next_gen;
    stats.hintsCanceled += squashEntries(tid, next_gen);
}

bool
FDIPPrefetcher::shouldDropStaleFill(const PacketPtr &pkt) const
{
    if (!dropStaleRefill || pkt == nullptr || pkt->req == nullptr ||
        !pkt->req->hasXsMetadata()) {
        return false;
    }
    const auto &meta = pkt->req->getXsMetadata();
    if (meta.prefetchSource != PrefetchSourceType::FDIP) {
        return false;
    }
    return meta.fdipGeneration < currentGeneration(meta.fdipTid);
}

void
FDIPPrefetcher::notifyStaleFillDropped()
{
    stats.staleFillsDropped++;
}

void
FDIPPrefetcher::notifyStaleMshrCanceled()
{
    stats.staleMshrsCanceled++;
}

DrainState
FDIPPrefetcher::drain()
{
    advanceGlobalGeneration();
    stats.hintsCanceled += squashEntries(std::nullopt, globalGeneration);
    if (tlbReqEvent.scheduled()) {
        deschedule(tlbReqEvent);
    }
    if (pendingTranslations.empty()) {
        return DrainState::Drained;
    }
    return DrainState::Draining;
}

} // namespace prefetch
} // namespace gem5
