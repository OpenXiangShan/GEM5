#include "mem/cache/prefetch/lldp.hh"

#include <algorithm>
#include <set>
#include <string>

#include "cpu/base.hh"
#include "debug/LLDPrefetcher.hh"
#include "debug/TPReplay.hh"
#include "mem/cache/prefetch/hint_policy_link.hh"
#include "mem/cache/prefetch/lldp_tp_cooperation.hh"
#include "params/LLDPrefetcher.hh"

namespace gem5
{
namespace prefetch
{
LLDPrefetcher::LLDPStats::LLDPStats(statistics::Group *parent)
    : statistics::Group(parent, "lldp"),
      ADD_STAT(trainAccepted, statistics::units::Count::get(), "Accepted dependency trains"),
      ADD_STAT(trainDropped, statistics::units::Count::get(), "Training FIFO overflows"),
      ADD_STAT(trainSquashed, statistics::units::Count::get(), "Squashed training requests"),
      ADD_STAT(dualSourceReplayExcluded, statistics::units::Count::get(),
               "Dual-register dependencies excluded from value replay"),
      ADD_STAT(shAddSamples, statistics::units::Count::get(), "Paired SHxADD base samples"),
      ADD_STAT(shAddUnpaired, statistics::units::Count::get(), "Missing SHxADD producer values"),
      ADD_STAT(shAddChanged, statistics::units::Count::get(), "SHxADD base changes"),
      ADD_STAT(shAddBlocked, statistics::units::Count::get(), "Replays awaiting base confidence"),
      ADD_STAT(shAddStale, statistics::units::Count::get(), "Cancelled stale SHxADD requests"),
      ADD_STAT(shAddIssued, statistics::units::Count::get(), "Issued SHxADD prefetches"),
      ADD_STAT(candidatesByType, statistics::units::Count::get(), "Candidates by independent trigger/provider type"),
      ADD_STAT(producerWrites, statistics::units::Count::get(), "LLDT producer allocations and updates"),
      ADD_STAT(producerReplacements, statistics::units::Count::get(), "LLDT producer evictions"),
      ADD_STAT(producerMatches, statistics::units::Count::get(), "Load PC matches in LLDT"),
      ADD_STAT(pipelineBypasses, statistics::units::Count::get(), "S1 revalidation after older S2 writes"),
      ADD_STAT(spatialLoadTrain, statistics::units::Count::get(), "Spatial-prefetch loadTrain inputs"),
      ADD_STAT(spatialHints, statistics::units::Count::get(), "Hints produced for spatial prefetches"),
      ADD_STAT(lengthChanges, statistics::units::Count::get(), "Consumer chain length changes"),
      ADD_STAT(opChanges, statistics::units::Count::get(), "Consumer operation changes"),
      ADD_STAT(immChanges, statistics::units::Count::get(), "Consumer arithmetic or load immediate changes"),
      ADD_STAT(exactImmStable, statistics::units::Count::get(), "Exact immediate repeats"),
      ADD_STAT(lineImmStable, statistics::units::Count::get(), "Cacheline immediate repeats"),
      ADD_STAT(offsetImmStable, statistics::units::Count::get(), "Byte-offset immediate repeats"),
      ADD_STAT(sameLineImmUpdates, statistics::units::Count::get(), "Immediate updates on the same line"),
      ADD_STAT(nextLineImmUpdates, statistics::units::Count::get(), "Immediate updates on the next line"),
      ADD_STAT(otherLineImmUpdates, statistics::units::Count::get(), "Immediate updates on another line"),
      ADD_STAT(immValueHist, statistics::units::Count::get(), "Immediate delta histogram"),
      ADD_STAT(lineDeltaHist, statistics::units::Count::get(), "Cacheline delta histogram"),
      ADD_STAT(offsetDeltaHist, statistics::units::Count::get(), "Byte-offset delta histogram"),
      ADD_STAT(byteOffsetHist, statistics::units::Count::get(), "Load-size and byte-offset histogram"),
      ADD_STAT(hints, statistics::units::Count::get(), "Hints retained on cache misses"),
      ADD_STAT(hitHintsDiscarded, statistics::units::Count::get(), "Hints discarded on cache hits"),
      ADD_STAT(hitHintsRetained, statistics::units::Count::get(),
               "Deprecated retained-hit counter (must remain zero)"),
      ADD_STAT(returnedHints, statistics::units::Count::get(), "MSHR targets returning hinted data"),
      ADD_STAT(staleHints, statistics::units::Count::get(), "Hints whose producer generation was evicted"),
      ADD_STAT(candidates, statistics::units::Count::get(), "LLDP virtual address candidates"),
      ADD_STAT(filtered, statistics::units::Count::get(), "Candidates filtered by recent TLB-line history"),
      ADD_STAT(duplicates, statistics::units::Count::get(), "Duplicate candidate cache lines"),
      ADD_STAT(unsupported, statistics::units::Count::get(), "Chains or data unsafe to replay"),
      ADD_STAT(scanBatches, statistics::units::Count::get(), "Accepted forward scans"),
      ADD_STAT(scanFull, statistics::units::Count::get(), "Scans lost to full scan FIFO"),
      ADD_STAT(scanStale, statistics::units::Count::get(), "Flushed or stale scan batches"),
      ADD_STAT(scanBusy, statistics::units::Count::get(), "Scan cycles lost to native replay or translation pressure"),
      ADD_STAT(scanFields, statistics::units::Count::get(), "Extra fields replayed"),
      ADD_STAT(scanDuplicates, statistics::units::Count::get(),
               "Duplicate target lines within a scan, including the primary"),
      ADD_STAT(scanFiltered, statistics::units::Count::get(), "Scan targets filtered before translation"),
      ADD_STAT(scanQueued, statistics::units::Count::get(), "Scan targets queued for translation"),
      ADD_STAT(scanDropped, statistics::units::Count::get(), "Queued scan targets dropped before L2 handoff"),
      ADD_STAT(scanToL2, statistics::units::Count::get(), "Translated LLDP scan targets sent to L2"),
      ADD_STAT(scanGateOutcomes, statistics::units::Count::get(),
               "Settled Scan field outcomes used by the dynamic gate"),
      ADD_STAT(scanGateUseful, statistics::units::Count::get(),
               "Timely demand outcomes used by the dynamic Scan gate"),
      ADD_STAT(scanGateSkipped, statistics::units::Count::get(),
               "Scan fields skipped before address translation"),
      ADD_STAT(scanGateProbes, statistics::units::Count::get(),
               "Low-frequency Scan probes admitted while a field is closed"),
      ADD_STAT(scanGateDisabled, statistics::units::Count::get(),
               "Scan field gates closed after a low-value sample window"),
      ADD_STAT(scanGateRecovered, statistics::units::Count::get(),
               "Closed Scan field gates reopened by demand evidence"),
      ADD_STAT(scanModeA, statistics::units::Count::get(), "Scan batches in mode A"),
      ADD_STAT(scanModeB, statistics::units::Count::get(), "Scan batches in mode B"),
      ADD_STAT(scanModeC, statistics::units::Count::get(), "Scan batches in mode C"),
      ADD_STAT(scanModeD, statistics::units::Count::get(), "Scan batches in mode D"),
      ADD_STAT(scanTier, statistics::units::Count::get(),
               "Scan batches by latched mode-C tier"),
      ADD_STAT(scanFieldCapped, statistics::units::Count::get(),
               "Scan fields removed by mode or latched tier limits"),
      ADD_STAT(scanProbeBatches, statistics::units::Count::get(),
               "Mode-C tier-0 Scan batches selected for a field probe"),
      ADD_STAT(scanThrottleSkipped, statistics::units::Count::get(),
               "Mode-C tier-0 Scan batches skipped between probes"),
      ADD_STAT(scanFeedbackIgnored, statistics::units::Count::get(),
               "Scan feedback ignored because the mode disables legacy tracking"),
      ADD_STAT(scanProbeFields, statistics::units::Count::get(),
               "Mode-C tier-0 Scan probes by selected field"),
      ADD_STAT(scanFeedbackFull, statistics::units::Count::get(),
               "Scan feedback owners rejected because a bounded slot was pending"),
      ADD_STAT(scanFeedbackStale, statistics::units::Count::get(),
               "Stale or duplicate Scan feedback events ignored"),
      ADD_STAT(scanFeedbackReceived, statistics::units::Count::get(),
               "Scan hints received by L2"),
      ADD_STAT(scanFeedbackQueued, statistics::units::Count::get(),
               "Scan hints queued at L2"),
      ADD_STAT(scanFeedbackSent, statistics::units::Count::get(),
               "Scan prefetches actually sent below L2"),
      ADD_STAT(scanFeedbackDemand, statistics::units::Count::get(),
               "First real demand observations for Scan candidates"),
      ADD_STAT(scanFeedbackTimely, statistics::units::Count::get(),
               "Ready demand hits on Scan-prefetched lines"),
      ADD_STAT(scanFeedbackNotReady, statistics::units::Count::get(),
               "Demand hits before Scan-prefetched data was ready"),
      ADD_STAT(scanFeedbackLate, statistics::units::Count::get(),
               "Demands merged late into Scan prefetch MSHRs"),
      ADD_STAT(scanFeedbackUpper, statistics::units::Count::get(),
               "Upper-level prefetches hitting Scan-prefetched lines"),
      ADD_STAT(scanFeedbackUnused, statistics::units::Count::get(),
               "Scan-prefetched lines evicted unused"),
      ADD_STAT(scanFeedbackDropped, statistics::units::Count::get(),
               "Scan candidates dropped before actual send"),
      ADD_STAT(scanFeedbackDuplicate, statistics::units::Count::get(),
               "Scan candidates rejected by cache, MSHR, or write-buffer dedup"),
      ADD_STAT(scanFeedbackCancelled, statistics::units::Count::get(),
               "Scan candidates cancelled by demand or rule invalidation"),
      ADD_STAT(candidateGenerated, statistics::units::Count::get(), "Candidate lifecycles generated"),
      ADD_STAT(candidateQueued, statistics::units::Count::get(), "Candidate lifecycles queued"),
      ADD_STAT(candidateIssued, statistics::units::Count::get(), "Candidate lifecycles issued"),
      ADD_STAT(candidateDropped, statistics::units::Count::get(), "Candidate lifecycles dropped before issue"),
      ADD_STAT(candidateMerged, statistics::units::Count::get(), "Candidate lifecycles merged with demand"),
      ADD_STAT(candidateUseful, statistics::units::Count::get(), "Candidate lifecycles useful"),
      ADD_STAT(candidateUnused, statistics::units::Count::get(), "Candidate lifecycles unused"),
      ADD_STAT(candidateLate, statistics::units::Count::get(), "Candidate lifecycles late"),
      ADD_STAT(staleConsumerFeedback, statistics::units::Count::get(),
               "Feedback events excluded from a replaced consumer incarnation"),
      ADD_STAT(dependenceQueueCapacity, statistics::units::Count::get(),
               "Effective dependency training FIFO entries"),
      ADD_STAT(candidateCacheHit, statistics::units::Count::get(), "Candidates hitting cache"),
      ADD_STAT(candidateMshrHit, statistics::units::Count::get(), "Candidates hitting MSHR"),
      ADD_STAT(candidateWbHit, statistics::units::Count::get(), "Candidates hitting write buffer"),
      ADD_STAT(childrenAtReplacement, statistics::units::Count::get(), "Valid consumers per evicted producer"),
      ADD_STAT(childrenAtDump, statistics::units::Count::get(), "Current producers by valid consumer count"),
      ADD_STAT(pcpActiveHistogram, statistics::units::Count::get(), "Current producers by active consumer count"),
      ADD_STAT(pcpActivePeak, statistics::units::Count::get(), "Peak active consumers by producer row"),
      ADD_STAT(pcpConsumerReplacement, statistics::units::Count::get(), "Consumer replacements by producer row"),
      ADD_STAT(pcpConsumerOverflow, statistics::units::Count::get(), "Consumer overflows by producer row"),
      ADD_STAT(pcpCandidate, statistics::units::Count::get(), "Candidates by producer row"),
      ADD_STAT(pcpUseful, statistics::units::Count::get(), "Useful candidates by producer row"),
      ADD_STAT(pcpLate, statistics::units::Count::get(), "Late candidates by producer row"),
      ADD_STAT(pcpProducerPC, statistics::units::Count::get(), "Producer PC by row"),
      ADD_STAT(pcpContext, statistics::units::Count::get(), "Producer context by row"),
      ADD_STAT(pcpValid, statistics::units::Count::get(), "Producer valid bit by row"),
      ADD_STAT(pcpConf, statistics::units::Count::get(), "Producer confidence by row"),
      ADD_STAT(pcpDemandPC, statistics::units::Count::get(), "Last demand PC matched to a candidate by row"),
      ADD_STAT(pcpDemandChainId, statistics::units::Count::get(), "Last matched LLDT generation by row"),
      ADD_STAT(pcpDemandSource, statistics::units::Count::get(), "Last matched prefetch source by row"),
      ADD_STAT(pcpDemandHits, statistics::units::Count::get(), "Candidate demand matches by row"),
      ADD_STAT(consumerValid, statistics::units::Count::get(), "Consumer valid bit by row and column"),
      ADD_STAT(consumerPC, statistics::units::Count::get(), "Consumer PC by row and column"),
      ADD_STAT(consumerLength, statistics::units::Count::get(), "Consumer chain length by row and column"),
      ADD_STAT(consumerOp1, statistics::units::Count::get(), "Consumer first operation by row and column"),
      ADD_STAT(consumerOp2, statistics::units::Count::get(), "Consumer second operation by row and column"),
      ADD_STAT(consumerImmLoad, statistics::units::Count::get(), "Consumer load immediate by row and column"),
      ADD_STAT(consumerImmConf, statistics::units::Count::get(), "Consumer exact-immediate confidence"),
      ADD_STAT(consumerLineConf, statistics::units::Count::get(), "Consumer immediate-line confidence"),
      ADD_STAT(consumerOffsetConf, statistics::units::Count::get(), "Consumer immediate-offset confidence"),
      ADD_STAT(consumerConf, statistics::units::Count::get(), "Consumer confidence by row and column"),
      ADD_STAT(consumerUpdates, statistics::units::Count::get(), "Consumer updates by row and column"),
      ADD_STAT(consumerReplacements, statistics::units::Count::get(), "Consumer replacements by row and column"),
      ADD_STAT(consumerExactImmStable, statistics::units::Count::get(), "Consumer exact-immediate stable updates"),
      ADD_STAT(consumerLineImmStable, statistics::units::Count::get(), "Consumer immediate-line stable updates"),
      ADD_STAT(consumerCandidates, statistics::units::Count::get(), "Consumer candidates by row and column"),
      ADD_STAT(consumerUseful, statistics::units::Count::get(), "Consumer useful candidates by row and column"),
      ADD_STAT(consumerLate, statistics::units::Count::get(), "Consumer late candidates by row and column"),
      ADD_STAT(consumerDemandHits, statistics::units::Count::get(), "Consumer candidate demand matches"),
      ADD_STAT(validProducers, statistics::units::Count::get(), "Current valid LLDT producers"),
      ADD_STAT(fpDirectEligible, statistics::units::Count::get(),
               "Dependency observations with an FP producer or consumer"),
      ADD_STAT(fpTrainAccepted, statistics::units::Count::get(), "Accepted FP dependency trains"),
      ADD_STAT(fpTrainDropped, statistics::units::Count::get(), "FP dependency FIFO overflows"),
      ADD_STAT(fpReplayRejected, statistics::units::Count::get(), "FP producer value replays suppressed"),
      ADD_STAT(fpProducerEntries, statistics::units::Count::get(), "Current LLDT rows with FP dependencies"),
      ADD_STAT(fpConsumerEntries, statistics::units::Count::get(), "Current FP-associated LLDT subentries"),
      ADD_STAT(trainLoadKinds, statistics::units::Count::get(), "Accepted dependencies by producer/consumer type"),
      ADD_STAT(producerEvictions, statistics::units::Count::get(), "LLDT row evictions by victim/incoming type"),
      ADD_STAT(consumerEvictions, statistics::units::Count::get(),
               "LLDT subentry evictions by victim/incoming type")
{
    trainLoadKinds.init(4);
    trainLoadKinds.subname(0, "int_int");
    trainLoadKinds.subname(1, "int_fp");
    trainLoadKinds.subname(2, "fp_int");
    trainLoadKinds.subname(3, "fp_fp");
    for (auto *vector : {&producerEvictions, &consumerEvictions}) {
        vector->init(4);
        vector->subname(0, "integer_by_integer");
        vector->subname(1, "fp_by_integer");
        vector->subname(2, "integer_by_fp");
        vector->subname(3, "fp_by_fp");
    }
    candidatesByType.init(NUM_PF_SOURCES);
    for (unsigned source = 0; source < NUM_PF_SOURCES; ++source)
        candidatesByType.subname(source, prefetchSourceTypeName(source));
    scanTier.init(hint_mode::ModeCount);
    scanTier.subname(0, "tier0");
    scanTier.subname(1, "tier1");
    scanTier.subname(2, "tier2");
    scanTier.subname(3, "tier3");
    scanProbeFields.init(hint_mode::ScanLimit);
    for (unsigned field = 0; field < hint_mode::ScanLimit; ++field)
        scanProbeFields.subname(field, "field" + std::to_string(field));
    immValueHist.init(256);
    lineDeltaHist.init(129);
    offsetDeltaHist.init(127);
    byteOffsetHist.init(5 * 64);
    childrenAtReplacement.init(SubEntries + 1);
    childrenAtDump.init(SubEntries + 1);
    pcpActiveHistogram.init(SubEntries + 1);
    pcpActivePeak.init(TableEntries);
    pcpConsumerReplacement.init(TableEntries);
    pcpConsumerOverflow.init(TableEntries);
    pcpCandidate.init(TableEntries);
    pcpUseful.init(TableEntries);
    pcpLate.init(TableEntries);
    pcpProducerPC.init(TableEntries);
    pcpContext.init(TableEntries);
    pcpValid.init(TableEntries);
    pcpConf.init(TableEntries);
    pcpDemandPC.init(TableEntries);
    pcpDemandChainId.init(TableEntries);
    pcpDemandSource.init(TableEntries);
    pcpDemandHits.init(TableEntries);
    consumerValid.init(TableEntries * SubEntries);
    consumerPC.init(TableEntries * SubEntries);
    consumerLength.init(TableEntries * SubEntries);
    consumerOp1.init(TableEntries * SubEntries);
    consumerOp2.init(TableEntries * SubEntries);
    consumerImmLoad.init(TableEntries * SubEntries);
    consumerImmConf.init(TableEntries * SubEntries);
    consumerLineConf.init(TableEntries * SubEntries);
    consumerOffsetConf.init(TableEntries * SubEntries);
    consumerConf.init(TableEntries * SubEntries);
    consumerUpdates.init(TableEntries * SubEntries);
    consumerReplacements.init(TableEntries * SubEntries);
    consumerExactImmStable.init(TableEntries * SubEntries);
    consumerLineImmStable.init(TableEntries * SubEntries);
    consumerCandidates.init(TableEntries * SubEntries);
    consumerUseful.init(TableEntries * SubEntries);
    consumerLate.init(TableEntries * SubEntries);
    consumerDemandHits.init(TableEntries * SubEntries);
}

LLDPrefetcher::LLDPrefetcher(const LLDPrefetcherParams &p)
    : Queued(p), learningEvent([this] { learningTick(); }, name() + ".learning"),
      // Arbitrate after normal cache responses and CPU accesses this tick.
      scanEvent([this] { scanTick(); }, name() + ".scan", false,
                Event::CPU_Tick_Pri + 1),
      scanDegree(p.scan_degree), scanQueueSize(p.scan_queue_size),
      dependenceQueueSize(std::max(1U, p.training_queue_size / 4)),
      maxConf((1U << std::min(p.confidence_bits, 8U)) - 1),
      initialConf(p.initial_confidence), producerInitialConf(p.producer_initial_confidence),
      producerThreshold(p.producer_threshold), consumerThreshold(p.consumer_threshold),
      immediateThreshold(p.immediate_threshold),
      baseThreshold(p.base_threshold),
      maxChainDepth(p.max_lldpc_chain_depth), enableFpDirect(p.enable_fp_direct),
      trainingCPU(p.training_cpu), stats(this)
{
    fatal_if(p.confidence_bits == 0 || p.confidence_bits > 8 ||
        !p.training_queue_size || !p.base_threshold || p.base_threshold > 255 ||
        initialConf > maxConf || producerInitialConf > maxConf ||
        producerThreshold > maxConf || consumerThreshold > maxConf ||
        immediateThreshold > maxConf, "Invalid LLDP confidence/FIFO parameters");
    fatal_if(!useVirtualAddresses, "LLDP replay generates virtual addresses");
    fatal_if(scanDegree >= blkSize, "LLDP scan degree exceeds line capacity");
    fatal_if(scanDegree && !scanQueueSize, "LLDP scans need a non-empty FIFO");
}

void
LLDPrefetcher::addHintDownStream(Base *down_stream)
{
    Queued::addHintDownStream(down_stream);
    hintPolicyLink = dynamic_cast<const HintPolicyLink *>(down_stream);
}

unsigned
LLDPrefetcher::scanHintMode() const
{
    if (!hintPolicyLink)
        return unsigned(hint_mode::Mode::A);
    return unsigned(hint_mode::mode(hintPolicyLink->hintMode(true)));
}

unsigned
LLDPrefetcher::scanHintTier() const
{
    if (!hintPolicyLink)
        return 3;
    return hint_mode::tier(hintPolicyLink->hintTier(true));
}

bool
LLDPrefetcher::legacyScanFeedbackEnabled() const
{
    return scanHintMode() == unsigned(hint_mode::Mode::A);
}

void
LLDPrefetcher::regProbeListeners()
{
    Queued::regProbeListeners();
    if (trainingCPU) {
        dependenceListener = trainingCPU->getProbeManager()
            ->connect<DependenceListener>(*this, "dependenceTrain");
        flushListener = trainingCPU->getProbeManager()
            ->connect<FlushListener>(*this, "lldpTranslationFlush");
    }
    fatal_if(!tlb, "LLDP requires a registered data TLB");
    // Use the timing PTW retry path on a TLB miss, rather than functional lookup.
    functionalTLB = false;
}

int
LLDPrefetcher::findProducer(Addr pc, ContextID context) const
{
    for (unsigned i = 0; i < table.size(); ++i)
        if (table[i].valid && table[i].producerPC == pc && table[i].context == context)
            return i;
    return -1;
}

int
LLDPrefetcher::findConsumer(const Entry &entry, Addr pc) const
{
    for (unsigned i = 0; i < SubEntries; ++i)
        if (entry.consumers[i].valid && entry.consumers[i].consumerPC == pc)
            return i;
    return -1;
}

bool
LLDPrefetcher::hasFpDependency(const Entry &entry)
{
    return std::any_of(entry.consumers.begin(), entry.consumers.end(),
        [](const auto &sub) {
            return sub.valid &&
                (sub.chain.producerFloating || !sub.loadReplayable);
        });
}

bool
LLDPrefetcher::isSpatialPrefetch(const PacketPtr &pkt) const
{
    if (!pkt || !pkt->req || !pkt->req->isPrefetch() ||
        !pkt->req->hasXsMetadata())
        return false;
    switch (pkt->req->getXsMetadata().prefetchSource) {
      case PrefetchSourceType::SStream:
      case PrefetchSourceType::SStride:
      case PrefetchSourceType::SPht:
      case PrefetchSourceType::HWP_BOP:
      case PrefetchSourceType::SPP:
      case PrefetchSourceType::IPCP:
      case PrefetchSourceType::IPCP_CS:
      case PrefetchSourceType::IPCP_CPLX:
      case PrefetchSourceType::Berti:
      case PrefetchSourceType::SOpt:
      case PrefetchSourceType::DespacitoStream:
        return true;
      default:
        return false;
    }
}

bool
LLDPrefetcher::filterCandidate(Addr line)
{
    if (tlbFilterSet.count(line))
        return true;
    tlbFilter.push_back(line);
    tlbFilterSet.insert(line);
    if (tlbFilter.size() > TlbFilterEntries) {
        tlbFilterSet.erase(tlbFilter.front());
        tlbFilter.pop_front();
    }
    return false;
}

bool
LLDPrefetcher::rejectTranslatedPrefetch(const DeferredPacket &dpp,
                                        Addr paddr)
{
    const auto &metadata = dpp.pfInfo.getXsMetadata();
    if (metadata.prefetchSource == PrefetchSourceType::LLDPScan ||
        !metadata.prefetchCandidateId)
        return false;
    const bool duplicate = filterCandidate(blockAddress(dpp.pfInfo.getAddr()));
    stats.filtered += duplicate;
    return duplicate;
}

bool
LLDPrefetcher::rejectPrefetchCandidate(const PrefetchInfo &pfi,
                                       const AddrPriority &addr_prio)
{
    // Scan has its own pre-translation gate and must not consume or query the
    // ordinary LLDP recent-translation filter.
    if (pfi.getXsMetadata().prefetchSource == PrefetchSourceType::LLDPScan)
        return false;
    const bool reject = addr_prio.isVA &&
        pfi.getXsMetadata().prefetchCandidateId &&
        tlbFilterSet.count(blockAddress(pfi.getAddr()));
    stats.filtered += reject;
    return reject;
}

void
LLDPrefetcher::prefetchDropped(const DeferredPacket &dpp)
{
    const auto metadata = dpp.pfInfo.getXsMetadata();
    if (metadata.prefetchSource == PrefetchSourceType::LLDPScan) {
        ++stats.scanDropped;
        if (metadata.prefetchCandidateId) {
            if (scanCancelReason) {
                DPRINTF(TPReplay,
                        "ev=scan_cancel tick=%llu pcp=%#x ctx=%u gen=%llu "
                        "cid=%llu line=%llu reason=%s\n",
                        (unsigned long long)curTick(),
                        (unsigned long long)metadata.prefetchProducerPC,
                        dpp.pfInfo.contextId(),
                        (unsigned long long)metadata.prefetchGeneration,
                        (unsigned long long)metadata.prefetchCandidateId,
                        (unsigned long long)(dpp.pfInfo.getAddr() / blkSize),
                        scanCancelReason);
                if (legacyScanFeedbackEnabled())
                    onHintFeedback(unsigned(metadata.prefetchSource),
                                   metadata.prefetchCandidateId,
                                   HintFeedbackEvent::Cancelled);
            } else {
                DPRINTF(TPReplay,
                        "ev=scan_drop tick=%llu pcp=%#x ctx=%u gen=%llu "
                        "cid=%llu line=%llu reason=queue\n",
                        (unsigned long long)curTick(),
                        (unsigned long long)metadata.prefetchProducerPC,
                        dpp.pfInfo.contextId(),
                        (unsigned long long)metadata.prefetchGeneration,
                        (unsigned long long)metadata.prefetchCandidateId,
                        (unsigned long long)(dpp.pfInfo.getAddr() / blkSize));
                if (legacyScanFeedbackEnabled())
                    onHintFeedback(unsigned(metadata.prefetchSource),
                                   metadata.prefetchCandidateId,
                                   HintFeedbackEvent::Dropped);
            }
        }
        return;
    }
    if (metadata.prefetchCandidateId) {
        if (cooperation)
            cooperation->onDrop(metadata.prefetchCandidateId);
        if (candidateOwners.erase(metadata.prefetchCandidateId))
            stats.candidateDropped++;
    }
}

void
LLDPrefetcher::cancelScaled(uint64_t oldGeneration)
{
    stats.shAddStale += cancelPending([=](const DeferredPacket &dpp) {
        const auto &meta = dpp.pfInfo.getXsMetadata();
        return isLldpPrefetchSource(meta.prefetchSource) &&
            meta.prefetchCandidateId &&
            meta.prefetchGeneration == oldGeneration;
    });
}

void
LLDPrefetcher::translationFlush(ContextID context)
{
    auto retire = std::remove_if(scans.begin(), scans.end(),
        [=](const ScanBatch &b) { return b.request->contextId() == context; });
    stats.scanStale += std::distance(retire, scans.end());
    scans.erase(retire, scans.end());
    scanCancelReason = "flush";
    cancelPending([=](const DeferredPacket &dpp) {
        return dpp.pfInfo.getXsMetadata().prefetchSource ==
            PrefetchSourceType::LLDPScan && dpp.pfInfo.contextId() == context;
    });
    scanCancelReason = nullptr;
    const uint32_t context_u32 = static_cast<uint32_t>(context);
    unsigned reset_gates = 0;
    unsigned reset_owners = 0;
    if (legacyScanFeedbackEnabled()) {
        reset_gates = scanGates.invalidateIf(
            [=](const HintFieldGateTable::Key &key) {
                return key.context == context_u32;
            });
        reset_owners = scanFeedback.invalidateIf(
            [=](const auto &slot) {
                return slot.identity.context == context_u32;
            });
    }
    if (reset_gates || reset_owners) {
        DPRINTF(TPReplay,
                "ev=scan_reset tick=%llu ctx=%u reason=flush gates=%u "
                "owners=%u\n",
                (unsigned long long)curTick(), context_u32, reset_gates,
                reset_owners);
    }
    // Flush pending training as well, so it cannot reinstall a virtual base.
    input.erase(std::remove_if(input.begin(), input.end(),
        [=](const Training &t) { return t.context == context; }), input.end());
    if (s0 && s0->context == context)
        s0.reset();
    if (s1 && s1->training.context == context)
        s1.reset();
    for (unsigned row = 0; row < table.size(); ++row) {
        auto &entry = table[row];
        if (!entry.valid || entry.context != context ||
            !entry.consumers[0].chain.needsBase())
            continue;
        cancelScaled(entry.generation);
        if (cooperation && context == 0)
            cooperation->invalidate(row);
        entry.valid = false;
        ++version;
        DPRINTF(LLDPrefetcher, "Flush SHxADD row=%u context=%d\n", row,
                context);
    }
}

void
LLDPrefetcher::dependenceTrain(const o3::XsDynInstMetaPtr &meta)
{
    if (!meta || !meta->lldpDirectLoad ||
        (!enableFpDirect && !meta->lldpLoad) || !meta->lldpChain.valid ||
        meta->lldpContext == InvalidContextID)
        return;
    if (meta->squashed) {
        stats.trainSquashed++;
        return;
    }
    const unsigned kind = unsigned(meta->lldpChain.producerFloating) * 2 +
        !meta->lldpLoad;
    if (kind)
        stats.fpDirectEligible++;
    // L2 observes forwarded loads without a CPU translation-flush probe.
    // Keep those dependencies visible, but never retain a scaled VA there.
    lldp::ReplayDescriptor descriptor(meta->lldpChain);
    if (!trainingCPU && descriptor.needsBase())
        descriptor.replayLength = 0;
    if (meta->lldpChain.dualSrcRegisterOps && !descriptor.trainable()) {
        stats.dualSourceReplayExcluded++;
        DPRINTF(LLDPrefetcher,
                "Dependency only PCp=%#x PCc=%#x len=%u dual=%u imm=%u\n",
                meta->lldpChain.producerPC, meta->instAddr, meta->lldpChain.length,
                meta->lldpChain.dualSrcRegisterOps, meta->lldpChain.singleSrcImmediateOps);
    }
    if (input.size() >= dependenceQueueSize) {
        stats.trainDropped++;
        if (kind)
            stats.fpTrainDropped++;
        return;
    }
    fatal_if(!lldp::ReplayDescriptor::canEncode(meta->lldpChain),
             "LLDP replay operation exceeds its signed 12-bit encoding");
    fatal_if(meta->lldpLoadImm < -2048 || meta->lldpLoadImm > 2047,
             "LLDP direct-load displacement exceeds its signed 12-bit encoding");
    input.push_back({meta, descriptor,
                     meta->lldpChain.producerPC, meta->instAddr,
                     meta->lldpContext, int16_t(meta->lldpLoadImm),
                     meta->lldpSize, meta->lldpSigned, meta->lldpLoad});
    stats.trainAccepted++;
    stats.trainLoadKinds[kind]++;
    if (kind)
        stats.fpTrainAccepted++;
    if (!learningEvent.scheduled())
        schedule(learningEvent, nextCycle());
}

LLDPrefetcher::Update
LLDPrefetcher::makeUpdate(LookupTraining train)
{
    fatal_if(train.loadImm < -2048 || train.loadImm > 2047,
             "LLDP direct-load displacement exceeds its signed 12-bit encoding");
    fatal_if(train.loadSize != 1 && train.loadSize != 2 &&
             train.loadSize != 4 && train.loadSize != 8,
             "LLDP direct-load training has an unsupported byte width");
    // An older S2 write may allocate/replace the row observed in S0. Revalidate
    // the lookup against that write before constructing the next row image.
    if (train.version != version) {
        stats.pipelineBypasses++;
        train.producer = findProducer(train.producerPC, train.context);
        train.consumer = train.producer < 0 ? -1 :
            findConsumer(table[train.producer], train.consumerPC);
    }
    const bool allocate = train.producer < 0;
    unsigned row = allocate ? replacement.victim() : train.producer;
    if (allocate) {
        for (unsigned i = 0; i < TableEntries; ++i)
            if (!table[i].valid) { row = i; break; }
    }
    Entry entry = allocate ? Entry() : table[row];
    if (allocate) {
        if (table[row].valid)
            entry.replacementCount = table[row].replacementCount + 1;
        entry.valid = true;
        entry.producerPC = train.producerPC;
        entry.context = train.context;
        entry.generation = ++generation;
        entry.pConf = producerInitialConf;
    }
    const bool allocateSub = allocate || train.consumer < 0;
    unsigned col = allocateSub ? entry.replacement.victim() : train.consumer;
    if (allocateSub) {
        if (!allocate && validChildren(entry) == SubEntries)
            entry.consumerOverflow++;
        for (unsigned i = 0; i < SubEntries; ++i)
            if (!entry.consumers[i].valid) { col = i; break; }
        if (!allocate)
            entry.consumerReplacement++;
    }
    auto &sub = entry.consumers[col];
    if (allocateSub) {
        const uint64_t replacements = sub.replacementCount + sub.valid;
        sub = {};
        sub.replacementCount = replacements;
        sub.valid = true;
        sub.consumerPC = train.consumerPC;
        sub.aliasGeneration = ++generation;
        sub.loadSigned = train.loadSigned;
        sub.cConf = sub.immConf = initialConf;
        sub.observer.lineConf = sub.observer.offsetConf = initialConf;
        if (!allocate)
            entry.pConf = std::min<unsigned>(maxConf, entry.pConf + 1);
    } else {
        const int64_t newLine = train.loadImm >= 0 ? train.loadImm / 64 :
            -(((-train.loadImm + 63) / 64));
        const uint8_t newOffset = uint8_t(uint64_t(train.loadImm) & 63);
        if (sub.loadImm == train.loadImm) {
            sub.immConf = std::min<unsigned>(maxConf, sub.immConf + 1);
            stats.exactImmStable++;
            sub.exactImmStableCount++;
        } else if (sub.immConf)
            --sub.immConf;
        if (lldp::immediateLine(sub.loadImm) == newLine) {
            stats.sameLineImmUpdates++;
            stats.lineImmStable++;
            sub.lineImmStableCount++;
            sub.observer.lineConf = std::min<unsigned>(maxConf, sub.observer.lineConf + 1);
        } else if (newLine == lldp::immediateLine(sub.loadImm) + 1) {
            stats.nextLineImmUpdates++;
            if (sub.observer.lineConf)
                --sub.observer.lineConf;
        } else {
            stats.otherLineImmUpdates++;
            if (sub.observer.lineConf)
                --sub.observer.lineConf;
        }
        const bool sameOffset = newOffset == lldp::immediateOffset(sub.loadImm);
        if (sameOffset) {
            stats.offsetImmStable++;
            sub.observer.offsetConf = std::min<unsigned>(maxConf, sub.observer.offsetConf + 1);
        } else if (sub.observer.offsetConf) {
            --sub.observer.offsetConf;
        }
        const int64_t lineDelta = newLine - lldp::immediateLine(sub.loadImm);
        stats.lineDeltaHist[std::clamp<int64_t>(lineDelta, -64, 64) + 64]++;
        const int offsetDelta = int(newOffset) - int(lldp::immediateOffset(sub.loadImm));
        stats.offsetDeltaHist[std::clamp(offsetDelta, -63, 63) + 63]++;
        stats.immValueHist[uint8_t(uint64_t(train.loadImm - sub.loadImm) & 255)]++;
        const unsigned sizeBucket = train.loadSize == 1 ? 0 :
            train.loadSize == 2 ? 1 : train.loadSize == 4 ? 2 :
            train.loadSize == 8 ? 3 : 4;
        stats.byteOffsetHist[sizeBucket * 64 + newOffset]++;
        sub.cConf = std::min<unsigned>(maxConf, sub.cConf + 1);
    }
    sub.chain = train.chain;
    sub.loadImm = train.loadImm;
    sub.loadSizeLog2 = train.loadSize == 1 ? 0 :
        train.loadSize == 2 ? 1 : train.loadSize == 4 ? 2 : 3;
    sub.loadSigned = train.loadSigned;
    sub.loadReplayable = train.loadReplayable;
    sub.updateCount++;
    entry.updateCount++;
    entry.activePeak = std::max<uint64_t>(entry.activePeak, validChildren(entry));
    entry.replacement.touch(col);
    return {train, row, entry};
}

unsigned
LLDPrefetcher::validChildren(const Entry &entry) const
{
    return std::count_if(entry.consumers.begin(), entry.consumers.end(),
                         [](const SubEntry &s) { return s.valid; });
}

static bool
sameReplayOperations(const lldp::ReplayDescriptor &a,
                     const lldp::ReplayDescriptor &b)
{
    return a.replayLength == b.replayLength &&
        a.producerFloating == b.producerFloating &&
        std::equal(a.ops.begin(), a.ops.end(), b.ops.begin(),
            [](const auto &lhs, const auto &rhs) {
                return lhs.op == rhs.op && lhs.imm == rhs.imm &&
                    lhs.word == rhs.word && lhs.replayable == rhs.replayable;
            });
}

void
LLDPrefetcher::commitUpdate(const Update &update)
{
    const auto &old = table[update.row];
    Entry committed = update.entry;
    const auto &next = committed;
    if (old.valid && old.generation != next.generation) {
        stats.producerReplacements++;
        stats.childrenAtReplacement[validChildren(old)]++;
        stats.producerEvictions[unsigned(hasFpDependency(next)) * 2 +
                                hasFpDependency(old)]++;
    } else if (old.valid) {
        for (unsigned col = 0; col < SubEntries; ++col) {
            const auto &a = old.consumers[col];
            const auto &b = next.consumers[col];
            if (a.valid && b.valid && a.aliasGeneration != b.aliasGeneration) {
                const bool incoming_fp = b.chain.producerFloating ||
                    !b.loadReplayable;
                const bool victim_fp = a.chain.producerFloating ||
                    !a.loadReplayable;
                stats.consumerEvictions[unsigned(incoming_fp) * 2 +
                                        victim_fp]++;
            }
        }
        const int before = findConsumer(old, update.training.consumerPC);
        const int after = findConsumer(next, update.training.consumerPC);
        if (before >= 0 && after >= 0) {
            const auto &a = old.consumers[before];
            const auto &b = next.consumers[after];
            stats.lengthChanges += a.chain.observedLength != b.chain.observedLength;
            bool opChange = false, immChange = a.loadImm != b.loadImm;
            for (unsigned i = 0; i < 2; ++i) {
                opChange |= a.chain.ops[i].op != b.chain.ops[i].op ||
                    a.chain.ops[i].word != b.chain.ops[i].word ||
                    a.chain.ops[i].replayable != b.chain.ops[i].replayable;
                immChange |= a.chain.observedImmediates[i] !=
                    b.chain.observedImmediates[i];
            }
            stats.opChanges += opChange;
            stats.immChanges += immChange;
        }
    }
    if (old.valid && old.generation == committed.generation) {
        committed.candidateCount = std::max(
            committed.candidateCount, old.candidateCount);
        committed.usefulCount = std::max(
            committed.usefulCount, old.usefulCount);
        committed.lateCount = std::max(committed.lateCount, old.lateCount);
        committed.demandHitCount = std::max(
            committed.demandHitCount, old.demandHitCount);
        if (old.demandHitCount > update.entry.demandHitCount) {
            committed.lastDemandPC = old.lastDemandPC;
            committed.lastDemandChainId = old.lastDemandChainId;
            committed.lastDemandSource = old.lastDemandSource;
        }
        for (const auto &oldSub : old.consumers) {
            if (!oldSub.valid)
                continue;
            const int col = findConsumer(committed, oldSub.consumerPC);
            if (col < 0)
                continue;
            auto &sub = committed.consumers[col];
            if (sub.aliasGeneration != oldSub.aliasGeneration)
                continue;
            sub.candidateCount = std::max(
                sub.candidateCount, oldSub.candidateCount);
            sub.usefulCount = std::max(sub.usefulCount, oldSub.usefulCount);
            sub.lateCount = std::max(sub.lateCount, oldSub.lateCount);
            sub.demandHitCount = std::max(
                sub.demandHitCount, oldSub.demandHitCount);
        }
    }
    // The single LLDT consumer owns the inferred register. A missing
    // writeback still trains roles but cannot change a stable base.
    static_assert(SubEntries == 1);
    const auto &before = old.consumers[0];
    auto &after = committed.consumers[0];
    const bool sameRow = old.valid && old.generation == committed.generation;
    const bool sameRule = sameRow && before.valid && after.valid &&
        before.consumerPC == after.consumerPC &&
        before.aliasGeneration == after.aliasGeneration &&
        before.loadImm == after.loadImm &&
        before.loadSizeLog2 == after.loadSizeLog2 &&
        before.loadSigned == after.loadSigned &&
        before.loadReplayable == after.loadReplayable &&
        sameReplayOperations(before.chain, after.chain);
    if (!sameRule)
        after.base = {};
    bool changedBase = false;
    if (after.chain.needsBase()) {
        const auto sample = update.training.owner->lldpBaseSample;
        changedBase = after.base.observe(sample, baseThreshold);
        stats.shAddSamples += sample.has_value();
        stats.shAddUnpaired += !sample;
        stats.shAddChanged += changedBase;
        DPRINTF(LLDPrefetcher, "SHxADD row=%u PCp=%#x PCc=%#x "
                "paired=%d base=%#x conf=%u\n", update.row, next.producerPC,
                after.consumerPC, sample.has_value(), after.base.value,
                unsigned(after.base.confidence));
    }
    if (!sameRule || changedBase) {
        if (sameRow && (before.chain.needsBase() || after.chain.needsBase()))
            committed.generation = ++generation;
        if (old.valid && before.chain.needsBase())
            cancelScaled(old.generation);
        if (scanDegree && old.valid &&
            (!sameRule || committed.generation != old.generation ||
             before.aliasGeneration != after.aliasGeneration)) {
            scanCancelReason = "rule";
            cancelPending([&](const DeferredPacket &dpp) {
                const auto &meta = dpp.pfInfo.getXsMetadata();
                return meta.prefetchSource == PrefetchSourceType::LLDPScan &&
                    meta.prefetchGeneration == old.generation &&
                    meta.prefetchProducerPC == old.producerPC &&
                    dpp.pfInfo.contextId() == old.context;
            });
            scanCancelReason = nullptr;
        }
        const bool scanIdentityChanged = old.valid &&
            (!sameRule || committed.generation != old.generation ||
             before.aliasGeneration != after.aliasGeneration);
        if (legacyScanFeedbackEnabled() && scanIdentityChanged) {
            const unsigned reset_gates = scanGates.invalidateIf(
                [&](const HintFieldGateTable::Key &key) {
                    return key.row == update.row;
                });
            const unsigned reset_owners = scanFeedback.invalidateIf(
                [&](const auto &slot) {
                    return slot.identity.ruleSlot == update.row;
                });
            if (reset_gates || reset_owners) {
                DPRINTF(TPReplay,
                        "ev=scan_reset tick=%llu row=%u pcp=%#x ctx=%u "
                        "old_gen=%llu new_gen=%llu old_agen=%llu "
                        "new_agen=%llu gates=%u owners=%u reason=rule\n",
                        (unsigned long long)curTick(), update.row,
                        (unsigned long long)next.producerPC,
                        (unsigned)next.context,
                        (unsigned long long)old.generation,
                        (unsigned long long)committed.generation,
                        (unsigned long long)before.aliasGeneration,
                        (unsigned long long)after.aliasGeneration,
                        reset_gates, reset_owners);
            }
        }
        if (cooperation && old.valid && old.context == 0)
            cooperation->invalidate(update.row);
    }
    table[update.row] = committed;
    replacement.touch(update.row);
    ++version;
    stats.producerWrites++;
    DPRINTF(LLDPrefetcher, "s2 PCp=%#x PCc=%#x len=%u row=%u\n",
            next.producerPC, update.training.consumerPC,
            update.training.chain.observedLength, update.row);
}

bool
LLDPrefetcher::qualified(const SubEntry &sub) const
{
    return sub.valid && sub.cConf >= consumerThreshold &&
        sub.immConf >= immediateThreshold && sub.chain.trainable() &&
        (!sub.chain.needsBase() || sub.base.confidence >= baseThreshold);
}

void
LLDPrefetcher::learningTick()
{
    // s2 write, s1 construct, s0 lookup: one accepted train per cycle.
    if (s1) {
        if (!s1->training.owner->squashed)
            commitUpdate(*s1);
        else
            stats.trainSquashed++;
        s1.reset();
    }
    if (s0) {
        if (!s0->owner->squashed)
            s1 = makeUpdate(*s0);
        else
            stats.trainSquashed++;
        s0.reset();
    }
    if (!s0 && !input.empty()) {
        s0 = LookupTraining{input.front()};
        input.pop_front();
        s0->producer = findProducer(s0->producerPC, s0->context);
        s0->consumer = s0->producer < 0 ? -1 :
            findConsumer(table[s0->producer], s0->consumerPC);
        s0->version = version;
    }
    if (!input.empty() || s0 || s1)
        schedule(learningEvent, nextCycle());
}

lldp::Hint
LLDPrefetcher::pfHint(const PacketPtr &pkt)
{
    lldp::Hint hint;
    const int row = findProducer(pkt->req->getPC(), pkt->req->contextId());
    if (row < 0)
        return hint;
    stats.producerMatches++;
    replacement.touch(row);
    const auto &entry = table[row];
    if (entry.pConf < producerThreshold)
        return hint;
    auto meta = pkt->req->getXsMetadata().instXsMetadata;
    hint.valid = true;
    hint.producerPC = entry.producerPC;
    hint.generation = entry.generation;
    hint.offset = pkt->req->getPaddr() & (blkSize - 1);
    if (meta) {
        hint.size = meta->lldpSize;
        hint.signExtend = meta->lldpSigned;
        hint.valueReplayable = meta->lldpLoad;
        hint.floating = meta->lldpDirectLoad && !meta->lldpLoad;
    } else {
        const auto &pf_meta = pkt->req->getXsMetadata();
        hint.offset = pf_meta.prefetchDataOffset;
        hint.size = pf_meta.prefetchDataSize;
        hint.signExtend = pf_meta.prefetchDataSignExtend;
        hint.valueReplayable = pf_meta.prefetchDataReplayable;
        hint.floating = pf_meta.prefetchDataFloating;
    }
    if (!hint.size || hint.offset + hint.size > blkSize ||
        (!pkt->req->isPrefetch() && pkt->req->getSize() != hint.size)) {
        hint.valid = false;
        stats.unsupported++;
    }
    return hint;
}

lldp::Hint
LLDPrefetcher::loadTrain(const PacketPtr &pkt, bool miss)
{
    const bool spatial_pf = isSpatialPrefetch(pkt);
    const bool chained_pf = pkt->req->isPrefetch() &&
        pkt->req->hasXsMetadata() &&
        isLldpPrefetchSource(pkt->req->getXsMetadata().prefetchSource);
    if (chained_pf &&
        unsigned(pkt->req->getXsMetadata().prefetchDepth) >= maxChainDepth)
        return {};
    if (!pkt->isRead() || (!pkt->isDemand() && !spatial_pf && !chained_pf) ||
        pkt->req->isInstFetch() || pkt->req->isUncacheable() ||
        pkt->req->isCacheMaintenance() ||
        (!pkt->req->hasVaddr() && !spatial_pf && !chained_pf) ||
        !pkt->req->hasPC() || !pkt->req->hasContextId() ||
        !pkt->req->hasXsMetadata())
        return {};
    if (spatial_pf)
        stats.spatialLoadTrain++;
    const auto meta = pkt->req->getXsMetadata().instXsMetadata;
    if (!spatial_pf && !chained_pf &&
        (!meta || !meta->lldpDirectLoad || meta->squashed ||
         (!enableFpDirect && !meta->lldpLoad)))
        return {};
    // L1 learns at issue (at address generation for scaled rules). L2
    // learns forwarded loads at its own tag result, on a hit or miss.
    if (!spatial_pf && !chained_pf && !trainingCPU) {
        const auto identity = std::make_pair(meta->lldpContext, meta->seqNum);
        // A split load contributes only its first byte, once per dynamic load.
        if (pkt->req->getVaddr() == meta->lldpLoadLine + meta->lldpLoadOffset &&
            std::find(observedLoads.begin(), observedLoads.end(), identity) ==
                observedLoads.end()) {
            observedLoads.push_back(identity);
            if (observedLoads.size() > 1024)
                observedLoads.pop_front();
            dependenceTrain(meta);
        }
    }
    auto hint = pfHint(pkt);
    if (hint.valid) {
        hint.spatial = spatial_pf;
        hint.chained = chained_pf;
        hint.chainDepth = chained_pf ?
            pkt->req->getXsMetadata().prefetchDepth + 1 : 0;
        if (!hint.valueReplayable) {
            if (hint.floating)
                stats.fpReplayRejected++;
            hint.valid = false;
            return hint;
        }
        if (miss) {
            stats.hints++;
            if (spatial_pf)
                stats.spatialHints++;
        } else if (!chained_pf &&
                   (!cooperation || !cooperation->prepareFieldReplay(pkt, hint))) {
            stats.hitHintsDiscarded++;
            hint.valid = false;
        }
    }
    return hint;
}

void
LLDPrefetcher::queueCandidate(const PacketPtr &demand,
                             const lldp::Hint &hint, Addr addr_c,
                             PrefetchSourceType source, unsigned row,
                             unsigned consumer)
{
    stats.candidates++;
    stats.candidateGenerated++;
    stats.candidatesByType[source]++;
    if (!admitPfControlCandidate(source))
        return;
    const Addr origin_addr = demand->req->hasVaddr() ?
        demand->req->getVaddr() : demand->req->getPaddr();
    PrefetchInfo origin(demand, origin_addr, true,
                        Request::XsMetadata(source));
    PrefetchInfo candidate(origin, blockAddress(addr_c));
    const uint64_t id = allocateCandidateId();
    auto metadata = Request::XsMetadata(
        source, 0, hint.producerPC, hint.generation, id);
    metadata.prefetchDepth = hint.chainDepth;
    metadata.prefetchDataOffset = addr_c & (blkSize - 1);
    auto &entry = table[row];
    auto &sub = entry.consumers[consumer];
    metadata.prefetchConsumerPC = sub.consumerPC;
    metadata.prefetchDataSize = uint8_t(1U << sub.loadSizeLog2);
    metadata.prefetchDataSignExtend = sub.loadSigned;
    metadata.prefetchDataReplayable = sub.loadReplayable;
    metadata.prefetchDataFloating = !sub.loadReplayable;
    candidate.setXsMetadata(metadata);

    DPRINTF(LLDPrefetcher, "candidate source=%s PCc=%#x target=%#x "
            "size=%u signed=%u offset=%u depth=%u\n",
            prefetchSourceTypeName(source), metadata.prefetchConsumerPC,
            addr_c, metadata.prefetchDataSize,
            metadata.prefetchDataSignExtend, metadata.prefetchDataOffset,
            metadata.prefetchDepth);

    AddrPriority command(blockAddress(addr_c), 0, source);
    command.isVA = true;
    command.depth = hint.chainDepth;
    command.forceTranslation = true;
    statsQueued.pfIdentified++;

    // A speculative L2 translation must not suppress a later L1 request.
    if (scanDegree && !pfqMissingTranslation.empty()) {
        scanCancelReason = "demand";
        cancelPending([&](const DeferredPacket &dpp) {
            return dpp.pfInfo.getXsMetadata().prefetchSource ==
                PrefetchSourceType::LLDPScan && dpp.pfInfo.sameAddr(candidate);
        });
        scanCancelReason = nullptr;
    }
    ++entry.candidateCount;
    ++sub.candidateCount;
    if (hint.cooperativeReplay &&
        !cooperation->canQueue(LldpTpCooperation::Field, hint.cooperativeLane,
                               hint.cooperativeRef, curCycle()))
        return;
    if (!insert(demand, candidate, command))
        return;

    stats.candidateQueued++;
    if (hint.cooperativeReplay)
        cooperation->queued(id, LldpTpCooperation::Field, hint.cooperativeRef,
                            hint.cooperativeLane);
    if (cooperation && source == PrefetchSourceType::LLDP &&
        demand->isDemand() && hint.valueReplayable &&
        LldpTpCooperation::eligible(demand)) {
        const auto field = LldpTpCooperation::fieldCode(hint.offset, hint.size,
                                                        hint.signExtend);
        if (field)
            cooperation->bindTraining(id, row, *field,
                                      demand->getAddr() / blkSize, curCycle());
    }
    candidateOwners[id] = {row, consumer, hint.generation,
                           sub.consumerPC, source, sub.aliasGeneration};
}

uint64_t
LLDPrefetcher::allocateCandidateId()
{
    candidateId = (candidateId + 1) & hint_feedback::SequenceMask;
    if (!candidateId)
        ++candidateId;
    return hint_feedback::makeCandidateId(requestorId, candidateId);
}

void
LLDPrefetcher::hintData(const lldp::Hint &hint, const PacketPtr &demand,
                       Addr, const uint8_t *data, unsigned size)
{
    if (!hint.valid || !data || !hint.size || hint.size > 8 ||
        hint.offset + hint.size > size)
        return;
    const auto meta = demand->req->hasXsMetadata() ?
        demand->req->getXsMetadata().instXsMetadata : nullptr;
    if (meta && meta->squashed)
        return;
    // This is an independent last guard before reading any load value.
    if (!hint.valueReplayable || hint.floating ||
        (meta && !meta->lldpLoad)) {
        stats.unsupported++;
        if (hint.floating ||
            (meta && meta->lldpDirectLoad && !meta->lldpLoad))
            stats.fpReplayRejected++;
        return;
    }
    stats.returnedHints++;
    const int row = findProducer(hint.producerPC, demand->req->contextId());
    if (row < 0 || table[row].generation != hint.generation) {
        stats.staleHints++;
        return;
    }
    if (hint.cooperativeReplay && !cooperation->ruleCurrent(demand, hint))
        return;
    const auto value = lldp::loadValue(data + hint.offset, hint.size,
                                        hint.signExtend);
    std::set<Addr> generated;
    const unsigned consumers = hint.cooperativeReplay ? 1 : SubEntries;
    for (unsigned col = 0; col < consumers; ++col) {
        auto &sub = table[row].consumers[col];
        if (!sub.valid || sub.cConf < consumerThreshold || sub.immConf < immediateThreshold)
            continue;
        uint64_t address = value;
        if (!sub.base.replay(sub.chain, baseThreshold, address)) {
            if (sub.chain.needsBase())
                stats.shAddBlocked++;
            else
                stats.unsupported++;
            continue;
        }
        address += uint64_t(sub.loadImm);
        if (!generated.insert(blockAddress(address)).second) {
            stats.duplicates++;
            continue;
        }
        const auto source = hint.chained ? PrefetchSourceType::LLDPC :
            hint.spatial ? PrefetchSourceType::LLDPS :
            PrefetchSourceType::LLDP;
        queueCandidate(demand, hint, address, source, row, col);
        lastReplay = curTick();
        if (size == blkSize && scanDegree && hint.scanRefill &&
            cache->level() == 1 && hasHintDownStream())
            startScan(demand, hint, data, row, blockAddress(address));
        DPRINTF(LLDPrefetcher, "prefetch PCp=%#x PCc=%#x value=%#x va=%#x offset=%u\n",
                hint.producerPC, sub.consumerPC, value, address, hint.offset);
    }
}

void
LLDPrefetcher::startScan(const PacketPtr &pkt, const lldp::Hint &hint,
                         const uint8_t *data, unsigned row, Addr primary)
{
    const unsigned available = hint.forwardFields(blkSize, scanDegree);
    if (!available)
        return;
    if (scans.size() >= scanQueueSize) {
        ++stats.scanFull;
        return;
    }

    const unsigned modeValue = scanHintMode();
    const auto mode = hint_mode::mode(modeValue);
    const unsigned tier = mode == hint_mode::Mode::C ? scanHintTier() : 3;
    bool sampled = false;
    unsigned probeField = 0;
    if (mode == hint_mode::Mode::C && tier == 0) {
        sampled = scanProbe.sample();
        if (sampled)
            probeField = scanProbe.field(
                std::min(available, hint_mode::ScanLimit));
    }
    const auto plan = hint_mode::planScan(mode, available, tier, sampled,
                                          probeField);
    switch (mode) {
      case hint_mode::Mode::A: ++stats.scanModeA; break;
      case hint_mode::Mode::B: ++stats.scanModeB; break;
      case hint_mode::Mode::C: ++stats.scanModeC; break;
      case hint_mode::Mode::D: ++stats.scanModeD; break;
    }
    if (mode == hint_mode::Mode::C)
        ++stats.scanTier[tier];
    if (mode != hint_mode::Mode::A && available > plan.fieldLimit)
        stats.scanFieldCapped += available - plan.fieldLimit;
    if (plan.skip) {
        ++stats.scanThrottleSkipped;
        DPRINTF(TPReplay,
                "ev=scan_skip tick=%llu pcp=%#x pc=%#x ctx=%u row=%u "
                "gen=%llu agen=%llu mode=%u tier=%u available=%u reason=tier0\n",
                (unsigned long long)curTick(),
                (unsigned long long)hint.producerPC,
                (unsigned long long)table[row].consumers[0].consumerPC,
                pkt->req->contextId(), row,
                (unsigned long long)hint.generation,
                (unsigned long long)table[row].consumers[0].aliasGeneration,
                modeValue, tier, available);
        return;
    }

    const uint8_t *first = data + hint.offset + hint.size;
    // Keep the exact rule used for the primary across interleaved training.
    const auto &sub = table[row].consumers[0];
    ScanBatch batch;
    batch.request = std::make_shared<Request>(*pkt->req);
    batch.hint = hint;
    batch.row = row;
    batch.consumerPC = sub.consumerPC;
    batch.aliasGeneration = sub.aliasGeneration;
    batch.chain = sub.chain;
    batch.base = sub.base;
    batch.loadImm = sub.loadImm;
    batch.consumerLoadSizeLog2 = sub.loadSizeLog2;
    batch.consumerLoadSigned = sub.loadSigned;
    batch.consumerLoadReplayable = sub.loadReplayable;
    batch.bytes.assign(first, first + plan.processLimit * hint.size);
    batch.fieldLimit = plan.fieldLimit;
    batch.probeField = plan.probeField;
    batch.probe = plan.probe;
    batch.seen.push_back(primary);
    scans.push_back(std::move(batch));
    ++stats.scanBatches;
    if (plan.probe) {
        ++stats.scanProbeBatches;
        ++stats.scanProbeFields[plan.probeField];
    }
    if (!scanEvent.scheduled())
        schedule(scanEvent, nextCycle());
}

bool
LLDPrefetcher::scanRuleCurrent(const ScanBatch &batch) const
{
    const auto &entry = table[batch.row];
    if (!entry.valid || entry.generation != batch.hint.generation ||
        entry.producerPC != batch.hint.producerPC ||
        entry.context != batch.request->contextId()) {
        return false;
    }
    const auto &sub = entry.consumers[0];
    return sub.valid && sub.consumerPC == batch.consumerPC &&
        sub.aliasGeneration == batch.aliasGeneration &&
        sub.loadImm == batch.loadImm &&
        sub.loadSizeLog2 == batch.consumerLoadSizeLog2 &&
        sub.loadSigned == batch.consumerLoadSigned &&
        sub.loadReplayable == batch.consumerLoadReplayable &&
        sameReplayOperations(sub.chain, batch.chain) &&
        sub.base.value == batch.base.value;
}

void
LLDPrefetcher::scanTick()
{
    if (scans.empty())
        return;
    auto &batch = scans.front();
    const auto &hint = batch.hint;
    if (!scanRuleCurrent(batch)) {
        ++stats.scanStale;
        DPRINTF(TPReplay,
                "ev=scan_stale tick=%llu pcp=%#x pc=%#x ctx=%u row=%u "
                "gen=%llu agen=%llu reason=rule\n",
                (unsigned long long)curTick(),
                (unsigned long long)hint.producerPC,
                (unsigned long long)batch.consumerPC,
                batch.request->contextId(), batch.row,
                (unsigned long long)hint.generation,
                (unsigned long long)batch.aliasGeneration);
        scans.pop_front();
    } else if (lastReplay == curTick() ||
               pfqMissingTranslation.size() >= missingTranslationQueueSize) {
        ++stats.scanBusy;
    } else {
        const unsigned field = batch.cursor / hint.size;
        const auto value = lldp::loadValue(batch.bytes.data() + batch.cursor,
                                           hint.size, hint.signExtend);
        uint64_t address = value;
        const bool valid = batch.base.replay(batch.chain, baseThreshold, address);
        assert(valid);
        address += uint64_t(batch.loadImm);
        batch.cursor += hint.size;
        const Addr line = blockAddress(address);
        const bool duplicate = !lldp::markDistinctLine(batch.seen, line);
        const bool selected = batch.probe ? field == batch.probeField :
            field < batch.fieldLimit;
        if (selected) {
            ++stats.scanFields;
            DPRINTF(LLDPrefetcher, "scan PCp=%#x PCc=%#x offset=%u step=%u "
                    "size=%u value=%#x va=%#x duplicate=%d\n",
                    hint.producerPC, batch.consumerPC, hint.offset,
                    batch.cursor / hint.size, hint.size, value, address,
                    duplicate);
            if (duplicate) {
                ++stats.scanDuplicates;
                DPRINTF(TPReplay,
                        "ev=scan_duplicate tick=%llu pcp=%#x pc=%#x ctx=%u "
                        "row=%u gen=%llu agen=%llu field=%u line=%llu\n",
                        (unsigned long long)curTick(),
                        (unsigned long long)hint.producerPC,
                        (unsigned long long)batch.consumerPC,
                        batch.request->contextId(), batch.row,
                        (unsigned long long)hint.generation,
                        (unsigned long long)batch.aliasGeneration, field,
                        (unsigned long long)(line / blkSize));
            } else {
                queueScan(batch, line, field);
            }
        }
        if (batch.cursor >= batch.bytes.size())
            scans.pop_front();
    }
    if (!scans.empty())
        schedule(scanEvent, nextCycle());
}

HintFieldGateTable::Key
LLDPrefetcher::scanGateKey(const ScanBatch &batch, unsigned field) const
{
    HintFieldGateTable::Key key;
    key.producerPC = batch.hint.producerPC;
    key.generation = batch.hint.generation;
    key.aliasGeneration = batch.aliasGeneration;
    key.context = static_cast<uint32_t>(batch.request->contextId());
    key.row = static_cast<uint8_t>(batch.row);
    key.field = static_cast<uint8_t>(field);
    return key;
}

void
LLDPrefetcher::queueScan(const ScanBatch &batch, Addr line, unsigned field)
{
    constexpr auto source = PrefetchSourceType::LLDPScan;
    const uint32_t ctx = static_cast<uint32_t>(batch.request->contextId());
    const Addr consumer_pc = table[batch.row].consumers[0].consumerPC;
    const bool legacyFeedback = legacyScanFeedbackEnabled();
    auto traceGate = [&](const char *decision, uint64_t candidate_id,
                         const HintFieldGateTable::Admission &admission,
                         const char *feedback) {
        DPRINTF(TPReplay,
                "ev=scan_gate tick=%llu pcp=%#x pc=%#x ctx=%u row=%u "
                "gen=%llu agen=%llu field=%u cid=%llu line=%llu "
                "decision=%s known=%u useful=%u attempts=%u closed=%d "
                "feedback=%s\n",
                (unsigned long long)curTick(),
                (unsigned long long)batch.hint.producerPC,
                (unsigned long long)consumer_pc, ctx, batch.row,
                (unsigned long long)batch.hint.generation,
                (unsigned long long)batch.aliasGeneration, field,
                (unsigned long long)candidate_id,
                (unsigned long long)(line / blkSize), decision,
                admission.known, admission.useful, admission.attempts,
                admission.closed, feedback);
    };

    // Preserve the existing pre-translation duplicate filter.  Scan never
    // enters or updates the ordinary LLDP recent-line filter.
    ++statsQueued.pfIdentified;
    if (tlbFilterSet.count(line)) {
        ++stats.scanFiltered;
        const HintFieldGateTable::Admission rejected{};
        traceGate("filtered", 0, rejected, "none");
        return;
    }

    HintFieldGateTable::Admission admission;
    if (legacyFeedback) {
        const auto key = scanGateKey(batch, field);
        admission = scanGates.admit(key, curTick());
        if (!admission.allow) {
            ++stats.scanGateSkipped;
            traceGate("skip", 0, admission, "none");
            return;
        }
        if (admission.probe)
            ++stats.scanGateProbes;
    }

    const uint64_t id = allocateCandidateId();
    Packet trigger(batch.request, MemCmd::ReadReq);
    PrefetchInfo candidate(&trigger, line, true,
        Request::XsMetadata(source, 0, batch.hint.producerPC,
                            batch.hint.generation, id));
    AddrPriority command(line, -1, source);
    command.forceTranslation = true;
    command.pfahead = true;
    command.pfahead_host = 2;

    bool feedback_sampled = false;
    const char *feedback = "off";
    if (legacyFeedback) {
        HintFeedbackIdentity identity;
        identity.producerPC = batch.hint.producerPC;
        identity.consumerPC = consumer_pc;
        identity.targetLine = line / blkSize;
        identity.generation = batch.hint.generation;
        identity.aliasGeneration = batch.aliasGeneration;
        identity.context = ctx;
        identity.field = static_cast<uint8_t>(field);
        identity.ruleSlot = static_cast<uint8_t>(batch.row);
        const auto allocation = scanFeedback.allocate(
            id, unsigned(source), identity, curTick());
        feedback_sampled = allocation !=
            BoundedHintFeedback<ScanFeedbackSlots>::AllocateResult::Full;
        if (!feedback_sampled)
            ++stats.scanFeedbackFull;
        feedback = feedback_sampled ? "sampled" : "full";
    }

    if (!insert(&trigger, candidate, command)) {
        ++stats.scanFiltered;
        traceGate(admission.probe ? "probe_reject" : "reject", id,
                  admission, feedback);
        if (feedback_sampled) {
            onHintFeedback(unsigned(source), id,
                           HintFeedbackEvent::Dropped);
        }
        return;
    }

    ++stats.scanQueued;
    traceGate(admission.bypass ? "alias_bypass" :
              (admission.probe ? "probe" : "allow"), id, admission,
              feedback);
}

void
LLDPrefetcher::addToQueue(std::list<DeferredPacket> &queue, DeferredPacket &dpp)
{
    const bool scan = &queue == &pfq &&
        dpp.pfInfo.getXsMetadata().prefetchSource == PrefetchSourceType::LLDPScan;
    if (scan) {
        assert(hasHintDownStream() && cache->level() == 1 &&
               dpp.pfahead && dpp.pfahead_host == 2);
        ++stats.scanToL2;
        const auto &meta = dpp.pfInfo.getXsMetadata();
        DPRINTF(TPReplay,
                "ev=scan_to_l2 tick=%llu pcp=%#x ctx=%u gen=%llu "
                "cid=%llu line=%llu\n",
                (unsigned long long)curTick(),
                (unsigned long long)meta.prefetchProducerPC,
                dpp.pfInfo.contextId(),
                (unsigned long long)meta.prefetchGeneration,
                (unsigned long long)meta.prefetchCandidateId,
                (unsigned long long)(dpp.pfInfo.getAddr() / blkSize));
    }
    Queued::addToQueue(queue, dpp);
    if (!scan && &queue == &pfq && !pfq.empty() && packetReady)
        packetReady(pfq.front().tick);
}

void
LLDPrefetcher::rxHint(BaseMMU::Translation *translation)
{
    // Upstream prefetch-ahead packets use the existing downstream interface.
    // Copy the descriptor as WorkerPrefetcher does; its packet is transferred.
    auto *incoming = static_cast<DeferredPacket *>(translation);
    DeferredPacket dpp = *incoming;
    dpp.owner = this;
    if (dpp.pkt && dpp.pkt->req->hasXsMetadata() &&
        dpp.pkt->req->getXsMetadata().prefetchSource !=
            PrefetchSourceType::LLDPScan &&
        dpp.pkt->req->getXsMetadata().prefetchCandidateId &&
        tlbFilterSet.count(blockAddress(dpp.pfInfo.getAddr()))) {
        stats.filtered++;
        prefetchDropped(dpp);
        delete dpp.pkt;
        return;
    }
    if (admitPfControlDeferredPacket(dpp))
        addToQueue(pfq, dpp);
    else {
        prefetchDropped(dpp);
        delete dpp.pkt;
    }
}

void
LLDPrefetcher::preDumpStats()
{
    Queued::preDumpStats();
    stats.dependenceQueueCapacity = dependenceQueueSize;
    stats.validProducers = 0;
    stats.fpProducerEntries = 0;
    stats.fpConsumerEntries = 0;
    for (unsigned i = 0; i <= SubEntries; ++i)
        stats.childrenAtDump[i] = 0;
    for (unsigned i = 0; i <= SubEntries; ++i)
        stats.pcpActiveHistogram[i] = 0;
    for (unsigned row = 0; row < table.size(); ++row) {
        const auto &entry = table[row];
        stats.fpProducerEntries += entry.valid && hasFpDependency(entry);
        stats.pcpProducerPC[row] = entry.producerPC;
        stats.pcpContext[row] = entry.context;
        stats.pcpValid[row] = entry.valid;
        stats.pcpConf[row] = entry.pConf;
        stats.pcpDemandPC[row] = entry.lastDemandPC;
        stats.pcpDemandChainId[row] = entry.lastDemandChainId;
        stats.pcpDemandSource[row] = unsigned(entry.lastDemandSource);
        stats.pcpDemandHits[row] = entry.demandHitCount;
        stats.pcpActivePeak[row] = entry.activePeak;
        stats.pcpConsumerReplacement[row] = entry.consumerReplacement;
        stats.pcpConsumerOverflow[row] = entry.consumerOverflow;
        stats.pcpCandidate[row] = entry.candidateCount;
        stats.pcpUseful[row] = entry.usefulCount;
        stats.pcpLate[row] = entry.lateCount;
        for (unsigned col = 0; col < SubEntries; ++col) {
            const auto &consumer = entry.consumers[col];
            stats.fpConsumerEntries += entry.valid && consumer.valid &&
                (consumer.chain.producerFloating || !consumer.loadReplayable);
            const unsigned idx = row * SubEntries + col;
            stats.consumerValid[idx] = consumer.valid;
            stats.consumerPC[idx] = consumer.consumerPC;
            stats.consumerLength[idx] = consumer.chain.observedLength;
            stats.consumerOp1[idx] = unsigned(consumer.chain.ops[0].op);
            stats.consumerOp2[idx] = unsigned(consumer.chain.ops[1].op);
            stats.consumerImmLoad[idx] = consumer.loadImm;
            stats.consumerImmConf[idx] = consumer.immConf;
            stats.consumerLineConf[idx] = consumer.observer.lineConf;
            stats.consumerOffsetConf[idx] = consumer.observer.offsetConf;
            stats.consumerConf[idx] = consumer.cConf;
            stats.consumerUpdates[idx] = consumer.updateCount;
            stats.consumerReplacements[idx] = consumer.replacementCount;
            stats.consumerExactImmStable[idx] =
                consumer.exactImmStableCount;
            stats.consumerLineImmStable[idx] =
                consumer.lineImmStableCount;
            stats.consumerCandidates[idx] = consumer.candidateCount;
            stats.consumerUseful[idx] = consumer.usefulCount;
            stats.consumerLate[idx] = consumer.lateCount;
            stats.consumerDemandHits[idx] = consumer.demandHitCount;
        }
        if (entry.valid) {
            stats.validProducers++;
            stats.childrenAtDump[validChildren(entry)]++;
            stats.pcpActiveHistogram[validChildren(entry)]++;
        }
    }
}

LLDPrefetcher::Entry *
LLDPrefetcher::feedbackProducer(const CandidateOwner &owner)
{
    if (owner.row >= table.size())
        return nullptr;
    auto &entry = table[owner.row];
    return entry.valid && entry.generation == owner.generation ? &entry : nullptr;
}

LLDPrefetcher::SubEntry *
LLDPrefetcher::feedbackConsumer(const CandidateOwner &owner, Entry &entry)
{
    if (owner.col < entry.consumers.size()) {
        auto &sub = entry.consumers[owner.col];
        if (sub.valid && sub.consumerPC == owner.consumerPC &&
            sub.aliasGeneration == owner.consumerGeneration)
            return &sub;
    }
    ++stats.staleConsumerFeedback;
    return nullptr;
}

void
LLDPrefetcher::notifyPrefetchUseful(PrefetchSourceType source)
{
    Queued::notifyPrefetchUseful(source);
    if (isLldpPrefetchSource(source))
        stats.candidateUseful++;
}

void
LLDPrefetcher::notifyPrefetchUseful(PrefetchSourceType source,
                                    uint64_t candidate_id)
{
    Queued::notifyPrefetchUseful(source);
    if (isLldpPrefetchSource(source) && candidate_id) {
        stats.candidateUseful++;
        const auto it = candidateOwners.find(candidate_id);
        if (it != candidateOwners.end()) {
            if (auto *entry = feedbackProducer(it->second)) {
                entry->usefulCount++;
                if (auto *sub = feedbackConsumer(it->second, *entry))
                    sub->usefulCount++;
            }
        }
        candidateOwners.erase(candidate_id);
    }
}

void
LLDPrefetcher::prefetchUnused(PrefetchSourceType source)
{
    Queued::prefetchUnused(source);
    if (isLldpPrefetchSource(source))
        stats.candidateUnused++;
}

void
LLDPrefetcher::prefetchUnused(PrefetchSourceType source,
                              uint64_t candidate_id)
{
    Queued::prefetchUnused(source);
    if (isLldpPrefetchSource(source) && candidate_id) {
        stats.candidateUnused++;
        candidateOwners.erase(candidate_id);
    }
}

void
LLDPrefetcher::prefetchUnused(Addr paddr, PrefetchSourceType source,
                              uint64_t candidate_id)
{
    prefetchUnused(source, candidate_id);
}

void
LLDPrefetcher::notifyPrefetchMerged(uint64_t candidate_id)
{
    if (!candidate_id)
        return;
    const auto it = candidateOwners.find(candidate_id);
    if (it == candidateOwners.end())
        return;
    stats.candidateMerged++;
    candidateOwners.erase(it);
}

void
LLDPrefetcher::onHintFeedback(unsigned source, uint64_t candidate_id,
                              HintFeedbackEvent event)
{
    constexpr unsigned scan_source =
        unsigned(PrefetchSourceType::LLDPScan);
    if (source != scan_source)
        return;
    if (!legacyScanFeedbackEnabled()) {
        ++stats.scanFeedbackIgnored;
        return;
    }

    const uint64_t tick = curTick();
    const auto *snapshot = scanFeedback.peek(candidate_id, tick);
    HintFeedbackIdentity identity{};
    unsigned stored_source = source;
    if (snapshot) {
        identity = snapshot->identity;
        stored_source = snapshot->source;
    }

    const auto result = scanFeedback.apply(candidate_id, event, tick);
    const bool accepted =
        result == BoundedHintFeedback<ScanFeedbackSlots>::ApplyResult::Observed ||
        result == BoundedHintFeedback<ScanFeedbackSlots>::ApplyResult::Finalized;
    const char *status = "ok";
    switch (result) {
      case BoundedHintFeedback<ScanFeedbackSlots>::ApplyResult::Observed:
        status = "observed";
        break;
      case BoundedHintFeedback<ScanFeedbackSlots>::ApplyResult::Finalized:
        status = "final";
        break;
      case BoundedHintFeedback<ScanFeedbackSlots>::ApplyResult::AlreadySeen:
        status = "duplicate";
        break;
      case BoundedHintFeedback<ScanFeedbackSlots>::ApplyResult::AlreadyFinal:
        status = "already_final";
        break;
      case BoundedHintFeedback<ScanFeedbackSlots>::ApplyResult::Missing:
        status = "missing";
        break;
      case BoundedHintFeedback<ScanFeedbackSlots>::ApplyResult::Expired:
        status = "expired";
        break;
      case BoundedHintFeedback<ScanFeedbackSlots>::ApplyResult::Stale:
        status = "stale";
        break;
      case BoundedHintFeedback<ScanFeedbackSlots>::ApplyResult::Invalid:
        status = "invalid";
        break;
    }
    if (!accepted) {
        ++stats.scanFeedbackStale;
        DPRINTF(TPReplay,
                "ev=scan_feedback tick=%llu src=%s cid=%llu type=%s "
                "status=%s\n",
                (unsigned long long)tick, prefetchSourceTypeName(source),
                (unsigned long long)candidate_id,
                hintFeedbackEventName(event), status);
        return;
    }

    switch (event) {
      case HintFeedbackEvent::Received: ++stats.scanFeedbackReceived; break;
      case HintFeedbackEvent::Queued: ++stats.scanFeedbackQueued; break;
      case HintFeedbackEvent::Sent: ++stats.scanFeedbackSent; break;
      case HintFeedbackEvent::Demand: ++stats.scanFeedbackDemand; break;
      case HintFeedbackEvent::Timely: ++stats.scanFeedbackTimely; break;
      case HintFeedbackEvent::NotReady: ++stats.scanFeedbackNotReady; break;
      case HintFeedbackEvent::Late: ++stats.scanFeedbackLate; break;
      case HintFeedbackEvent::UpperPrefetch:
        ++stats.scanFeedbackUpper;
        break;
      case HintFeedbackEvent::Unused: ++stats.scanFeedbackUnused; break;
      case HintFeedbackEvent::Dropped: ++stats.scanFeedbackDropped; break;
      case HintFeedbackEvent::DuplicateCache:
      case HintFeedbackEvent::DuplicateMshr:
      case HintFeedbackEvent::DuplicateWb:
        ++stats.scanFeedbackDuplicate;
        break;
      case HintFeedbackEvent::Cancelled:
        ++stats.scanFeedbackCancelled;
        break;
      case HintFeedbackEvent::Neutral:
        break;
    }

    uint32_t known = 0;
    uint32_t useful = 0;
    bool closed = false;
    if (stored_source == scan_source &&
        (event == HintFeedbackEvent::Timely ||
         event == HintFeedbackEvent::Unused)) {
        HintFieldGateTable::Key key;
        key.producerPC = identity.producerPC;
        key.generation = identity.generation;
        key.aliasGeneration = identity.aliasGeneration;
        key.context = identity.context;
        key.row = identity.ruleSlot;
        key.field = identity.field;
        const auto outcome = scanGates.record(
            key, event == HintFeedbackEvent::Timely ?
                HintFieldGateTable::Outcome::Timely :
                HintFieldGateTable::Outcome::Unused,
            tick);
        known = outcome.known;
        useful = outcome.useful;
        closed = outcome.closed;
        if (outcome.matched) {
            ++stats.scanGateOutcomes;
            if (event == HintFeedbackEvent::Timely)
                ++stats.scanGateUseful;
            if (outcome.closedNow)
                ++stats.scanGateDisabled;
            if (outcome.recovered)
                ++stats.scanGateRecovered;
        }
    }

    DPRINTF(TPReplay,
            "ev=scan_feedback tick=%llu pcp=%#x pc=%#x ctx=%u row=%u "
            "gen=%llu agen=%llu field=%u cid=%llu line=%llu type=%s "
            "status=%s known=%u useful=%u closed=%d\n",
            (unsigned long long)tick,
            (unsigned long long)identity.producerPC,
            (unsigned long long)identity.consumerPC, identity.context,
            identity.ruleSlot, (unsigned long long)identity.generation,
            (unsigned long long)identity.aliasGeneration, identity.field,
            (unsigned long long)candidate_id,
            (unsigned long long)identity.targetLine,
            hintFeedbackEventName(event), status, known, useful, closed);
}

void
LLDPrefetcher::notifyCandidateDemand(uint64_t candidate_id,
                                     const PacketPtr &demand)
{
    if (!candidate_id || !demand || !demand->req)
        return;
    const auto it = candidateOwners.find(candidate_id);
    if (it == candidateOwners.end())
        return;
    auto *entry = feedbackProducer(it->second);
    if (!entry)
        return;
    entry->lastDemandPC = demand->req->hasPC() ? demand->req->getPC() : 0;
    entry->lastDemandChainId = it->second.generation;
    entry->lastDemandSource = it->second.source;
    entry->demandHitCount++;
    if (auto *sub = feedbackConsumer(it->second, *entry))
        sub->demandHitCount++;
}

void
LLDPrefetcher::pfHitInCache(PrefetchSourceType source)
{
    Queued::pfHitInCache(source);
    if (isLldpPrefetchSource(source)) {
        stats.candidateCacheHit++;
        stats.candidateLate++;
    }
}

void
LLDPrefetcher::pfHitInCache(PrefetchSourceType source,
                            uint64_t candidate_id)
{
    Queued::pfHitInCache(source);
    if (isLldpPrefetchSource(source)) {
        stats.candidateCacheHit++;
        stats.candidateLate++;
    }
    if (isLldpPrefetchSource(source) && candidate_id) {
        const auto it = candidateOwners.find(candidate_id);
        if (it != candidateOwners.end()) {
            if (auto *entry = feedbackProducer(it->second)) {
                entry->lateCount++;
                if (auto *sub = feedbackConsumer(it->second, *entry))
                    sub->lateCount++;
            }
        }
        candidateOwners.erase(candidate_id);
    }
}

void
LLDPrefetcher::pfHitInMSHR(PrefetchSourceType source)
{
    Queued::pfHitInMSHR(source);
    if (isLldpPrefetchSource(source)) {
        stats.candidateMshrHit++;
        stats.candidateLate++;
    }
}

void
LLDPrefetcher::pfHitInMSHR(PrefetchSourceType source,
                           uint64_t candidate_id)
{
    Queued::pfHitInMSHR(source);
    if (isLldpPrefetchSource(source)) {
        stats.candidateMshrHit++;
        stats.candidateLate++;
    }
    if (isLldpPrefetchSource(source) && candidate_id) {
        const auto it = candidateOwners.find(candidate_id);
        if (it != candidateOwners.end()) {
            if (auto *entry = feedbackProducer(it->second)) {
                entry->lateCount++;
                if (auto *sub = feedbackConsumer(it->second, *entry))
                    sub->lateCount++;
            }
        }
        candidateOwners.erase(candidate_id);
    }
}

void
LLDPrefetcher::pfHitInWB(PrefetchSourceType source)
{
    Queued::pfHitInWB(source);
    if (isLldpPrefetchSource(source)) {
        stats.candidateWbHit++;
        stats.candidateLate++;
    }
}

void
LLDPrefetcher::pfHitInWB(PrefetchSourceType source,
                         uint64_t candidate_id)
{
    Queued::pfHitInWB(source);
    if (isLldpPrefetchSource(source)) {
        stats.candidateWbHit++;
        stats.candidateLate++;
    }
    if (isLldpPrefetchSource(source) && candidate_id) {
        const auto it = candidateOwners.find(candidate_id);
        if (it != candidateOwners.end()) {
            if (auto *entry = feedbackProducer(it->second)) {
                entry->lateCount++;
                if (auto *sub = feedbackConsumer(it->second, *entry))
                    sub->lateCount++;
            }
        }
        candidateOwners.erase(candidate_id);
    }
}

void
LLDPrefetcher::recordIssuedPrefetchStats(const PacketPtr &pkt)
{
    Base::recordIssuedPrefetchStats(pkt);
    if (pkt && pkt->req && pkt->req->hasXsMetadata() &&
        isLldpPrefetchSource(pkt->req->getXsMetadata().prefetchSource) &&
        pkt->req->getXsMetadata().prefetchCandidateId) {
        stats.candidateIssued++;
        const auto id = pkt->req->getXsMetadata().prefetchCandidateId;
        const auto it = candidateOwners.find(id);
        if (it != candidateOwners.end()) {
            auto *entry = feedbackProducer(it->second);
            if (entry && entry->consumers[it->second.col].chain.needsBase())
                stats.shAddIssued++;
        }
    }
}
} // namespace prefetch
} // namespace gem5
