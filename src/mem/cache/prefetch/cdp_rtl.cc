/*
 * Copyright (c) 2026 Institute of Computing Technology, CAS
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "mem/cache/prefetch/cdp_rtl.hh"

#include <algorithm>
#include <cstring>

#include "base/logging.hh"
#include "mem/cache/prefetch/cdp.hh"
#include "sim/byteswap.hh"

namespace gem5::prefetch
{

CDPRtl::CDPRtl(CDP &o, const CDPParams &p)
    : owner(o), banks(p.rtl_banks), degree(p.degree),
      readOnly(p.rtl_read_only), period(o.clockPeriod()),
      event([this] { cycle(); }, o.name() + ".rtlCycle"),
      detectQueues(banks), detectInputs(banks), trainInputs(banks), stats(&o)
{
    fatal_if(!banks || banks > 64 || (banks & (banks - 1)),
             "CDP rtl_banks must be a power of two in [1, 64]");
    fatal_if(degree < 1 || degree > 8, "CDP degree must be in [1, 8]");
    fatal_if(p.use_dynamic_degree || p.use_accuracy_dependent_alignment ||
             p.enable_coordinate, "RTL CDP profile requires fixed degree "
             "and hardware pointer alignment");
}

CDPRtl::Context
CDPRtl::context(const PacketPtr &pkt) const
{
    return {pkt->req->hasContextId() ? pkt->req->contextId() : 0,
            pkt->req->hasPC() ? pkt->req->getPC() : 0, pkt->isSecure()};
}

void
CDPRtl::wake()
{
    if (!event.scheduled())
        owner.schedule(event, owner.nextCycle());
}

bool
CDPRtl::active() const
{
    if (!vpnQueue.empty() || !filterQueue.empty() || !vpnPipe.empty() ||
        !filterPipe.empty() || !detectPipe.empty() || !tlbPipe.empty() ||
        !sendPipe.empty() || tlbStage || !tlbPages.empty() ||
        refreshPending || filterStage || output)
        return true;
    for (const auto &q : detectQueues) {
        if (!q.empty())
            return true;
    }
    for (const auto &q : degreeQueues) {
        if (!q.empty())
            return true;
    }
    for (const auto &in : detectInputs) {
        if (in)
            return true;
    }
    for (const auto &in : trainInputs) {
        if (in)
            return true;
    }
    for (const auto &e : sent) {
        if (e.valid)
            return true;
    }
    return false;
}

void
CDPRtl::access(const PacketPtr &pkt, bool miss)
{
    // MainPipe Acquire/Get probes; Prefetcher.scala applies the source gate.
    // L2 hints, releases, instruction traffic and writebacks do not train.
    if ((!pkt->isRead() && !pkt->isUpgrade()) || pkt->req->isInstFetch() ||
        pkt->req->isUncacheable() || pkt->req->isCacheMaintenance() ||
        pkt->cmd.isSWPrefetch() || pkt->cmd.isHWPrefetch() ||
        pkt->req->requestorId() == owner.parentRid)
        return;

    const auto metadata = miss ? Request::XsMetadata{} :
        owner.cache->getHitBlkXsMetadata(pkt);
    // Inclusive L1 data misses use ReadShared/ReadEx, corresponding to an
    // AcquireBlock/GrantData transaction. Instruction and PTW Gets do not
    // supply hit data to CDP. A PA-only L1 data prefetch still can.
    const bool data_acquire = pkt->cmd == MemCmd::ReadSharedReq ||
                              pkt->cmd == MemCmd::ReadExReq;
    if (!miss && data_acquire &&
        (pkt->req->hasVaddr() || pkt->req->isPrefetch()) &&
        (metadata.prefetchSource == PrefetchSourceType::CDP ||
         metadata.prefetchSource == HWP_BOP ||
         metadata.prefetchSource == PrefetchSourceType::HWP_PBOP ||
         metadata.prefetchSource == SPht)) {
        auto detect_metadata = metadata;
        if (!owner.hasBeenPrefetched(pkt->getAddr(), pkt->isSecure()))
            detect_metadata.prefetchSource = PF_NONE;
        if (!pkt->req->hasVaddr())
            ++stats.detectHitNoVA;
        detect(pkt, true, detect_metadata);
    }

    const unsigned bank = (pkt->getAddr() >> 6) & (banks - 1);
    if (pkt->req->isPrefetch()) {
        // Prefetcher.scala excludes L1DataPrefetch after bank arbitration,
        // even though the same access can supply a hit/refill data trigger.
        ++stats.trainSourceFiltered;
        input(bank, {});
        return;
    }
    if (!pkt->req->hasVaddr()) {
        // Physical PTW/coherence Gets have no needHint virtual-address train.
        ++stats.trainNoVA;
        return;
    }
    ++stats.trainInput;
    (miss ? stats.trainMiss : stats.trainHit)++;
    ++stats.trainSources[metadata.prefetchSource];
    TrainInput train;
    train.vpn = VpnTrain{pkt->req->getVaddr(),
        !miss && metadata.prefetchSource == PrefetchSourceType::CDP};
    if (!miss)
        train.filter = FilterTrain{pkt->getAddr(), true};
    input(bank, train);
    wake();
}

void
CDPRtl::fill(const PacketPtr &pkt)
{
    // MainPipe selects GrantData and HintAck refills, not AccessAckData
    // from instruction/PTW Gets. Walker requests are physical and do not
    // carry PREFETCH; L1 data requests retain VA, or PREFETCH for PA-only PF.
    if (!pkt->hasData()) {
        ++stats.refillNoDataFiltered;
        return;
    }
    if (pkt->req->isInstFetch()) {
        ++stats.refillInstFiltered;
        return;
    }
    if (!pkt->req->hasVaddr() && !pkt->req->isPrefetch()) {
        ++stats.refillGetFiltered;
        return;
    }
    detect(pkt, false, owner.cache->getHitBlkXsMetadata(pkt));
}

void
CDPRtl::unused(Addr paddr)
{
    TrainInput train;
    train.filter = FilterTrain{paddr, false};
    input((paddr >> 6) & (banks - 1), train);
}

void
CDPRtl::input(unsigned bank, TrainInput train)
{
    if (trainInputs[bank]) {
        ++stats.trainPortDrop;
    } else {
        trainInputs[bank] = std::move(train);
    }
    wake();
}

void
CDPRtl::acceptTrain(bool vpn_full, bool filter_full)
{
    uint64_t valid = 0;
    for (unsigned bank = 0; bank < banks; ++bank) {
        if (trainInputs[bank])
            valid |= uint64_t(1) << bank;
    }
    const uint64_t chosen = trainArbiter.choose(valid);
    for (unsigned bank = 0; bank < banks; ++bank) {
        auto &in = trainInputs[bank];
        if (!in)
            continue;
        if (!(chosen & (uint64_t(1) << bank))) {
            ++stats.trainArbDrop;
        } else {
            if (in->vpn) {
                if (vpn_full) {
                    ++stats.vpnTrainDrop;
                } else {
                    vpnQueue.push_back(*in->vpn);
                    ++stats.vpnTrainAccept;
                }
            }
            if (in->filter) {
                if (filter_full) {
                    ++stats.filterTrainDrop;
                } else {
                    filterQueue.push_back(*in->filter);
                    ++stats.filterTrainAccept;
                }
            }
        }
        in.reset();
    }
}

void
CDPRtl::detect(const PacketPtr &pkt, bool hit, Request::XsMetadata metadata)
{
    ++stats.detectProbeInput;
    const auto *data = owner.cache->findBlock(pkt->getAddr(), pkt->isSecure());
    if (!data)
        return;
    const unsigned bank = (pkt->getAddr() >> 6) & (banks - 1);
    auto &input = detectInputs[bank];
    if (input) {
        ++stats.detectPortDrop;
        // MainPipe chooses its hit data ahead of simultaneous refill data.
        if ((*input)[0].trigger.hit || !hit)
            return;
    }
    const Candidate trigger{0, unsigned(metadata.prefetchDepth),
                            metadata.prefetchSource, hit, context(pkt)};
    std::array<HalfLine, 2> halves;
    for (unsigned half = 0; half < 2; ++half) {
        halves[half].trigger = trigger;
        for (unsigned i = 0; i < 4; ++i) {
            uint64_t word;
            std::memcpy(&word, data + (half * 4 + i) * 8, sizeof(word));
            halves[half].words[i] = owner.byteOrder == ByteOrder::little ?
                letoh(word) : betoh(word);
        }
    }
    input = halves;
    wake();
}

void
CDPRtl::acceptDetect(const std::array<unsigned, 64> &old_sizes)
{
    for (unsigned bank = 0; bank < banks; ++bank) {
        auto &input = detectInputs[bank];
        if (!input)
            continue;
        const auto &c = (*input)[0].trigger;
        ++stats.detectInput;
        (c.hit ? stats.detectHit : stats.detectRefill)++;
        ++stats.detectSources[c.source];
        const bool eligible = c.hit ?
            c.source == PrefetchSourceType::CDP &&
            (c.depth == 1 || c.depth == 3) : c.depth < 1;
        if (eligible) {
            ++stats.detectEligible;
            const auto admission = cdp_rtl::queueAdmission(old_sizes[bank], 2, 2);
            stats.detectQueueDrop += admission.notReady;
            stats.detectPartialLost += admission.prefixLost;
            if (admission.committed) {
                detectQueues[bank].push_back((*input)[0]);
                detectQueues[bank].push_back((*input)[1]);
            }
        }
        input.reset();
    }
}

void
CDPRtl::trainVpn()
{
    if (vpnQueue.empty())
        return;
    const auto &head = vpnQueue.front();
    const auto key = VpnKey::decode(head.addr);
    for (const auto &task : vpnPipe) {
        if (task.update.key.sameMain(key)) {
            ++stats.vpnHazard;
            return;
        }
    }
    if (head.addr >> 48)
        addressBits = 57;
    else if ((head.addr >> 39) && addressBits < 48)
        addressBits = 48;
    vpnPipe.push_back({curTick() + 4 * period,
        {key, 0, head.hitCdp, VpnTable::Allocation::Main}});
    vpnQueue.pop_front();
}

bool
CDPRtl::trainFilter()
{
    if (!filterStage)
        return false;
    const auto &head = *filterStage;
    auto snapshot = filter.read(head.addr);
    const bool write = filter.prepare(head.addr, head.used, snapshot).write;
    filterPipe.push_back({curTick() + 2 * period, head.addr, head.used,
                          write, std::move(snapshot)});
    filterStage.reset();
    return true;
}

void
CDPRtl::stageFilterTrain()
{
    // FtTrainPipeline holds s1 across read-port stalls. A FIFO dequeue
    // enters that register; it cannot query the SRAM at the same edge.
    if (filterStage || filterQueue.empty())
        return;
    const auto &head = filterQueue.front();
    for (const auto &task : filterPipe) {
        if (FilterTable::index(task.addr) == FilterTable::index(head.addr) &&
            FilterTable::tag(task.addr) == FilterTable::tag(head.addr))
            return;
    }
    filterStage = head;
    filterQueue.pop_front();
}

void
CDPRtl::Translation::markDelayed()
{
    delayed = true;
    owner.response(request, true, false);
}

void
CDPRtl::Translation::finish(const Fault &fault, const RequestPtr &req,
                            ThreadContext *tc, BaseMMU::Mode mode)
{
    if (!delayed)
        owner.response(req, false, fault != NoFault);
    delete this;
}

void
CDPRtl::response(const RequestPtr &req, bool miss, bool failed)
{
    // Miss is visible at s2; PA/PMP success/failure is visible at s3.
    tlbPipe.push_back({curTick() + (miss ? 1 : 2) * period,
        req->getVaddr() >> 12, req->contextId(),
        !miss && !failed ? req->getPaddr() >> 12 : 0, miss, failed});
    if (miss)
        ++stats.tlbMiss;
    wake();
}

void
CDPRtl::translate(const TlbRequest &entry)
{
    const auto &c = entry.candidate;
    auto req = std::make_shared<Request>();
    req->setVirt(c.vaddr, 8, Request::PREFETCH, owner.parentRid, c.context.pc);
    req->setContext(c.context.id);
    req->setPFSource(PrefetchSourceType::CDP);
    req->setPFDepth(c.depth);
    req->setXsMetadata(Request::XsMetadata(PrefetchSourceType::CDP, c.depth));
    if (c.context.secure)
        req->setFlags(Request::SECURE);
    ++stats.tlbRequest;
    if (entry.retry)
        ++stats.tlbRetry;
    BaseTLB *target = owner.prefetchTlb ? owner.prefetchTlb : owner.tlb;
    fatal_if(!target, "RTL CDP requires a registered timing TLB");
    target->translateTiming(req, owner.system->threads[c.context.id],
                           new Translation(*this, req), BaseMMU::Read);
}

void
CDPRtl::issue()
{
    // The s1 request register holds its payload across external TLB stalls.
    while (!tlbPages.empty() && tlbPages.front().until < curTick())
        tlbPages.pop_front();
    if (tlbStage) {
        if (!owner.rtlTlbGrant || owner.rtlTlbGrant()) {
            const auto &c = tlbStage->candidate;
            tlbPages.push_back({c.vaddr >> 12, c.context.id,
                                curTick() + 2 * period});
            translate(*tlbStage);
            tlbStage.reset();
        } else {
            ++stats.tlbPortBlocked;
        }
    }
    if (!tlbStage) {
        uint16_t valid = 0;
        for (unsigned i = 0; i < sent.size(); ++i) {
            const auto &e = sent[i];
            if (!e.valid || e.physical || e.retryAt > curTick() ||
                e.availableAt > curTick())
                continue;
            const bool conflict = std::any_of(tlbPages.begin(), tlbPages.end(),
                [&](const auto &p) {
                    return p.vpage == (e.candidate.vaddr >> 12) &&
                           p.context == e.candidate.context.id;
                });
            if (!conflict)
                valid |= 1U << i;
        }
        const auto chosen = tlbArbiter.select(valid);
        if (chosen) {
            const auto &e = sent[__builtin_ctz(unsigned(chosen))];
            tlbStage = TlbRequest{e.candidate, e.retry};
            tlbArbiter.accept(valid, chosen);
        }
    }

    uint16_t valid = 0;
    for (unsigned i = 0; i < sent.size(); ++i) {
        const auto &e = sent[i];
        if (e.valid && e.physical && !e.inflight &&
            e.availableAt <= curTick() && !(output && output->slot == i))
            valid |= 1U << i;
    }
    // FilterTable is single-ported. Its writes take priority over queries;
    // train and send reads alternate when both can progress.
    const bool write = std::any_of(filterPipe.begin(), filterPipe.end(),
        [](const auto &t) { return t.due == curTick() && t.write; });
    if (write) {
        if (valid)
            ++stats.filterPortBlocked;
        return;
    }
    if (preferFilterTrain && trainFilter()) {
        if (valid)
            ++stats.filterPortBlocked;
        preferFilterTrain = false;
        return;
    }
    const auto chosen = sendArbiter.select(valid);
    if (chosen) {
        const unsigned i = __builtin_ctz(unsigned(chosen));
        auto &e = sent[i];
        sendPipe.push_back({curTick() + 2 * period, i, filter.query(e.paddr),
                            e.candidate, e.paddr});
        e.inflight = true;
        sendArbiter.accept(valid, chosen);
        preferFilterTrain = true;
        return;
    }
    if (trainFilter())
        preferFilterTrain = false;
}

void
CDPRtl::cycle()
{
    std::array<unsigned, 64> old_detect_sizes;
    std::array<unsigned, 4> old_degree_sizes;
    for (unsigned bank = 0; bank < banks; ++bank)
        old_detect_sizes[bank] = detectQueues[bank].size();
    for (unsigned lane = 0; lane < 4; ++lane)
        old_degree_sizes[lane] = degreeQueues[lane].size();
    std::array<bool, 16> old_sent_valid;
    for (unsigned i = 0; i < sent.size(); ++i)
        old_sent_valid[i] = sent[i].valid;
    const bool vpn_full = vpnQueue.size() == 8;
    const bool filter_full = filterQueue.size() == 8;
    bool notify_output = false;
    if (output) {
        // RTL pft_s2_valid is a pulse. If the bank arbiter did not consume
        // it during this cycle, retain the entry and query Filter again.
        ++stats.backpressure;
        output.reset();
    }

    // Both arbiters sample the old entry registers. A response or a send
    // completion at this edge cannot change their current choices.
    issue();

    for (auto it = tlbPipe.begin(); it != tlbPipe.end();) {
        if (it->due > curTick()) {
            ++it;
            continue;
        }
        for (auto &e : sent) {
            if (!e.valid || e.candidate.context.id != it->context ||
                (e.candidate.vaddr >> 12) != it->vpage)
                continue;
            if (it->miss) {
                if (e.retry) {
                    e.valid = false;
                    ++stats.tlbMissDrop;
                } else {
                    e.retry = true;
                    // retryTimer is written to zero at the miss edge. Its
                    // old value first satisfies >= 10 eleven edges later.
                    e.retryAt = curTick() + 11 * period;
                }
            } else if (it->fault) {
                e.valid = false;
                ++stats.tlbFaultDrop;
            } else {
                // A same-page response can revisit an already translated
                // entry. Its old paddrValid still permits arbitration at
                // this edge; only a newly translated entry waits one edge.
                if (!e.physical)
                    e.availableAt = curTick() + period;
                e.physical = true;
                e.paddr = (it->ppage << 12) | (e.candidate.vaddr & 4095);
                if (!owner.system->isMemAddr(e.paddr)) {
                    e.valid = false;
                    ++stats.tlbFaultDrop;
                }
            }
        }
        it = tlbPipe.erase(it);
    }

    uint16_t filter_retired = 0;
    while (!sendPipe.empty() && sendPipe.front().due <= curTick()) {
        const auto task = sendPipe.front();
        sendPipe.pop_front();
        auto &e = sent[task.slot];
        e.inflight = false;
        e.availableAt = curTick() + period;
        // pft_s2_req holds the payload even if a TLB response has invalidated
        // its original slot, or that slot has since been allocated again.
        (task.filter.hit ? stats.filterHit : stats.filterMiss)++;
        if (task.filter.drop) {
            ++stats.filterDrop;
            filter_retired |= 1U << task.slot;
        } else if (!output) {
            output = Output{task.slot, task.candidate, task.paddr,
                            e.candidate.source};
            outputTick = curTick();
            notify_output = true;
        } else {
            ++stats.backpressure;
        }
    }

    // Drain one candidate from the four degree queues into the 16 entries.
    // SentUnit always asserts ready: full and duplicate inputs are dropped.
    for (unsigned n = 0; n < 4; ++n) {
        const unsigned lane = (degreeNext + n) & 3;
        auto &q = degreeQueues[lane];
        if (q.empty())
            continue;
        auto candidate = q.front();
        q.pop_front();
        degreeNext = (lane + 1) & 3;
        candidate.vaddr &= ~Addr(63);
        bool duplicate = false;
        auto free = sent.end();
        for (unsigned i = 0; i < sent.size(); ++i) {
            if (old_sent_valid[i] &&
                sent[i].candidate.vaddr == candidate.vaddr)
                duplicate = true;
            if (!old_sent_valid[i] && !sent[i].valid && free == sent.end())
                free = sent.begin() + i;
        }
        if (duplicate) {
            ++stats.sentDuplicate;
        } else if (free == sent.end()) {
            ++stats.sentFull;
        } else {
            // reqInflight is a separate register, not part of allocEntry.
            const bool inflight = free->inflight;
            *free = SendEntry{};
            free->inflight = inflight;
            free->valid = true;
            free->candidate = candidate;
            free->availableAt = curTick() + period;
        }
        break;
    }
    // RTL retirement follows allocation in assignment priority, including
    // when a newly allocated entry occupies the retired request's old slot.
    for (unsigned i = 0; i < sent.size(); ++i) {
        if (filter_retired & (1U << i))
            sent[i].valid = false;
    }

    // Detector has s1 table lookup, s2 pointer predicate, s3 generation.
    for (auto &task : detectPipe) {
        if (task.due == curTick() + 2 * period) {
            for (unsigned i = 0; i < 4; ++i) {
                const auto *m = vpn.lookup(VpnKey::decode(task.line.words[i]));
                task.hit[i] = m;
                task.hot[i] = m && m->hot;
            }
        }
    }
    while (!detectPipe.empty() && detectPipe.front().due <= curTick()) {
        const auto task = detectPipe.front();
        detectPipe.pop_front();
        for (unsigned i = 0; i < 4; ++i) {
            const Addr addr = task.line.words[i];
            ++stats.words;
            const bool plausible = !(addr >> addressBits) && !(addr & 3) &&
                                   ((addr >> 12) & 511);
            if (!plausible)
                continue;
            (task.hit[i] ? stats.validVpnHit : stats.validVpnMiss)++;
            if (!task.hit[i] || !task.hot[i])
                continue;
            ++stats.patterns;
            auto c = task.line.trigger;
            c.vaddr = cdp_rtl::degreeAddress(addr, 0);
            c.depth = c.hit ? 1 : (c.depth == 0 ? 3 : c.depth + 1);
            stats.generated += degree;
            const auto admission = cdp_rtl::queueAdmission(
                old_degree_sizes[i], degree, degree);
            stats.degreeDrop += admission.notReady;
            stats.degreePartialLost += admission.prefixLost;
            if (!admission.committed)
                continue;
            for (unsigned j = 0; j < degree; ++j) {
                auto next = c;
                next.vaddr = cdp_rtl::degreeAddress(addr, j);
                degreeQueues[i].push_back(next);
            }
        }
    }

    for (unsigned n = 0; n < banks; ++n) {
        const unsigned bank = (detectNext + n) % banks;
        auto &q = detectQueues[bank];
        if (!q.empty()) {
            detectPipe.push_back({curTick() + 3 * period, q.front()});
            q.pop_front();
            detectNext = (bank + 1) % banks;
            break;
        }
    }

    // Read ports observe the old arrays at an edge; commit writes after
    // taking the next detector snapshots and training requests.
    for (auto &task : vpnPipe) {
        if (task.due == curTick() + 3 * period) {
            // VtTrainPipeline reads the table in s1, one edge after the
            // FIFO dequeue. Preserve hit/allocation decisions from here.
            task.update = vpn.prepare(task.update.key, task.update.hitCdp);
        }
        if (task.due == curTick() + period) {
            // A miss chooses its victim in s3, after intervening touches.
            vpn.selectVictim(task.update);
        }
    }
    trainVpn();
    stageFilterTrain();

    if (refreshPending) {
        vpn.refresh();
        visits = 0;
        refreshPending = false;
        ++stats.vpnRefresh;
        while (!vpnPipe.empty() && vpnPipe.front().due <= curTick()) {
            const auto &u = vpnPipe.front().update;
            vpn.touch(u);
            vpnPipe.pop_front();
            ++stats.vpnRefreshDrop;
        }
    } else if (!vpnPipe.empty() && vpnPipe.front().due <= curTick()) {
        const auto u = vpnPipe.front().update;
        vpnPipe.pop_front();
        vpn.apply(u);
        vpn.touch(u);
        ++stats.vpnTrainUsed;
        refreshPending = ++visits >= 128;
    }
    while (!filterPipe.empty() && filterPipe.front().due <= curTick()) {
        const auto task = filterPipe.front();
        filterPipe.pop_front();
        // SRAM data was captured on the read edge. Replacement uses the
        // current PLRU state in s3, after intervening training writes.
        const auto update = filter.prepare(task.addr, task.used, task.snapshot);
        (task.used ? stats.filterTrainUsed : stats.filterTrainEvict)++;
        filter.apply(update);
        if (update.evict)
            ++stats.filterEvictions;
    }

    acceptTrain(vpn_full, filter_full);
    acceptDetect(old_detect_sizes);
    if (notify_output && owner.packetReady)
        owner.packetReady(outputTick);
    if (active())
        wake();
}

PacketPtr
CDPRtl::getPacket()
{
    if (!output)
        return nullptr;
    if (outputAdmission && !outputAdmission(output->paddr))
        return nullptr;
    const auto &c = output->candidate;
    auto req = std::make_shared<Request>();
    req->setVirt(c.vaddr, 64, Request::PREFETCH, owner.parentRid, c.context.pc);
    if (readOnly)
        req->setFlags(Request::PREFETCH_READ_ONLY);
    req->setContext(c.context.id);
    req->setPaddr(output->paddr);
    req->setPFSource(PrefetchSourceType::CDP);
    req->setPFDepth(c.depth);
    req->setXsMetadata(Request::XsMetadata(PrefetchSourceType::CDP, c.depth));
    if (c.context.secure)
        req->setFlags(Request::SECURE);
    req->taskId(context_switch_task_id::Prefetcher);
    auto pkt = new Packet(req, MemCmd::HardPFReq);
    pkt->allocate();
    ++stats.emitted;
    ++stats.emittedSources[output->observedSource];
    ++owner.prefetchStatsPtr->pfDequeued;
    ++owner.prefetchStatsPtr->pfDequeued_srcs[PrefetchSourceType::CDP];
    sent[output->slot].valid = false;
    output.reset();
    return pkt;
}

CDPRtl::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent, "rtl"),
      ADD_STAT(trainInput, statistics::units::Count::get(), "needHint read inputs"),
      ADD_STAT(trainMiss, statistics::units::Count::get(), "Miss train inputs"),
      ADD_STAT(trainHit, statistics::units::Count::get(), "Hit train inputs"),
      ADD_STAT(trainNoVA, statistics::units::Count::get(), "Train inputs without VA"),
      ADD_STAT(trainSourceFiltered, statistics::units::Count::get(), "L1 prefetch trains excluded"),
      ADD_STAT(trainPortDrop, statistics::units::Count::get(), "Extra same-bank train probes dropped"),
      ADD_STAT(trainArbDrop, statistics::units::Count::get(), "Cross-bank train arbitration drops"),
      ADD_STAT(vpnTrainAccept, statistics::units::Count::get(), "VPN train FIFO accepted"),
      ADD_STAT(vpnTrainDrop, statistics::units::Count::get(), "VPN train FIFO full drops"),
      ADD_STAT(vpnTrainUsed, statistics::units::Count::get(), "VPN train writes"),
      ADD_STAT(vpnRefreshDrop, statistics::units::Count::get(), "VPN train refresh drops"),
      ADD_STAT(vpnRefresh, statistics::units::Count::get(), "VPN refreshes"),
      ADD_STAT(vpnHazard, statistics::units::Count::get(), "VPN same-region hazard cycles"),
      ADD_STAT(filterTrainAccept, statistics::units::Count::get(), "Filter train FIFO accepted"),
      ADD_STAT(filterTrainDrop, statistics::units::Count::get(), "Filter train FIFO full drops"),
      ADD_STAT(filterTrainUsed, statistics::units::Count::get(), "Filter useful trains"),
      ADD_STAT(filterTrainEvict, statistics::units::Count::get(), "Filter unused trains"),
      ADD_STAT(filterEvictions, statistics::units::Count::get(), "Valid filter entries evicted"),
      ADD_STAT(filterHit, statistics::units::Count::get(), "SentUnit filter query hits"),
      ADD_STAT(filterMiss, statistics::units::Count::get(), "SentUnit filter query misses"),
      ADD_STAT(filterDrop, statistics::units::Count::get(), "SentUnit saturated filter drops"),
      ADD_STAT(filterPortBlocked, statistics::units::Count::get(),
               "Filter query cycles blocked by training or writes"),
      ADD_STAT(detectInput, statistics::units::Count::get(), "MainPipe data triggers"),
      ADD_STAT(detectProbeInput, statistics::units::Count::get(), "Cache data probes before bank selection"),
      ADD_STAT(detectPortDrop, statistics::units::Count::get(), "Extra same-bank data probes discarded"),
      ADD_STAT(detectHitNoVA, statistics::units::Count::get(), "PA-only L1 data prefetch hit triggers"),
      ADD_STAT(refillNoDataFiltered, statistics::units::Count::get(), "Non-data refill probes excluded"),
      ADD_STAT(refillInstFiltered, statistics::units::Count::get(), "Instruction Get refills excluded"),
      ADD_STAT(refillGetFiltered, statistics::units::Count::get(), "Physical non-prefetch Get refills excluded"),
      ADD_STAT(detectRefill, statistics::units::Count::get(), "Refill data triggers"),
      ADD_STAT(detectHit, statistics::units::Count::get(), "Hit data triggers"),
      ADD_STAT(detectEligible, statistics::units::Count::get(), "Triggers passing depth/source gate"),
      ADD_STAT(detectQueueDrop, statistics::units::Count::get(), "Half-lines rejected by detect FIFO ready"),
      ADD_STAT(detectPartialLost, statistics::units::Count::get(), "Ready half-lines lost without tail advance"),
      ADD_STAT(words, statistics::units::Count::get(), "Detector words processed"),
      ADD_STAT(validVpnHit, statistics::units::Count::get(), "Plausible pointers hitting VPN"),
      ADD_STAT(validVpnMiss, statistics::units::Count::get(), "Plausible pointers missing VPN"),
      ADD_STAT(patterns, statistics::units::Count::get(), "Hot pointer detections"),
      ADD_STAT(generated, statistics::units::Count::get(), "Degree candidates generated"),
      ADD_STAT(degreeDrop, statistics::units::Count::get(), "Degree FIFO ready drops"),
      ADD_STAT(degreePartialLost, statistics::units::Count::get(), "Ready degree prefixes lost without tail advance"),
      ADD_STAT(sentDuplicate, statistics::units::Count::get(), "SentUnit VA duplicate drops"),
      ADD_STAT(sentFull, statistics::units::Count::get(), "SentUnit full drops"),
      ADD_STAT(tlbRequest, statistics::units::Count::get(), "SentUnit TLB requests"),
      ADD_STAT(tlbMiss, statistics::units::Count::get(), "SentUnit first-level TLB misses"),
      ADD_STAT(tlbRetry, statistics::units::Count::get(), "SentUnit retry TLB requests"),
      ADD_STAT(tlbPortBlocked, statistics::units::Count::get(), "Cycles waiting for the shared L2 TLB port"),
      ADD_STAT(tlbMissDrop, statistics::units::Count::get(), "Entries dropped on second TLB miss"),
      ADD_STAT(tlbFaultDrop, statistics::units::Count::get(), "Entries dropped on access/page fault"),
      ADD_STAT(backpressure, statistics::units::Count::get(), "Unaccepted CDP output pulses"),
      ADD_STAT(emitted, statistics::units::Count::get(), "CDP requests accepted by bank dispatch"),
      ADD_STAT(trainSources, statistics::units::Count::get(), "Train inputs by source"),
      ADD_STAT(detectSources, statistics::units::Count::get(), "Data triggers by source"),
      ADD_STAT(emittedSources, statistics::units::Count::get(), "Emitted requests by triggering source")
{
    trainSources.init(NUM_PF_SOURCES);
    detectSources.init(NUM_PF_SOURCES);
    emittedSources.init(NUM_PF_SOURCES);
    for (unsigned s = 0; s < NUM_PF_SOURCES; ++s) {
        trainSources.subname(s, prefetchSourceTypeName(s));
        detectSources.subname(s, prefetchSourceTypeName(s));
        emittedSources.subname(s, prefetchSourceTypeName(s));
    }
}

} // namespace gem5::prefetch
