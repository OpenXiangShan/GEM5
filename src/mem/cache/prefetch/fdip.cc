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
      enableFtq(p.enable_fdip_ftq),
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
    if (t && std::find(subscribedTlbs.begin(), subscribedTlbs.end(), t) ==
             subscribedTlbs.end()) {
        subscribedTlbs.push_back(t);
        t->addInvalidationCallback([this, t] {
            if (!filterActiveTlb || tlb == t) {
                onTlbInvalidation();
            }
        });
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
    cancelExternal(std::nullopt, std::nullopt);
    inflightWaiters.clear();
}

bool
FDIPPrefetcher::isQueued(const FDIPPrefetchHint &hint) const
{
    const auto matches = [&hint](const FDIPPrefetchHint &meta) {
        return !meta.externalId && meta.tid == hint.tid &&
               meta.generation == hint.generation && meta.vaddr == hint.vaddr;
    };
    return std::any_of(readyQueue.begin(), readyQueue.end(),
        [&](const ReadyEntry &entry) { return matches(entry.meta); }) ||
        std::any_of(pendingTranslations.begin(), pendingTranslations.end(),
        [&](const PendingTranslation &entry) {
            return !entry.isSquashed &&
                ((entry.primaryLive && matches(entry.primaryMeta)) ||
                 (entry.companionMeta && matches(*entry.companionMeta)));
        }) ||
        std::any_of(inflightWaiters.begin(), inflightWaiters.end(),
        [&](const InflightLine &entry) { return matches(entry.meta); });
}

bool
FDIPPrefetcher::attachContexts(const FDIPPrefetchHint &hint)
{
    const auto attach = [&hint](FDIPPrefetchHint &meta) {
        if (meta.externalId || meta.tid != hint.tid ||
            meta.generation != hint.generation || meta.vaddr != hint.vaddr) {
            return false;
        }
        for (const auto &context : hint.contexts) {
            auto &contexts = meta.contexts;
            auto duplicate = std::find_if(contexts.begin(), contexts.end(),
                [&](const auto &c) { return c.pathSeq == context.pathSeq; });
            if (duplicate == contexts.end()) {
                contexts.push_back(context);
            }
        }
        return true;
    };
    for (auto &entry : pendingTranslations) {
        if (!entry.isSquashed &&
            ((entry.primaryLive && attach(entry.primaryMeta)) ||
             (entry.companionMeta && attach(*entry.companionMeta)))) {
            return true;
        }
    }
    for (auto &entry : readyQueue) {
        if (attach(entry.meta)) {
            return true;
        }
    }
    for (auto &entry : inflightWaiters) {
        if (attach(entry.meta)) {
            return true;
        }
    }
    return false;
}

size_t
FDIPPrefetcher::ordinaryReadyCount() const
{
    if (!lineObserver && externalWaiters.empty()) {
        return readyQueue.size();
    }
    return std::count_if(readyQueue.begin(), readyQueue.end(),
        [](const ReadyEntry &entry) { return !entry.meta.highPriorityProbe; });
}

bool
FDIPPrefetcher::isLive(const FDIPPrefetchHint &meta) const
{
    if (meta.externalId) {
        const auto it = externalWaiters.find(meta.externalId);
        const auto epoch = externalAlgoEpoch.find(meta.tid);
        return it != externalWaiters.end() && epoch != externalAlgoEpoch.end()
            && it->second.epoch == epoch->second;
    }
    return meta.generation >= currentGeneration(meta.tid);
}

size_t
FDIPPrefetcher::activePendingTranslationLineCount() const
{
    size_t lines = 0;
    for (const auto &entry : pendingTranslations) {
        if (!entry.isSquashed && !entry.primaryMeta.highPriorityProbe) {
            lines += entry.primaryLive + entry.companionMeta.has_value();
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
FDIPPrefetcher::enqueueTranslatedLine(FDIPPrefetchHint meta, Addr paddr,
                                      const RequestPtr &attr_req)
{
    const bool secure = attr_req->isSecure();
    const bool tracked = meta.externalId || !meta.contexts.empty();
    const bool cached = inCache(paddr, secure);
    const bool pending = inMissQueue(paddr, secure);
    if (!tracked && (cached || pending)) {
        stats.pfInCache++;
        return false;
    }
    if (!system->isMemAddr(paddr) ||
        paddr > std::numeric_limits<Addr>::max() - (blkSize - 1) ||
        !system->isMemAddr(paddr + (blkSize - 1)) ||
        attr_req->isUncacheable() ||
        attr_req->isStrictlyOrdered() || attr_req->isLocalAccess()) {
        DPRINTF(FDIP, "S1 drop non-cacheable/invalid vaddr=%#lx paddr=%#lx\n",
                meta.vaddr, paddr);
        finishExternal(meta.externalId, Completion::Failed);
        return false;
    }
    if (cached || pending) {
        stats.pfInCache++;
        inflightWaiters.push_back({paddr, secure, std::move(meta)});
        if (cached) {
            completeLine(paddr, secure, true, false, true);
        }
        return false;
    }
    if (!meta.highPriorityProbe && ordinaryReadyCount() >= queueSize) {
        finishExternal(meta.externalId, Completion::Failed);
        return false;
    }

    const Tick ready_tick = curTick() + clockPeriod() * latency;
    const Request::FlagsType flags =
        static_cast<Request::FlagsType>(attr_req->getFlags()) & kPageAttrFlags;
    auto insert_pos = std::find_if(
        readyQueue.begin(), readyQueue.end(),
        [ready_tick](const ReadyEntry &e) { return e.tick > ready_tick; });
    readyQueue.insert(insert_pos, {ready_tick, paddr, flags, std::move(meta)});
    return true;
}

void
FDIPPrefetcher::onTranslationFinish(PendingTranslation *entry, bool failed)
{
    auto it = std::find_if(
        pendingTranslations.begin(), pendingTranslations.end(),
        [entry](const PendingTranslation &cand) { return &cand == entry; });
    assert(it != pendingTranslations.end());
    auto completed = std::move(*it);
    pendingTranslations.erase(it);

    bool enqueued = false;
    if (!completed.isSquashed && !failed) {
        const Addr paddr = completed.req->getPaddr();
        if (completed.primaryLive && isLive(completed.primaryMeta)) {
            enqueued |= enqueueTranslatedLine(
                std::move(completed.primaryMeta), paddr, completed.req);
        }
        if (completed.companionMeta && isLive(*completed.companionMeta) &&
            !completed.req->isLocalAccess()) {
            auto &meta = *completed.companionMeta;
            const Addr comp_paddr =
                pageAddress(paddr) | pageOffset(meta.vaddr);
            const Request::FlagsType flags =
                static_cast<Request::FlagsType>(completed.req->getFlags()) &
                kPageAttrFlags;
            auto req = std::make_shared<Request>();
            req->setVirt(meta.vaddr, blkSize,
                         Request::INST_FETCH | Request::PREFETCH | flags,
                         requestorId, meta.pc);
            req->setContext(meta.contextId);
            req->setPaddr(comp_paddr);
            if (tlb && tlb->checkPhysicalAccess(
                    req, completed.tc, BaseMMU::Execute) == NoFault) {
                enqueued |= enqueueTranslatedLine(
                    std::move(meta), comp_paddr, req);
            }
        }
    } else if (failed) {
        finishExternal(completed.primaryMeta.externalId, Completion::Failed);
    }
    if (enqueued && !readyQueue.empty() && packetReady) {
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
        if (!it->meta.externalId && (!tid || it->meta.tid == *tid) &&
            it->meta.generation < min_gen) {
            it = readyQueue.erase(it);
            ++canceled;
        } else {
            ++it;
        }
    }

    for (auto it = pendingTranslations.begin();
         it != pendingTranslations.end(); ) {
        if (!it->primaryMeta.externalId && !it->isSquashed &&
            (!tid || it->primaryMeta.tid == *tid) &&
            it->primaryMeta.generation < min_gen) {
            canceled += it->primaryLive + it->companionMeta.has_value();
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

    inflightWaiters.remove_if([&](const InflightLine &line) {
        return !line.meta.externalId && (!tid || line.meta.tid == *tid) &&
               line.meta.generation < min_gen;
    });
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
        auto it = readyQueue.begin();
        if (!externalWaiters.empty()) {
            const auto high = std::find_if(
                readyQueue.begin(), readyQueue.end(),
                [](const ReadyEntry &entry) {
                    return entry.tick <= curTick() &&
                           entry.meta.highPriorityProbe;
                });
            if (high != readyQueue.end()) {
                it = high;
            }
        }
        auto entry = std::move(*it);
        readyQueue.erase(it);
        const auto &meta = entry.meta;
        if (!isLive(meta)) {
            stats.hintsCanceled++;
            continue;
        }

        RequestPtr req = std::make_shared<Request>(
            meta.vaddr, blkSize,
            Request::PREFETCH | Request::INST_FETCH | entry.flags,
            requestorId, meta.pc, meta.contextId);
        req->setPaddr(entry.paddr);
        req->taskId(context_switch_task_id::Prefetcher);
        Request::XsMetadata xs_meta(PrefetchSourceType::FDIP, 0);
        xs_meta.fdipTid = meta.tid;
        xs_meta.fdipGeneration = meta.generation;
        xs_meta.fdipTrackedPrefetch = meta.externalId != 0 || meta.pathSeq != 0;
        req->setXsMetadata(xs_meta);

        PacketPtr pkt = new Packet(req, MemCmd::HardPFReq);
        pkt->allocate();
        if (issueStatsAreAtForwarder()) {
            recordPrefetchDequeued(pkt);
        } else {
            recordIssuedPrefetch(pkt);
        }
        DPRINTF(FDIP, "S2 issue tid=%u gen=%llu vaddr=%#lx paddr=%#lx\n",
                meta.tid, static_cast<unsigned long long>(meta.generation),
                meta.vaddr, entry.paddr);
        if (meta.externalId || !meta.contexts.empty()) {
            inflightWaiters.push_back({
                entry.paddr, req->isSecure(), std::move(entry.meta)});
        }
        return pkt;
    }
    return nullptr;
}

bool
FDIPPrefetcher::submitFDIPBundle(const std::vector<FDIPPrefetchHint> &hints)
{
    if (!enableFtq || hints.empty() || hints.size() > 2 ||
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
            ordinaryReadyCount() + activePendingTranslationLineCount();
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
        auto primary = *to_enqueue[0];
        auto companion = *to_enqueue[1];
        primary.contexts.clear();
        companion.contexts.clear();
        enqueueTranslation(primary, &companion);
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
            auto meta = *hint;
            meta.contexts.clear();
            enqueueTranslation(meta, nullptr);
            stats.hintsQueued++;
            DPRINTF(FDIP,
                    "S0 accept tid=%u ftq=%llu gen=%llu pc=%#lx line=%#lx\n",
                    hint->tid,
                    static_cast<unsigned long long>(hint->ftqId),
                    static_cast<unsigned long long>(hint->generation),
                    hint->pc, hint->vaddr);
        }
    }
    for (const auto &hint : hints) {
        if (!hint.contexts.empty()) {
            attachContexts(hint);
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
    cancelExternal(tid, std::nullopt);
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
    for (const auto &line : inflightWaiters) {
        if (line.paddr == pkt->getBlockAddr(blkSize) &&
            line.secure == pkt->isSecure() && isLive(line.meta)) {
            return false;
        }
    }
    if (meta.fdipTrackedPrefetch) {
        return true;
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

void
FDIPPrefetcher::setLineObserver(InstPrefetchLineObserver *observer)
{
    if (lineObserver != observer) {
        cancelExternal(std::nullopt, std::nullopt);
        inflightWaiters.clear();
        lineObserver = observer;
    }
}

uint64_t
FDIPPrefetcher::submitExternalInstPrefetch(const ExternalInstPrefetchReq &req)
{
    if (!lineObserver || cancelingExternal || !system || !tlb ||
        drainState() != DrainState::Running || externalWaiters.size() >= 48 ||
        req.contextId >= system->threads.size() ||
        !system->threads[req.contextId] || req.vaddr % blkSize != 0) {
        return 0;
    }
    if (!req.highPriorityProbe &&
        (ordinaryReadyCount() + activePendingTranslationLineCount() >=
            queueSize || pendingTranslations.size() >=
            pendingTranslationQueueSize)) {
        return 0;
    }
    panic_if(nextExternalId == UINT64_MAX, "FDIP request ID exhausted");
    FDIPPrefetchHint hint;
    hint.externalId = ++nextExternalId;
    hint.highPriorityProbe = req.highPriorityProbe;
    hint.tid = req.tid;
    hint.ftqId = req.ftqId;
    hint.generation = externalAlgoEpoch[req.tid];
    hint.contextId = req.contextId;
    hint.vaddr = req.vaddr;
    hint.pc = req.pc;
    externalWaiters.emplace(hint.externalId,
                            ExternalWaiter{req, hint.generation});
    enqueueTranslation(hint, nullptr);
    return hint.externalId;
}

void
FDIPPrefetcher::finishExternal(uint64_t id, Completion result, Addr paddr,
                               bool secure, bool hit)
{
    auto node = externalWaiters.extract(id);
    if (node.empty() || !lineObserver) {
        return;
    }
    const auto &req = node.mapped().req;
    switch (result) {
      case Completion::Ready:
        lineObserver->onReady(id, req, paddr, secure, hit);
        break;
      case Completion::Failed:
        lineObserver->onFailed(id, req);
        break;
      case Completion::Canceled:
        lineObserver->onCanceled(id, req);
        break;
    }
}

void
FDIPPrefetcher::cancelExternal(std::optional<ThreadID> tid,
                              std::optional<uint64_t> keep)
{
    std::vector<std::pair<uint64_t, ExternalInstPrefetchReq>> canceled;
    for (auto it = externalWaiters.begin(); it != externalWaiters.end();) {
        const auto &[id, waiter] = *it;
        if ((!tid || waiter.req.tid == *tid) &&
            (!keep || waiter.req.ftqId > *keep)) {
            canceled.emplace_back(id, waiter.req);
            it = externalWaiters.erase(it);
        } else {
            ++it;
        }
    }
    for (auto &[thread, epoch] : externalAlgoEpoch) {
        if (!tid || thread == *tid) {
            ++epoch;
        }
    }
    for (auto &[id, waiter] : externalWaiters) {
        waiter.epoch = externalAlgoEpoch.at(waiter.req.tid);
    }
    const auto dead = [&](const FDIPPrefetchHint &meta) {
        return meta.externalId && !isLive(meta);
    };
    readyQueue.remove_if([&](const ReadyEntry &e) { return dead(e.meta); });
    inflightWaiters.remove_if(
        [&](const InflightLine &line) { return dead(line.meta); });
    pendingTranslations.remove_if([&](PendingTranslation &entry) {
        if (!dead(entry.primaryMeta)) {
            return false;
        }
        entry.isSquashed = true;
        return !entry.ongoing;
    });
    if (lineObserver) {
        const bool already_canceling = cancelingExternal;
        cancelingExternal = true;
        auto *observer = lineObserver;
        for (const auto &[id, req] : canceled) {
            observer->onCanceled(id, req);
        }
        cancelingExternal = already_canceling;
    }
}

void
FDIPPrefetcher::failExternalInstPrefetch(uint64_t id)
{
    readyQueue.remove_if(
        [id](const ReadyEntry &e) { return e.meta.externalId == id; });
    inflightWaiters.remove_if(
        [id](const InflightLine &line) { return line.meta.externalId == id; });
    pendingTranslations.remove_if([id](PendingTranslation &entry) {
        if (entry.primaryMeta.externalId != id) {
            return false;
        }
        entry.isSquashed = true;
        return !entry.ongoing;
    });
    finishExternal(id, Completion::Failed);
}

void
FDIPPrefetcher::squashExternalThread(ThreadID tid, uint64_t keepThroughFtqId)
{
    cancelExternal(tid, keepThroughFtqId);
}

void
FDIPPrefetcher::squashAfterFtqId(ThreadID tid, uint64_t keepFtqId,
                                uint64_t keepPathSeq)
{
    const auto trim = [&](FDIPPrefetchHint &meta) {
        if (meta.externalId || meta.tid != tid) {
            return false;
        }
        auto &contexts = meta.contexts;
        contexts.erase(std::remove_if(contexts.begin(), contexts.end(),
            [&](const FdipTargetContext &c) {
                return c.ftqId > keepFtqId || c.pathSeq > keepPathSeq;
            }), contexts.end());
        return contexts.empty() &&
            (meta.ftqId > keepFtqId || meta.pathSeq > keepPathSeq);
    };
    pendingTranslations.remove_if([&](PendingTranslation &entry) {
        entry.primaryLive &= !trim(entry.primaryMeta);
        if (entry.companionMeta && trim(*entry.companionMeta)) {
            entry.companionMeta.reset();
        }
        if (entry.primaryLive || entry.companionMeta) {
            return false;
        }
        entry.isSquashed = true;
        return !entry.ongoing;
    });
    readyQueue.remove_if([&](ReadyEntry &e) { return trim(e.meta); });
    inflightWaiters.remove_if(
        [&](InflightLine &line) { return trim(line.meta); });
}

void
FDIPPrefetcher::completeLine(Addr paddr, bool secure, bool resident,
                             bool pure, bool hit)
{
    paddr = blockAddress(paddr);
    std::list<InflightLine> completed;
    for (auto it = inflightWaiters.begin(); it != inflightWaiters.end();) {
        const auto current = it++;
        if (current->paddr == paddr && current->secure == secure) {
            completed.splice(completed.end(), inflightWaiters, current);
        }
    }
    auto *observer = lineObserver;
    if (!observer) {
        return;
    }

    using ExternalCompletion = std::pair<uint64_t, ExternalInstPrefetchReq>;
    std::vector<ExternalCompletion> external;
    std::vector<FdipTargetContext> contexts;
    for (auto &line : completed) {
        auto &meta = line.meta;
        if (!isLive(meta)) {
            continue;
        }
        if (meta.externalId) {
            auto waiter = externalWaiters.extract(meta.externalId);
            external.emplace_back(meta.externalId, waiter.mapped().req);
        } else {
            contexts.insert(contexts.end(), meta.contexts.begin(),
                            meta.contexts.end());
        }
    }
    std::stable_sort(contexts.begin(), contexts.end(),
        [](const FdipTargetContext &a, const FdipTargetContext &b) {
            return a.ftqId < b.ftqId;
        });
    if (resident && !hit) {
        for (const auto &context : contexts) {
            observer->onPrefetchFill(context, paddr, secure, pure);
        }
        for (const auto &[id, req] : external) {
            observer->onPrefetchFill(req, paddr, secure, pure);
        }
    }
    if (resident) {
        for (const auto &context : contexts) {
            observer->onFdipLine(context, paddr, secure, hit);
        }
    }
    for (const auto &[id, req] : external) {
        if (resident) {
            observer->onReady(id, req, paddr, secure, hit);
        } else {
            observer->onFailed(id, req);
        }
    }
}

void
FDIPPrefetcher::notifyLineFill(Addr paddr, bool secure, bool resident,
                               bool pure)
{
    completeLine(paddr, secure, resident, pure, false);
}

void
FDIPPrefetcher::notifyPrefetchAdmitResult(PacketPtr pkt,
                                        PrefetchAdmitStatus status)
{
    if (!lineObserver) {
        return;
    }
    if (status == PrefetchAdmitStatus::HitInCache) {
        completeLine(pkt->getAddr(), pkt->isSecure(), true, false, true);
    } else if (status == PrefetchAdmitStatus::HitInWB ||
               status == PrefetchAdmitStatus::MshrFull) {
        completeLine(pkt->getAddr(), pkt->isSecure(), false, false, false);
    }
}

void
FDIPPrefetcher::notifyStaleFillDropped(Addr paddr, bool secure)
{
    notifyStaleFillDropped();
    notifyPrefetchFailed(paddr, secure);
}

void
FDIPPrefetcher::notifyStaleMshrCanceled(Addr paddr, bool secure)
{
    notifyStaleMshrCanceled();
    notifyPrefetchFailed(paddr, secure);
}

void
FDIPPrefetcher::notifyPrefetchFailed(Addr paddr, bool secure)
{
    completeLine(paddr, secure, false, false, false);
}

DrainState
FDIPPrefetcher::drain()
{
    advanceGlobalGeneration();
    stats.hintsCanceled += squashEntries(std::nullopt, globalGeneration);
    cancelExternal(std::nullopt, std::nullopt);
    inflightWaiters.clear();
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
