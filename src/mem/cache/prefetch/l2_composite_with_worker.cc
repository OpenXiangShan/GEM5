#include "mem/cache/prefetch/l2_composite_with_worker.hh"

#include <algorithm>
#include <limits>
#include <memory>
#include <string>
#include <utility>

#include "debug/CDPFilter.hh"
#include "debug/HWPrefetch.hh"
#include "debug/TPReplay.hh"
#include "mem/cache/prefetch/composite_with_worker.hh"
#include "mem/cache/prefetch/hint_feedback.hh"
#include "mem/cache/prefetch/lldp.hh"

namespace gem5
{
GEM5_DEPRECATED_NAMESPACE(Prefetcher, prefetch);
namespace prefetch
{

namespace
{
unsigned
sourceIndex(L2HintPolicy::Source source)
{
    return static_cast<unsigned>(source);
}

L2HintPolicy::Mode
modeFromParam(unsigned value)
{
    switch (value) {
      case 1: return L2HintPolicy::Mode::B;
      case 2: return L2HintPolicy::Mode::C;
      case 3: return L2HintPolicy::Mode::D;
      default: return L2HintPolicy::Mode::A;
    }
}

bool
isL2FeedbackSource(PrefetchSourceType source)
{
    return source == PrefetchSourceType::LLDPScan ||
        source == PrefetchSourceType::TPL2;
}
} // namespace

L2CompositeWithWorkerPrefetcher::L2CompositeWithWorkerPrefetcher(const L2CompositeWithWorkerPrefetcherParams &p)
    : CompositeWithWorkerPrefetcher(p),
      hintPolicy(L2HintPolicy::Config{
          modeFromParam(p.hint_scan_mode),
          modeFromParam(p.hint_tpl2_mode),
          p.hint_link_cycles,
          p.hint_return_cycles}),
      hintLinkEvent([this] { hintLinkTick(); }, name()),
      ADD_STAT(hintPolicyMode, statistics::units::Count::get(),
               "Configured L2 hint policy mode by source"),
      ADD_STAT(hintReceived, statistics::units::Count::get(),
               "L2 hints received by source"),
      ADD_STAT(hintA0Bypass, statistics::units::Count::get(),
               "Hints taking the timing-identical A0 bypass"),
      ADD_STAT(hintPolicyAdmitted, statistics::units::Count::get(),
               "Hints admitted by the per-source policy"),
      ADD_STAT(hintPolicyRejected, statistics::units::Count::get(),
               "Hints rejected by B-mode sampling"),
      ADD_STAT(hintLinkAccepted, statistics::units::Count::get(),
               "Hints accepted into the shared L2 hint link"),
      ADD_STAT(hintLinkArbitrationLost, statistics::units::Count::get(),
               "Same-cycle hints losing shared-link arbitration"),
      ADD_STAT(hintLinkFull, statistics::units::Count::get(),
               "Hints rejected because the shared link was full"),
      ADD_STAT(hintLinkReturned, statistics::units::Count::get(),
               "Hints returning from the shared link to L2"),
      ADD_STAT(hintLinkInflight, statistics::units::Count::get(),
               "Shared-link hints still in flight at stats dump"),
      ADD_STAT(hintBankAccepted, statistics::units::Count::get(),
               "Hints admitted by the L2 local bank model"),
      ADD_STAT(hintBankConflict, statistics::units::Count::get(),
               "Same-cycle L2 bank conflicts by source"),
      ADD_STAT(hintBankAcceptedByBank, statistics::units::Count::get(),
               "Accepted L2 local bank accesses by bank"),
      ADD_STAT(hintBankConflictByBank, statistics::units::Count::get(),
               "Same-cycle L2 bank conflicts by bank"),
      ADD_STAT(hintQueued, statistics::units::Count::get(),
               "Hints accepted into the Worker local buffer"),
      ADD_STAT(hintDropped, statistics::units::Count::get(),
               "Total L2 hints dropped across admission stages"),
      ADD_STAT(hintWorkerQueueRejected, statistics::units::Count::get(),
               "Hints rejected by Worker pfq duplicate/filter or policy"),
      ADD_STAT(hintDuplicateCache, statistics::units::Count::get(),
               "L2 hints duplicated in cache"),
      ADD_STAT(hintDuplicateMshr, statistics::units::Count::get(),
               "L2 hints duplicated in an MSHR"),
      ADD_STAT(hintDuplicateWb, statistics::units::Count::get(),
               "L2 hints duplicated in a writeback"),
      ADD_STAT(hintSent, statistics::units::Count::get(),
               "L2 hints actually sent below L2"),
      ADD_STAT(hintTimely, statistics::units::Count::get(),
               "Ready read-demand hits on L2 hint lines"),
      ADD_STAT(hintNotReady, statistics::units::Count::get(),
               "Read-demand hits before hinted data was ready"),
      ADD_STAT(hintUnused, statistics::units::Count::get(),
               "L2 hint lines evicted without demand use"),
      ADD_STAT(hintLateMerged, statistics::units::Count::get(),
               "Late read demands merged into L2 hint requests"),
      ADD_STAT(hintUpperPrefetch, statistics::units::Count::get(),
               "Upper-level prefetch hits on L2 hint lines"),
      ADD_STAT(hintNeutral, statistics::units::Count::get(),
               "Neutral L2 hint observations excluded from learning"),
      ADD_STAT(hintPressure, statistics::units::Count::get(),
               "L2 hints sent while local backlog was at least half full"),
      ADD_STAT(hintTrainingEvents, statistics::units::Count::get(),
               "Accepted L2 training events"),
      ADD_STAT(hintWindowTrainEvents, statistics::units::Count::get(),
               "Training events accumulated in the current policy window"),
      ADD_STAT(hintWindowClosures, statistics::units::Count::get(),
               "Closed policy windows by source"),
      ADD_STAT(hintCurrentTier, statistics::units::Count::get(),
               "Current policy tier by source at stats dump"),
      ADD_STAT(hintReturnedTier, statistics::units::Count::get(),
               "Mode-C returned tier by source at stats dump"),
      ADD_STAT(hintTierUps, statistics::units::Count::get(),
               "Good-window tier increases by source"),
      ADD_STAT(hintTierDowns, statistics::units::Count::get(),
               "Bad-window tier decreases by source"),
      ADD_STAT(hintTierProbeUps, statistics::units::Count::get(),
               "No-sample probe tier increases by source"),
      ADD_STAT(hintInsufficientWindows, statistics::units::Count::get(),
               "Insufficient-sample windows by source"),
      ADD_STAT(hintWindowsAtTier0, statistics::units::Count::get(),
               "Policy windows evaluated at tier 0"),
      ADD_STAT(hintWindowsAtTier1, statistics::units::Count::get(),
               "Policy windows evaluated at tier 1"),
      ADD_STAT(hintWindowsAtTier2, statistics::units::Count::get(),
               "Policy windows evaluated at tier 2"),
      ADD_STAT(hintWindowsAtTier3, statistics::units::Count::get(),
               "Policy windows evaluated at tier 3"),
      ADD_STAT(hintCandidatesAtTier0, statistics::units::Count::get(),
               "Policy candidates evaluated at tier 0"),
      ADD_STAT(hintCandidatesAtTier1, statistics::units::Count::get(),
               "Policy candidates evaluated at tier 1"),
      ADD_STAT(hintCandidatesAtTier2, statistics::units::Count::get(),
               "Policy candidates evaluated at tier 2"),
      ADD_STAT(hintCandidatesAtTier3, statistics::units::Count::get(),
               "Policy candidates evaluated at tier 3"),
      ADD_STAT(hintReturnUpdates, statistics::units::Count::get(),
               "Mode-C tier return updates generated by source"),
      ADD_STAT(hintReturnCoalesced, statistics::units::Count::get(),
               "Mode-C tier return updates coalesced by bounded slots"),
      ADD_STAT(hintPendingReturns, statistics::units::Count::get(),
               "Mode-C tier returns still pending at stats dump"),
      ADD_STAT(hintLocalBufferPending, statistics::units::Count::get(),
               "Worker local-buffer hints pending at stats dump"),
      ADD_STAT(hintPfqPending, statistics::units::Count::get(),
               "L2 prefetch-queue entries pending at stats dump"),
      ADD_STAT(hintLegacyRegistered, statistics::units::Count::get(),
               "Mode-A legacy feedback routes registered by source"),
      ADD_STAT(hintLegacyCallbacks, statistics::units::Count::get(),
               "Mode-A legacy feedback callbacks delivered by source"),
      ADD_STAT(lldpScanDownstream, statistics::units::Count::get(),
               "Scan prefetch MSHRs sent from L2 to the memory hierarchy"),
      ADD_STAT(lldpScanPrefetchHits, statistics::units::Count::get(),
               "Upper-cache prefetches hitting a scan-prefetched L2 line"),
      ADD_STAT(lldpScanDemandHits, statistics::units::Count::get(),
               "First data demand hitting a scan-prefetched L2 line"),
      ADD_STAT(lldpScanReadyHits, statistics::units::Count::get(),
               "L2 scan demand hits with data ready at lookup"),
      ADD_STAT(lldpScanDemandMerges, statistics::units::Count::get(),
               "First demand merging into an outstanding L2 scan prefetch"),
      ADD_STAT(lldpScanUsefulRate, statistics::units::Ratio::get(),
               "LLDP scan demand cache hits / L2 issued scans"),
      ADD_STAT(lldpScanReadyRate, statistics::units::Ratio::get(),
               "LLDP scan data-ready demand hits / L2 issued scans"),
      ADD_STAT(lldpScanHitRate, statistics::units::Ratio::get(),
               "LLDP scan demand cache hits and MSHR merges / L2 issued scans"),
      cdp(p.cdp),
      largeBOP(p.bop_large),
      smallBOP(p.bop_small),
      cmc(p.cmc),
      despacitoStream(p.despacito_stream),
      enableBOP(p.enable_bop),
      enableCDP(p.enable_cdp),
      enableCMC(p.enable_cmc),
      enableDespacitoStream(p.enable_despacito_stream),
      lldp(dynamic_cast<LLDPrefetcher *>(p.lldp)),
      enableLLDP(p.enable_lldp)
{
    for (auto *stat : {
             &hintPolicyMode, &hintReceived, &hintA0Bypass,
             &hintPolicyAdmitted, &hintPolicyRejected,
             &hintLinkAccepted, &hintLinkArbitrationLost, &hintLinkFull,
             &hintLinkReturned, &hintLinkInflight,
             &hintBankAccepted, &hintBankConflict,
             &hintQueued, &hintDropped, &hintWorkerQueueRejected,
             &hintDuplicateCache, &hintDuplicateMshr, &hintDuplicateWb,
             &hintSent, &hintTimely, &hintNotReady, &hintUnused,
             &hintLateMerged, &hintUpperPrefetch, &hintNeutral,
             &hintPressure, &hintWindowClosures, &hintCurrentTier,
             &hintReturnedTier, &hintTierUps, &hintTierDowns,
             &hintTierProbeUps, &hintInsufficientWindows,
             &hintWindowsAtTier0, &hintWindowsAtTier1,
             &hintWindowsAtTier2, &hintWindowsAtTier3,
             &hintCandidatesAtTier0, &hintCandidatesAtTier1,
             &hintCandidatesAtTier2, &hintCandidatesAtTier3,
             &hintReturnUpdates, &hintReturnCoalesced,
             &hintPendingReturns, &hintLocalBufferPending,
             &hintPfqPending, &hintLegacyRegistered,
             &hintLegacyCallbacks}) {
        stat->init(L2HintPolicy::SourceCount);
        stat->subname(0, "LLDPScan");
        stat->subname(1, "TPL2");
    }
    for (auto *stat : {&hintBankAcceptedByBank,
                       &hintBankConflictByBank}) {
        stat->init(L2HintPolicy::Banks);
        for (unsigned bank = 0; bank < L2HintPolicy::Banks; ++bank)
            stat->subname(bank, "bank" + std::to_string(bank));
    }

    fatal_if(p.hint_scan_mode > static_cast<unsigned>(
                 L2HintPolicy::Mode::D),
             "hint_scan_mode must be 0 (A), 1 (B), 2 (C), or 3 (D)");
    fatal_if(p.hint_tpl2_mode > static_cast<unsigned>(
                 L2HintPolicy::Mode::D),
             "hint_tpl2_mode must be 0 (A), 1 (B), 2 (C), or 3 (D)");
    fatal_if(p.hint_link_cycles > L2HintPolicy::MaxLinkCycles,
             "hint_link_cycles must be in [0, %u]",
             L2HintPolicy::MaxLinkCycles);

    // Like the RTL L2 sent counter, issue precedes tag and MSHR filtering.
    const auto issued = prefetchStats.pfIssued_srcs[PrefetchSourceType::LLDPScan];
    lldpScanUsefulRate.flags(statistics::nonan);
    lldpScanReadyRate.flags(statistics::nonan);
    lldpScanHitRate.flags(statistics::nonan);
    lldpScanUsefulRate = lldpScanDemandHits / issued;
    lldpScanReadyRate = lldpScanReadyHits / issued;
    lldpScanHitRate = (lldpScanDemandHits + lldpScanDemandMerges) / issued;
    setSharedFilterContextQualified(true);
    cdp->setSharedFilterContextQualified(true);
    largeBOP->setSharedFilterContextQualified(true);
    smallBOP->setSharedFilterContextQualified(true);
    cmc->setSharedFilterContextQualified(true);
    despacitoStream->setSharedFilterContextQualified(true);
    cdp->pfLRUFilter = &pfLRUFilter;
    largeBOP->filter = &pfLRUFilter;
    smallBOP->filter = &pfLRUFilter;
    cmc->filter = &pfLRUFilter;
    despacitoStream->filter = &pfLRUFilter;
    assert(lldp);
    cdp->parentRid = p.sys->getRequestorId(this);
}

L2CompositeWithWorkerPrefetcher::~L2CompositeWithWorkerPrefetcher()
{
    for (auto &slot : hintLinkSlots) {
        if (slot.dpp && slot.dpp->pkt) {
            delete slot.dpp->pkt;
            slot.dpp->pkt = nullptr;
        }
    }
}

unsigned
L2CompositeWithWorkerPrefetcher::hintMode(bool scan) const
{
    const auto source = scan ? L2HintPolicy::Source::LLDPScan :
        L2HintPolicy::Source::TPL2;
    return static_cast<unsigned>(hintPolicy.mode(source));
}

unsigned
L2CompositeWithWorkerPrefetcher::hintTier(bool scan) const
{
    const auto source = scan ? L2HintPolicy::Source::LLDPScan :
        L2HintPolicy::Source::TPL2;
    if (hintPolicy.mode(source) != L2HintPolicy::Mode::C)
        return 3;
    return hintPolicy.returnedTier(source,
        static_cast<uint64_t>(curCycle()));
}

bool
L2CompositeWithWorkerPrefetcher::toHintSource(
    PrefetchSourceType source, L2HintPolicy::Source &policy_source)
{
    if (source == PrefetchSourceType::LLDPScan) {
        policy_source = L2HintPolicy::Source::LLDPScan;
        return true;
    }
    if (source == PrefetchSourceType::TPL2) {
        policy_source = L2HintPolicy::Source::TPL2;
        return true;
    }
    return false;
}

bool
L2CompositeWithWorkerPrefetcher::legacyFeedbackEnabled(
    PrefetchSourceType source) const
{
    L2HintPolicy::Source policy_source;
    return toHintSource(source, policy_source) &&
        hintPolicy.mode(policy_source) == L2HintPolicy::Mode::A;
}

void
L2CompositeWithWorkerPrefetcher::recordPolicyOutcome(
    PrefetchSourceType source, L2HintPolicy::Outcome outcome)
{
    L2HintPolicy::Source policy_source;
    if (!toHintSource(source, policy_source) ||
        !hintPolicy.controlled(policy_source))
        return;
    hintPolicy.recordOutcome(policy_source, outcome,
        static_cast<uint64_t>(curCycle()));
}

unsigned
L2CompositeWithWorkerPrefetcher::hintBank(Addr addr) const
{
    const unsigned block_size = blkSize ? blkSize : 1u;
    return static_cast<unsigned>((addr / block_size) &
        (L2HintPolicy::Banks - 1));
}

void
L2CompositeWithWorkerPrefetcher::hintLinkTick()
{
    drainReadyHintLinks();
    scheduleHintLinkEvent();
}

void
L2CompositeWithWorkerPrefetcher::drainReadyHintLinks()
{
    const uint64_t cycle = static_cast<uint64_t>(curCycle());
    for (;;) {
        unsigned best = hintLinkSlots.size();
        uint64_t best_ready = std::numeric_limits<uint64_t>::max();
        for (unsigned index = 0; index < hintLinkSlots.size(); ++index) {
            const auto &slot = hintLinkSlots[index];
            if (slot.dpp && slot.readyCycle <= cycle &&
                slot.readyCycle < best_ready) {
                best = index;
                best_ready = slot.readyCycle;
            }
        }
        if (best == hintLinkSlots.size())
            break;
        auto dpp = std::move(hintLinkSlots[best].dpp);
        hintLinkSlots[best].readyCycle = 0;
        processHintArrival(std::move(dpp));
    }
}

void
L2CompositeWithWorkerPrefetcher::scheduleHintLinkEvent()
{
    uint64_t earliest = std::numeric_limits<uint64_t>::max();
    for (const auto &slot : hintLinkSlots) {
        if (slot.dpp)
            earliest = std::min(earliest, slot.readyCycle);
    }
    if (earliest == std::numeric_limits<uint64_t>::max())
        return;

    const Tick when = std::max(curTick(),
        cyclesToTicks(Cycles(earliest)));
    if (hintLinkEvent.scheduled()) {
        if (hintLinkEvent.when() <= when)
            return;
        deschedule(hintLinkEvent);
    }
    schedule(hintLinkEvent, when);
}

void
L2CompositeWithWorkerPrefetcher::processHintArrival(
    std::unique_ptr<DeferredPacket> dpp)
{
    const auto &metadata = dpp->pfInfo.getXsMetadata();
    L2HintPolicy::Source source;
    if (!toHintSource(metadata.prefetchSource, source)) {
        WorkerPrefetcher::rxHint(dpp.get());
        dpp->pkt = nullptr;
        return;
    }

    const uint64_t cycle = static_cast<uint64_t>(curCycle());
    ++hintReceived[sourceIndex(source)];
    if (hintPolicy.linkCycles() != 0)
        ++hintLinkReturned[sourceIndex(source)];

    // Mode A registers only at actual link arrival.  B/C/D never register.
    if (hintPolicy.mode(source) == L2HintPolicy::Mode::A)
        registerHintFeedback(*dpp);

    if (!hintPolicy.policyAdmit(source, cycle)) {
        ++hintPolicyRejected[sourceIndex(source)];
        prefetchDropped(*dpp);
        delete dpp->pkt;
        dpp->pkt = nullptr;
        return;
    }
    ++hintPolicyAdmitted[sourceIndex(source)];

    Addr addr = dpp->pfInfo.getAddr();
    if (dpp->pkt && dpp->pkt->req && dpp->pkt->req->hasPaddr())
        addr = dpp->pkt->req->getPaddr();
    else if (dpp->pfInfo.getPaddr())
        addr = dpp->pfInfo.getPaddr();
    const unsigned bank = hintBank(addr);

    if (hintPolicy.admitToBank(source, bank, cycle) !=
        L2HintPolicy::BankAdmission::Accepted) {
        ++hintBankConflict[sourceIndex(source)];
        ++hintBankConflictByBank[bank];
        prefetchDropped(*dpp);
        delete dpp->pkt;
        dpp->pkt = nullptr;
        return;
    }
    ++hintBankAccepted[sourceIndex(source)];
    ++hintBankAcceptedByBank[bank];

    // WorkerPrefetcher copies the descriptor into localBuffer.  The bounded
    // helper consumes the packet only when it rejects the new source.
    if (enqueueReceivedHint(*dpp, true))
        ++hintQueued[sourceIndex(source)];
}

void
L2CompositeWithWorkerPrefetcher::rejectLinkIngress(
    const DeferredPacket &dpp, const char *reason)
{
    const auto &metadata = dpp.pfInfo.getXsMetadata();
    L2HintPolicy::Source source;
    if (!toHintSource(metadata.prefetchSource, source))
        return;

    prefetchDropped(dpp);
    if (hintPolicy.mode(source) == L2HintPolicy::Mode::A) {
        auto *sink = dynamic_cast<HintFeedbackSink *>(dpp.owner);
        if (sink && metadata.prefetchCandidateId) {
            ++hintLegacyCallbacks[sourceIndex(source)];
            sink->onHintFeedback(unsigned(metadata.prefetchSource),
                metadata.prefetchCandidateId,
                HintFeedbackEvent::Cancelled);
        }
        traceHintFeedback(unsigned(metadata.prefetchSource),
            metadata.prefetchCandidateId, reason,
            dpp.pfInfo.getAddr(), true);
    } else {
        (void)reason;
    }
}

void
L2CompositeWithWorkerPrefetcher::prefetchUnused(Addr paddr, PrefetchSourceType pfSource)
{
    Base::prefetchUnused(pfSource);
    L2HintPolicy::Source source;
    if (toHintSource(pfSource, source)) {
        ++hintUnused[sourceIndex(source)];
        recordPolicyOutcome(pfSource, L2HintPolicy::Outcome::Unused);
    }
    if (pfSource == PrefetchSourceType::CDP) {
        cdp->recordUnusedPrefetch(paddr);
    }
}

void
L2CompositeWithWorkerPrefetcher::traceHintFeedback(
    unsigned source, uint64_t candidate_id, const char *phase, Addr addr,
    bool has_addr)
{
    if (!candidate_id ||
        !legacyFeedbackEnabled(static_cast<PrefetchSourceType>(source)))
        return;
    if (has_addr) {
        DPRINTF(TPReplay,
                "ev=l2_hint_feedback tick=%llu src=%s cid=%llu line=%llu "
                "addr=%#llx phase=%s\n",
                (unsigned long long)curTick(),
                prefetchSourceTypeName(source),
                (unsigned long long)candidate_id,
                (unsigned long long)(addr / blkSize),
                (unsigned long long)addr, phase);
    } else {
        DPRINTF(TPReplay,
                "ev=l2_hint_feedback tick=%llu src=%s cid=%llu phase=%s\n",
                (unsigned long long)curTick(),
                prefetchSourceTypeName(source),
                (unsigned long long)candidate_id, phase);
    }
}

void
L2CompositeWithWorkerPrefetcher::registerHintFeedback(const DeferredPacket &dpp)
{
    const auto &metadata = dpp.pfInfo.getXsMetadata();
    const uint64_t candidate_id = metadata.prefetchCandidateId;
    if (!candidate_id || !legacyFeedbackEnabled(metadata.prefetchSource))
        return;

    auto *sink = dynamic_cast<HintFeedbackSink *>(dpp.owner);
    if (!sink)
        return;
    const unsigned source = unsigned(metadata.prefetchSource);
    if (!hintFeedbackRoutes.remember(source, candidate_id, sink, curTick()))
        return;
    L2HintPolicy::Source policy_source;
    if (toHintSource(metadata.prefetchSource, policy_source))
        ++hintLegacyRegistered[sourceIndex(policy_source)];
    traceHintFeedback(source, candidate_id, "received",
                      dpp.pfInfo.getAddr(), true);
    if (toHintSource(metadata.prefetchSource, policy_source))
        ++hintLegacyCallbacks[sourceIndex(policy_source)];
    sink->onHintFeedback(source, candidate_id, HintFeedbackEvent::Received);
}

void
L2CompositeWithWorkerPrefetcher::forwardHintFeedback(
    unsigned source, uint64_t candidate_id, HintFeedbackEvent event)
{
    if (!candidate_id ||
        !legacyFeedbackEnabled(static_cast<PrefetchSourceType>(source)))
        return;
    auto *sink = hintFeedbackRoutes.lookup(source, candidate_id, curTick());
    if (sink) {
        L2HintPolicy::Source policy_source;
        if (toHintSource(static_cast<PrefetchSourceType>(source),
                         policy_source))
            ++hintLegacyCallbacks[sourceIndex(policy_source)];
        sink->onHintFeedback(source, candidate_id, event);
    }
}

void
L2CompositeWithWorkerPrefetcher::prefetchDropped(const DeferredPacket &dpp)
{
    const auto &metadata = dpp.pfInfo.getXsMetadata();
    const unsigned source = unsigned(metadata.prefetchSource);
    const uint64_t candidate_id = metadata.prefetchCandidateId;
    L2HintPolicy::Source policy_source;
    if (toHintSource(metadata.prefetchSource, policy_source))
        ++hintDropped[sourceIndex(policy_source)];
    if (legacyFeedbackEnabled(metadata.prefetchSource)) {
        traceHintFeedback(source, candidate_id, "dropped",
                          dpp.pfInfo.getAddr(), true);
        forwardHintFeedback(source, candidate_id,
                            HintFeedbackEvent::Dropped);
    }
}

void
L2CompositeWithWorkerPrefetcher::prefetchQueueRejected(
    const DeferredPacket &dpp)
{
    const auto &metadata = dpp.pfInfo.getXsMetadata();
    L2HintPolicy::Source policy_source;
    if (toHintSource(metadata.prefetchSource, policy_source)) {
        ++hintWorkerQueueRejected[sourceIndex(policy_source)];
        recordPolicyOutcome(metadata.prefetchSource,
                            L2HintPolicy::Outcome::Pressure);
    }
    prefetchDropped(dpp);
}

void
L2CompositeWithWorkerPrefetcher::addToQueue(std::list<DeferredPacket> &queue, DeferredPacket &dpp)
{
    if (&queue == &pfq) {
        // Check whether the cdp prefetch request needs to be filtered out
        if (dpp.pkt->req->getXsMetadata().prefetchSource == PrefetchSourceType::CDP) {
            if (cdp->needFilter(dpp.pkt->req->getPaddr())) {
                delete dpp.pkt;
                return;
            }
        }
        const auto &metadata = dpp.pfInfo.getXsMetadata();
        Queued::addToQueue(queue, dpp);
        if (legacyFeedbackEnabled(metadata.prefetchSource)) {
            traceHintFeedback(unsigned(metadata.prefetchSource),
                metadata.prefetchCandidateId, "queued",
                dpp.pfInfo.getAddr(), true);
            forwardHintFeedback(unsigned(metadata.prefetchSource),
                metadata.prefetchCandidateId, HintFeedbackEvent::Queued);
        }
        return;
    }
    Queued::addToQueue(queue, dpp);
}

void
L2CompositeWithWorkerPrefetcher::calculatePrefetch(const PrefetchInfo &pfi, std::vector<AddrPriority> &addresses,
                                                   bool late, PrefetchSourceType pf_source, bool miss_repeat)
{
    if (enableCMC) {
        cmc->doPrefetch(pfi, addresses, late, pf_source, false);
    }
    if (enableCDP) {
        cdp->calculatePrefetch(pfi, addresses);
    }
    if (enableBOP) {
        largeBOP->calculatePrefetch(pfi, addresses, late && pf_source == PrefetchSourceType::HWP_BOP);
        smallBOP->calculatePrefetch(pfi, addresses, late && pf_source == PrefetchSourceType::HWP_BOP);
    }
    if (enableDespacitoStream) {
        despacitoStream->calculatePrefetch(pfi, addresses, late && pf_source == PrefetchSourceType::DespacitoStream);
    }
}

void
L2CompositeWithWorkerPrefetcher::rxHint(BaseMMU::Translation *translation)
{
    auto *incoming = static_cast<DeferredPacket *>(translation);
    const auto source_type =
        incoming->pfInfo.getXsMetadata().prefetchSource;
    L2HintPolicy::Source policy_source;
    const bool l2_hint = toHintSource(source_type, policy_source);

    if (!l2_hint) {
        registerHintFeedback(*incoming);
        // A scan is terminal at L2, even if the L3 hint link is enabled.
        if (offloadLowAccuracy &&
            source_type != PrefetchSourceType::LLDPScan &&
            source_type != PrefetchSourceType::TPL2) {
            float cdp_ratio =
                (prefetchStats.pfDequeued_srcs[PrefetchSourceType::CDP].value()) /
                (prefetchStats.pfDequeued.value());
            float acc = (prefetchStats.pfUseful_srcs[source_type].value()) /
                        (prefetchStats.pfDequeued_srcs[source_type].value());

            if (hasHintDownStream() && cdp_ratio > 0.5 && acc < 0.5) {
                hintDownStream->rxHint(translation);
                return;
            }
        }
        WorkerPrefetcher::rxHint(translation);
        return;
    }

    // Only A0 keeps the original direct path and timing.
    if (hintPolicy.mode(policy_source) == L2HintPolicy::Mode::A &&
        hintPolicy.linkCycles() == 0) {
        ++hintReceived[sourceIndex(policy_source)];
        ++hintA0Bypass[sourceIndex(policy_source)];
        registerHintFeedback(*incoming);
        WorkerPrefetcher::rxHint(translation);
        incoming->pkt = nullptr;
        return;
    }

    // Take explicit packet ownership before any rejection or delayed path.
    auto owned = std::make_unique<DeferredPacket>(*incoming);
    owned->pkt = incoming->pkt;
    incoming->pkt = nullptr;

    // Retire entries whose fixed latency has elapsed before checking capacity.
    drainReadyHintLinks();
    const uint64_t cycle = static_cast<uint64_t>(curCycle());
    const auto admission = hintPolicy.admitToLink(policy_source, cycle);
    switch (admission) {
      case L2HintPolicy::LinkAdmission::Bypassed:
        processHintArrival(std::move(owned));
        return;

      case L2HintPolicy::LinkAdmission::Accepted:
        ++hintLinkAccepted[sourceIndex(policy_source)];
        for (auto &slot : hintLinkSlots) {
            if (!slot.dpp) {
                slot.readyCycle = cycle + hintPolicy.linkCycles();
                slot.dpp = std::move(owned);
                scheduleHintLinkEvent();
                return;
            }
        }
        // The policy bounds in-flight entries to four, so this is defensive.
        ++hintLinkFull[sourceIndex(policy_source)];
        rejectLinkIngress(*owned, "link_slot_missing");
        delete owned->pkt;
        owned->pkt = nullptr;
        return;

      case L2HintPolicy::LinkAdmission::ArbitrationLost:
        ++hintLinkArbitrationLost[sourceIndex(policy_source)];
        rejectLinkIngress(*owned, "link_arbitration");
        delete owned->pkt;
        owned->pkt = nullptr;
        return;

      case L2HintPolicy::LinkAdmission::Full:
        ++hintLinkFull[sourceIndex(policy_source)];
        rejectLinkIngress(*owned, "link_full");
        delete owned->pkt;
        owned->pkt = nullptr;
        return;
    }
}

static bool
isDataDemand(const PacketPtr &pkt)
{
    return pkt && pkt->req && pkt->isDemand() &&
        pkt->cmd != MemCmd::StorePFTrain &&
        !pkt->req->isInstFetch() && !pkt->req->isPrefetch() &&
        !pkt->req->isUncacheable() && !pkt->req->isCacheMaintenance();
}

static bool
isUpperPrefetch(const PacketPtr &pkt)
{
    return pkt && pkt->req &&
        (pkt->cmd.isPrefetch() || pkt->req->isPrefetch());
}

static const char *
l2HitClass(const PacketPtr &pkt)
{
    if (isDataDemand(pkt))
        return "demand";
    if (isUpperPrefetch(pkt))
        return "prefetch";
    return "other";
}

void
L2CompositeWithWorkerPrefetcher::notifyPrefetchDemandHit(
    PrefetchSourceType source, uint64_t id, const PacketPtr &pkt,
    bool ready, bool miss)
{
    const bool data_demand = isDataDemand(pkt);
    L2HintPolicy::Source policy_source;
    const bool l2_hint = toHintSource(source, policy_source);
    if (l2_hint) {
        if (data_demand) {
            if (!pkt->isRead() || miss) {
                ++hintNeutral[sourceIndex(policy_source)];
            } else if (ready) {
                ++hintTimely[sourceIndex(policy_source)];
                recordPolicyOutcome(source, L2HintPolicy::Outcome::Timely);
            } else {
                ++hintNotReady[sourceIndex(policy_source)];
            }
        } else if (isUpperPrefetch(pkt)) {
            ++hintUpperPrefetch[sourceIndex(policy_source)];
        } else {
            ++hintNeutral[sourceIndex(policy_source)];
        }
    }
    if (source == PrefetchSourceType::TPL2 && !miss) {
        DPRINTF(TPReplay,
                "ev=l2_hit tick=%llu src=TPL2 cid=%llu class=%s\n",
                (unsigned long long)curTick(), (unsigned long long)id,
                l2HitClass(pkt));
    }
    if (source == PrefetchSourceType::LLDPScan && !miss) {
        if (data_demand) {
            ++lldpScanDemandHits;
            lldpScanReadyHits += ready;
        } else if (pkt->req->isPrefetch()) {
            ++lldpScanPrefetchHits;
        }
    }
    if (id && legacyFeedbackEnabled(source)) {
        if (data_demand) {
            forwardHintFeedback(unsigned(source), id,
                                HintFeedbackEvent::Demand);
            if (!pkt->isRead()) {
                traceHintFeedback(unsigned(source), id, "write_demand");
                forwardHintFeedback(unsigned(source), id,
                                    HintFeedbackEvent::Neutral);
            } else if (miss) {
                traceHintFeedback(unsigned(source), id, "permission_miss");
                forwardHintFeedback(unsigned(source), id,
                                    HintFeedbackEvent::Neutral);
            } else if (ready) {
                traceHintFeedback(unsigned(source), id, "timely");
                forwardHintFeedback(unsigned(source), id,
                                    HintFeedbackEvent::Timely);
            } else {
                traceHintFeedback(unsigned(source), id, "not_ready");
                forwardHintFeedback(unsigned(source), id,
                                    HintFeedbackEvent::NotReady);
            }
        } else if (pkt && pkt->req && pkt->req->isPriv()) {
            traceHintFeedback(unsigned(source), id, "privileged");
            forwardHintFeedback(unsigned(source), id,
                                HintFeedbackEvent::Neutral);
        } else if (!miss && isUpperPrefetch(pkt)) {
            traceHintFeedback(unsigned(source), id, "upper_prefetch");
            forwardHintFeedback(unsigned(source), id,
                                HintFeedbackEvent::UpperPrefetch);
        } else if (!miss) {
            traceHintFeedback(unsigned(source), id, "other_hit");
            forwardHintFeedback(unsigned(source), id,
                                HintFeedbackEvent::Neutral);
        }
    }
    Base::notifyPrefetchDemandHit(source, id, pkt, ready, miss);
}

void
L2CompositeWithWorkerPrefetcher::notifyPrefetchDemandMerge(
    PrefetchSourceType source, uint64_t id, const PacketPtr &pkt)
{
    if (!isL2FeedbackSource(source) || !pkt)
        return;

    L2HintPolicy::Source policy_source;
    toHintSource(source, policy_source);
    const bool data_demand = isDataDemand(pkt);
    if (data_demand)
        ++hintLateMerged[sourceIndex(policy_source)];
    else
        ++hintNeutral[sourceIndex(policy_source)];

    const bool legacy = legacyFeedbackEnabled(source);
    if (legacy && id && data_demand) {
        forwardHintFeedback(unsigned(source), id, HintFeedbackEvent::Demand);
    }
    if (!data_demand) {
        if (legacy && id && pkt->req && pkt->req->isPriv()) {
            traceHintFeedback(unsigned(source), id, "privileged_merge");
            forwardHintFeedback(unsigned(source), id,
                                HintFeedbackEvent::Neutral);
        }
        return;
    }
    if (!pkt->isRead()) {
        if (legacy) {
            traceHintFeedback(unsigned(source), id, "write_demand_merge");
            if (id)
                forwardHintFeedback(unsigned(source), id,
                                    HintFeedbackEvent::Neutral);
        }
        return;
    }
    if (source == PrefetchSourceType::LLDPScan)
        ++lldpScanDemandMerges;
    if (legacy && id) {
        traceHintFeedback(unsigned(source), id, "late");
        forwardHintFeedback(unsigned(source), id, HintFeedbackEvent::Late);
    }
}

void
L2CompositeWithWorkerPrefetcher::notifyPrefetchSent(const PacketPtr &pkt)
{
    if (pkt->req->hasXsMetadata()) {
        const auto &metadata = pkt->req->getXsMetadata();
        if (metadata.prefetchSource == PrefetchSourceType::LLDPScan)
            ++lldpScanDownstream;
        L2HintPolicy::Source policy_source;
        if (toHintSource(metadata.prefetchSource, policy_source)) {
            ++hintSent[sourceIndex(policy_source)];
            if (hintPolicy.controlled(policy_source) &&
                pfq.size() >= (queueSize + 1u) / 2u) {
                ++hintPressure[sourceIndex(policy_source)];
                recordPolicyOutcome(metadata.prefetchSource,
                                    L2HintPolicy::Outcome::Pressure);
            }
        }
        if (legacyFeedbackEnabled(metadata.prefetchSource)) {
            traceHintFeedback(unsigned(metadata.prefetchSource),
                metadata.prefetchCandidateId, "sent",
                pkt->req->hasPaddr() ? pkt->req->getPaddr() : 0,
                pkt->req->hasPaddr());
            forwardHintFeedback(unsigned(metadata.prefetchSource),
                                metadata.prefetchCandidateId,
                                HintFeedbackEvent::Sent);
        }
    }
}

void
L2CompositeWithWorkerPrefetcher::notify(const PacketPtr &pkt, const PrefetchInfo &pfi)
{
    WorkerPrefetcher::notify(pkt, pfi);
    Queued::notify(pkt, pfi);
    ++hintTrainingEvents;
    hintPolicy.recordTrainingEvent(
        static_cast<uint64_t>(curCycle()));
}

void
L2CompositeWithWorkerPrefetcher::recvCustomInfoFrmUpStream(CustomPfInfo& info)
{
    cdp->recvRivalCoverage(info);
}

void
L2CompositeWithWorkerPrefetcher::pfHitNotify(float accuracy, PrefetchSourceType pf_source, const PacketPtr &pkt)
{
    if (enableCDP) {
        cdp->pfHitNotify(accuracy, pf_source, pkt, addressGenBuffer);
    }

    if (usePFBuffer) {
        if (cdp->hasPFRequestsInBuffer() && !PFReqSendEvent.scheduled()) {
            schedule(PFReqSendEvent, nextCycle());
        }
    } else if (addressGenBuffer.size()) {
        assert(pkt->req->hasVaddr());
        postNotifyInsert(pkt, addressGenBuffer);
    }
    addressGenBuffer.clear();
}

void
L2CompositeWithWorkerPrefetcher::setParentInfo(System *sys, ProbeManager *pm, CacheAccessor* _cache, unsigned blk_size)
{
    cdp->setParentInfo(sys, pm, _cache, blk_size);
    cdp->setStatsPtr(&prefetchStats);
    largeBOP->setParentInfo(sys, pm, _cache, blk_size);
    smallBOP->setParentInfo(sys, pm, _cache, blk_size);
    cmc->setParentInfo(sys, pm, _cache, blk_size);
    despacitoStream->setParentInfo(sys, pm, _cache, blk_size);
    lldp->setParentInfo(sys, pm, _cache, blk_size);
    CompositeWithWorkerPrefetcher::setParentInfo(sys, pm, _cache, blk_size);
}

void
L2CompositeWithWorkerPrefetcher::addTLB(BaseTLB *tlb, bool functional)
{
    Base::addTLB(tlb, functional);
    lldp->addTLB(tlb, functional);
}

void
L2CompositeWithWorkerPrefetcher::regProbeListeners()
{
    CompositeWithWorkerPrefetcher::regProbeListeners();
    lldp->regProbeListeners();
}

void
L2CompositeWithWorkerPrefetcher::setPacketReadyCallback(
    std::function<void(Tick)> callback)
{
    lldp->setPacketReadyCallback(callback);
    Base::setPacketReadyCallback(std::move(callback));
}

bool
L2CompositeWithWorkerPrefetcher::hasPendingPacket()
{
    return Queued::hasPendingPacket() ||
        (enableLLDP && lldp->hasPendingPacket());
}

PacketPtr
L2CompositeWithWorkerPrefetcher::getPacket()
{
    if (enableLLDP && lldp->nextPrefetchReadyTime() <= curTick())
        return lldp->getPacket();
    return Queued::getPacket();
}

Tick
L2CompositeWithWorkerPrefetcher::nextPrefetchReadyTime() const
{
    const Tick parent = Queued::nextPrefetchReadyTime();
    return enableLLDP ? std::min(parent, lldp->nextPrefetchReadyTime()) : parent;
}

lldp::Hint
L2CompositeWithWorkerPrefetcher::loadTrain(const PacketPtr &pkt, bool miss)
{
    return enableLLDP ? lldp->loadTrain(pkt, miss) : lldp::Hint();
}

void
L2CompositeWithWorkerPrefetcher::hintData(const lldp::Hint &hint,
                                           const PacketPtr &demand,
                                           Addr addr_p, const uint8_t *data,
                                           unsigned size)
{
    if (enableLLDP)
        lldp->hintData(hint, demand, addr_p, data, size);
}

void
L2CompositeWithWorkerPrefetcher::notifyPrefetchUseful(
    PrefetchSourceType source, uint64_t candidate_id)
{
    CompositeWithWorkerPrefetcher::notifyPrefetchUseful(source);
    if (enableLLDP && legacyFeedbackEnabled(source))
        lldp->notifyPrefetchUseful(source, candidate_id);
}

void
L2CompositeWithWorkerPrefetcher::notifyPrefetchMerged(uint64_t candidate_id)
{
    if (enableLLDP &&
        hintPolicy.mode(L2HintPolicy::Source::LLDPScan) ==
            L2HintPolicy::Mode::A &&
        hintPolicy.mode(L2HintPolicy::Source::TPL2) ==
            L2HintPolicy::Mode::A)
        lldp->notifyPrefetchMerged(candidate_id);
}

void
L2CompositeWithWorkerPrefetcher::notifyCandidateDemand(
    uint64_t candidate_id, const PacketPtr &demand)
{
    if (enableLLDP &&
        hintPolicy.mode(L2HintPolicy::Source::LLDPScan) ==
            L2HintPolicy::Mode::A &&
        hintPolicy.mode(L2HintPolicy::Source::TPL2) ==
            L2HintPolicy::Mode::A)
        lldp->notifyCandidateDemand(candidate_id, demand);
}

void
L2CompositeWithWorkerPrefetcher::pfHitInCache(
    PrefetchSourceType source, uint64_t candidate_id)
{
    CompositeWithWorkerPrefetcher::pfHitInCache(source);
    if (isL2FeedbackSource(source)) {
        L2HintPolicy::Source policy_source;
        toHintSource(source, policy_source);
        ++hintDuplicateCache[sourceIndex(policy_source)];
        recordPolicyOutcome(source, L2HintPolicy::Outcome::Duplicate);
        if (legacyFeedbackEnabled(source)) {
            traceHintFeedback(unsigned(source), candidate_id, "dup_cache");
            forwardHintFeedback(unsigned(source), candidate_id,
                                HintFeedbackEvent::DuplicateCache);
        }
    }
    if (enableLLDP && legacyFeedbackEnabled(source))
        lldp->pfHitInCache(source, candidate_id);
}

void
L2CompositeWithWorkerPrefetcher::pfHitInMSHR(
    PrefetchSourceType source, uint64_t candidate_id)
{
    CompositeWithWorkerPrefetcher::pfHitInMSHR(source);
    if (isL2FeedbackSource(source)) {
        L2HintPolicy::Source policy_source;
        toHintSource(source, policy_source);
        ++hintDuplicateMshr[sourceIndex(policy_source)];
        recordPolicyOutcome(source, L2HintPolicy::Outcome::Duplicate);
        if (legacyFeedbackEnabled(source)) {
            traceHintFeedback(unsigned(source), candidate_id, "dup_mshr");
            forwardHintFeedback(unsigned(source), candidate_id,
                                HintFeedbackEvent::DuplicateMshr);
        }
    }
    if (enableLLDP && legacyFeedbackEnabled(source))
        lldp->pfHitInMSHR(source, candidate_id);
}

void
L2CompositeWithWorkerPrefetcher::pfHitInWB(
    PrefetchSourceType source, uint64_t candidate_id)
{
    CompositeWithWorkerPrefetcher::pfHitInWB(source);
    if (isL2FeedbackSource(source)) {
        L2HintPolicy::Source policy_source;
        toHintSource(source, policy_source);
        ++hintDuplicateWb[sourceIndex(policy_source)];
        recordPolicyOutcome(source, L2HintPolicy::Outcome::Duplicate);
        if (legacyFeedbackEnabled(source)) {
            traceHintFeedback(unsigned(source), candidate_id, "dup_wb");
            forwardHintFeedback(unsigned(source), candidate_id,
                                HintFeedbackEvent::DuplicateWb);
        }
    }
    if (enableLLDP && legacyFeedbackEnabled(source))
        lldp->pfHitInWB(source, candidate_id);
}

void
L2CompositeWithWorkerPrefetcher::prefetchUnused(
    Addr paddr, PrefetchSourceType source, uint64_t candidate_id)
{
    L2CompositeWithWorkerPrefetcher::prefetchUnused(paddr, source);
    if (legacyFeedbackEnabled(source)) {
        traceHintFeedback(unsigned(source), candidate_id, "unused",
                          paddr, true);
        forwardHintFeedback(unsigned(source), candidate_id,
                            HintFeedbackEvent::Unused);
    }
    if (enableLLDP && legacyFeedbackEnabled(source))
        lldp->prefetchUnused(paddr, source, candidate_id);
}

void
L2CompositeWithWorkerPrefetcher::notifyFill(const PacketPtr &pkt)
{
    if (enableCDP) {
        cdp->notifyFill(pkt, addressGenBuffer);
    }

    if (usePFBuffer) {
        if (cdp->hasPFRequestsInBuffer() && !PFReqSendEvent.scheduled()) {
            schedule(PFReqSendEvent, nextCycle());
        }
    } else if (addressGenBuffer.size()) {
        assert(pkt->req->hasVaddr());
        postNotifyInsert(pkt, addressGenBuffer);
    }
    addressGenBuffer.clear();
}

void
L2CompositeWithWorkerPrefetcher::resetStats()
{
    CompositeWithWorkerPrefetcher::resetStats();
    for (unsigned index = 0; index < L2HintPolicy::SourceCount; ++index) {
        hintPolicyBaselines[index] = hintPolicy.peek(
            static_cast<L2HintPolicy::Source>(index));
    }
}

void
L2CompositeWithWorkerPrefetcher::preDumpStats()
{
    CompositeWithWorkerPrefetcher::preDumpStats();

    const uint64_t cycle = static_cast<uint64_t>(curCycle());
    uint64_t train_events = 0;
    for (unsigned index = 0; index < L2HintPolicy::SourceCount; ++index) {
        const auto source = static_cast<L2HintPolicy::Source>(index);
        const auto snapshot = hintPolicy.snapshot(source, cycle);
        const auto &baseline = hintPolicyBaselines[index];
        if (index == 0)
            train_events = snapshot.windowTrainEvents;

        hintPolicyMode[index] = static_cast<unsigned>(
            hintPolicy.mode(source));
        hintWindowClosures[index] =
            snapshot.windowClosures - baseline.windowClosures;
        hintCurrentTier[index] = snapshot.tier;
        hintReturnedTier[index] = snapshot.returnedTier;
        hintTierUps[index] = snapshot.tierUps - baseline.tierUps;
        hintTierDowns[index] = snapshot.tierDowns - baseline.tierDowns;
        hintTierProbeUps[index] =
            snapshot.tierProbeUps - baseline.tierProbeUps;
        hintInsufficientWindows[index] =
            snapshot.insufficientWindows - baseline.insufficientWindows;
        hintWindowsAtTier0[index] =
            snapshot.windowsAtTier[0] - baseline.windowsAtTier[0];
        hintWindowsAtTier1[index] =
            snapshot.windowsAtTier[1] - baseline.windowsAtTier[1];
        hintWindowsAtTier2[index] =
            snapshot.windowsAtTier[2] - baseline.windowsAtTier[2];
        hintWindowsAtTier3[index] =
            snapshot.windowsAtTier[3] - baseline.windowsAtTier[3];
        hintCandidatesAtTier0[index] =
            snapshot.candidatesAtTier[0] - baseline.candidatesAtTier[0];
        hintCandidatesAtTier1[index] =
            snapshot.candidatesAtTier[1] - baseline.candidatesAtTier[1];
        hintCandidatesAtTier2[index] =
            snapshot.candidatesAtTier[2] - baseline.candidatesAtTier[2];
        hintCandidatesAtTier3[index] =
            snapshot.candidatesAtTier[3] - baseline.candidatesAtTier[3];
        hintReturnUpdates[index] =
            snapshot.returnUpdates - baseline.returnUpdates;
        hintReturnCoalesced[index] =
            snapshot.returnCoalesced - baseline.returnCoalesced;
        hintPendingReturns[index] = snapshot.pendingReturns;
        hintLinkInflight[index] = 0;
        hintLocalBufferPending[index] = 0;
        hintPfqPending[index] = 0;
    }
    hintWindowTrainEvents = train_events;

    for (const auto &slot : hintLinkSlots) {
        if (!slot.dpp)
            continue;
        L2HintPolicy::Source source;
        if (toHintSource(slot.dpp->pfInfo.getXsMetadata().prefetchSource,
                         source))
            ++hintLinkInflight[sourceIndex(source)];
    }
    for (const auto &dpp : localBuffer) {
        L2HintPolicy::Source source;
        if (toHintSource(dpp.pfInfo.getXsMetadata().prefetchSource, source))
            ++hintLocalBufferPending[sourceIndex(source)];
    }
    for (const auto &dpp : pfq) {
        L2HintPolicy::Source source;
        if (toHintSource(dpp.pfInfo.getXsMetadata().prefetchSource, source))
            ++hintPfqPending[sourceIndex(source)];
    }
}

bool
L2CompositeWithWorkerPrefetcher::GetPFRequestsFromBuffer(std::vector<AddrPriority> &addresses)
{
    //here we decide which to send for this cycle
    //L1 Streamstride>berti>SMS>CMC
    //L2 Streamstride>SMS>vBOP>pbop>TP
    if(pfq.size() == queueSize) {
        return false;
    }
    bool L2PFsent = false;
    L2PFsent = ticksToCycles(latestTransferTick) == ticksToCycles(curTick());
    if (!L2PFsent && largeBOP->hasPFRequestsInBuffer()){
        L2PFsent = largeBOP->GetPFRequestsFromBuffer(addresses);
    }
    if (!L2PFsent && smallBOP->hasPFRequestsInBuffer()){
        L2PFsent = smallBOP->GetPFRequestsFromBuffer(addresses);
    }
    if (!L2PFsent && despacitoStream->hasPFRequestsInBuffer()){
        L2PFsent = despacitoStream->GetPFRequestsFromBuffer(addresses);
    }
    if (!L2PFsent && cdp->hasPFRequestsInBuffer()){
        L2PFsent = cdp->GetPFRequestsFromBuffer(addresses);
    }
    if (!L2PFsent && cmc->hasPFRequestsInBuffer()){
        L2PFsent = cmc->GetPFRequestsFromBuffer(addresses);
    }
    // For now we dont have L3PF
    // bool L3PFsent = false;
    // L3PFsent = stridestream_pfFilter_l2l3.GetPFAddrL3(addresses);
    // if (!L3PFsent){
    //     L3PFsent = sms_pfFilter.GetPFAddrL3(addresses);
    // }
    return L2PFsent;
}
bool L2CompositeWithWorkerPrefetcher::hasPFRequestsInBuffer() {
    return  largeBOP->hasPFRequestsInBuffer() ||
            smallBOP->hasPFRequestsInBuffer() ||
            cmc->hasPFRequestsInBuffer() ||
            cdp->hasPFRequestsInBuffer() ||
            despacitoStream->hasPFRequestsInBuffer();
        }
}  // namespace prefetch
}  // namespace gem5
