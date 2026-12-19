#include "mem/cache/prefetch/l2_composite_with_worker.hh"

#include <algorithm>
#include <utility>

#include "debug/CDPFilter.hh"
#include "debug/HWPrefetch.hh"
#include "mem/cache/prefetch/composite_with_worker.hh"
#include "mem/cache/prefetch/lldp.hh"
#include "mem/cache/xs_l2/SlicedCacheAccessor.hh"

namespace gem5
{
GEM5_DEPRECATED_NAMESPACE(Prefetcher, prefetch);
namespace prefetch
{

L2CompositeWithWorkerPrefetcher::L2CompositeWithWorkerPrefetcher(const L2CompositeWithWorkerPrefetcherParams &p)
    : CompositeWithWorkerPrefetcher(p),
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
      enableLLDP(p.enable_lldp),
      offloadLowAccuracy(p.offload_low_accuracy)
{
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

    if (xsRtlPfFrameworkEnabled()) {
        fatal_if(enableCMC || enableDespacitoStream,
                 "%s: CMC and Despacito Stream require the legacy queue. "
                 "Set use_xs_rtl_pf_framework=False or disable both sources.",
                 name());
        if (enableBOP) {
            // Each producer owns its buffer and shares the parent scheduler.
            constexpr unsigned destinationLevel = 2;
            constexpr unsigned vbopEntries = 16;
            // PBOP has a producer stage and one skid entry for a stalled output.
            constexpr unsigned pbopEntries = 2;
            largeBOP->enableXsRtlPfFramework(
                *this, destinationLevel, vbopEntries, "vbopBuffer");
            largeBOP->getRequestBuffer()->setLeafReturnExtraCycles(p.leaf_return_extra_cycles);
            smallBOP->enableXsRtlPfFramework(
                *this, destinationLevel, pbopEntries, "pbopBuffer");
        }
        if (enableCDP) {
            cdp->enableXsRtlPfFramework(*this);
            cdp->getRequestBuffer()->setLeafReturnExtraCycles(p.leaf_return_extra_cycles);
        }
    }
}

const PFRequestBuffer *
L2CompositeWithWorkerPrefetcher::getRequestBuffer(OutputSource source) const
{
    switch (source) {
      case OutputSource::Vbop:
        return largeBOP->getRequestBuffer();
      case OutputSource::Pbop:
        return smallBOP->getRequestBuffer();
      case OutputSource::Cdp:
        return cdp->getRequestBuffer();
      default:
        return nullptr;
    }
}

PFRequestBuffer *
L2CompositeWithWorkerPrefetcher::getRequestBuffer(OutputSource source)
{
    return const_cast<PFRequestBuffer *>(
        std::as_const(*this).getRequestBuffer(source));
}

std::optional<ReadyPrefetch>
L2CompositeWithWorkerPrefetcher::peekReadyPrefetch(OutputSource source, Tick now) const
{
    if (const auto *buffer = getRequestBuffer(source)) {
        return buffer->peekReadyPrefetch(now);
    }
    // The Receiver already owns a complete packet from L1.
    if (source == OutputSource::Receiver && pendingL1Hint &&
        receiverReadyTick <= now) {
        return ReadyPrefetch{pendingL1Hint->getAddr(), receiverGeneration};
    }
    return std::nullopt;
}

PacketPtr
L2CompositeWithWorkerPrefetcher::takeReadyPrefetch(OutputSource source,
                                                   uint64_t handle)
{
    PacketPtr pkt = nullptr;
    if (auto *buffer = getRequestBuffer(source)) {
        pkt = buffer->takeReadyPrefetch(handle);
    } else if (const auto candidate = peekReadyPrefetch(source, curTick());
               candidate && candidate->handle == handle) {
        pkt = pendingL1Hint.release();
        receiverReadyTick = MaxTick;
        prefetchStats.pfaheadProcess++;
    }

    if (pkt) {
        // Count source dequeue here. The forwarder tracks actual issue.
        recordPrefetchDequeued(pkt);
    }
    return pkt;
}

Tick
L2CompositeWithWorkerPrefetcher::nextSourceReadyTime(OutputSource source) const
{
    if (source == OutputSource::Receiver) {
        return receiverReadyTick;
    }
    const auto *buffer = getRequestBuffer(source);
    return buffer ? buffer->nextPrefetchReadyTime() : MaxTick;
}

Tick
L2CompositeWithWorkerPrefetcher::nextOutputReadyTime() const
{
    Tick readyTick = MaxTick;
    for (const auto source : outputPriority) {
        readyTick = std::min(readyTick, nextSourceReadyTime(source));
    }
    return readyTick;
}

PFRequestBuffer *
L2CompositeWithWorkerPrefetcher::selectBufferForTranslation()
{
    // PBOP competes for this port when cross-page prefetching is enabled.
    static constexpr std::array translationPriority = {
        OutputSource::Vbop,
        OutputSource::Cdp,
        OutputSource::Pbop,
    };
    for (const auto source : translationPriority) {
        auto *buffer = getRequestBuffer(source);
        if (buffer && buffer->hasPendingTranslation()) {
            return buffer;
        }
    }
    return nullptr;
}

void
L2CompositeWithWorkerPrefetcher::processPrefetchBuffers()
{
    if (auto *buffer = selectBufferForTranslation()) {
        buffer->issueTranslation();
    }

    // CDP selects a slot for the next cycle, even when the port was idle.
    if (auto *cdp_buffer = getRequestBuffer(OutputSource::Cdp)) {
        cdp_buffer->selectTranslationCandidate();
    }
    if (selectBufferForTranslation()) {
        schedulePrefetchBufferProcessing();
    }
}

void
L2CompositeWithWorkerPrefetcher::prefetchUnused(Addr paddr, PrefetchSourceType pfSource)
{
    Base::prefetchUnused(pfSource);
    if (pfSource == PrefetchSourceType::CDP) {
        cdp->recordUnusedPrefetch(paddr);
    }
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
    auto *hint = static_cast<DeferredPacket *>(translation);
    if (xsRtlPfFrameworkEnabled()) {
        // An upstream legacy queue can also feed the aligned Receiver.
        const unsigned destination = hint->pfahead ? hint->pfahead_host :
                                                    cache->level();
        recvPrefetchHint(hint->pkt, destination, hint->tick);
    } else if (shouldOffloadHint(
                   hint->pfInfo.getXsMetadata().prefetchSource)) {
        hintDownStream->rxHint(translation);
    } else {
        WorkerPrefetcher::rxHint(translation);
    }
}

bool
L2CompositeWithWorkerPrefetcher::shouldOffloadHint(
    PrefetchSourceType source)
{
    if (!offloadLowAccuracy || !hasHintDownStream()) {
        return false;
    }
    source = sanitizePfControlSourceType(source);
    const auto dequeued = prefetchStats.pfDequeued.value();
    const auto source_dequeued = prefetchStats.pfDequeued_srcs[source].value();
    if (!dequeued || !source_dequeued) {
        return false;
    }
    const float cdp_ratio =
        prefetchStats.pfDequeued_srcs[PrefetchSourceType::CDP].value() / dequeued;
    const float accuracy =
        prefetchStats.pfUseful_srcs[source].value() / source_dequeued;
    return cdp_ratio > 0.5f && accuracy < 0.5f;
}

void
L2CompositeWithWorkerPrefetcher::recvPrefetchHint(PacketPtr pkt,
                                                  unsigned destination,
                                                  Tick readyTick)
{
    if (xsRtlPfFrameworkEnabled()) {
        // Resolve optional offload before competing for the Receiver slot.
        if (destination <= cache->level() &&
            shouldOffloadHint(pkt->getPFSource())) {
            destination = cache->level() + 1;
        }
        if (destination <= cache->level()) {
            acceptLocalL1Hint(pkt, readyTick);
        } else if (hasHintDownStream()) {
            workerStats.hintsOffloaded++;
            sendPrefetchHint(pkt, destination, readyTick);
        } else {
            delete pkt;
        }
    } else {
        Queued::recvPrefetchHint(pkt, destination, readyTick);
    }
}

void
L2CompositeWithWorkerPrefetcher::acceptLocalL1Hint(PacketPtr pkt, Tick readyTick)
{
    workerStats.hintsReceived++;
    // The aligned L1 sends one local hint per wrapper cycle. A legacy rxHint()
    // burst or a faster sender can arrive before the wrapper takes the first.
    if (pendingL1Hint) {
        delete pkt;
        return;
    }
    pendingL1Hint.reset(pkt);
    receiverReadyTick = readyTick;
    ++receiverGeneration;
    notifyPrefetchReady(receiverReadyTick);
}

bool
L2CompositeWithWorkerPrefetcher::admitIncomingPrefetchPacket(const PacketPtr &pkt)
{
    if (xsRtlPfFrameworkEnabled()) {
        return true;
    } else {
        return Queued::admitIncomingPrefetchPacket(pkt);
    }
}

void
L2CompositeWithWorkerPrefetcher::probeNotify(const PacketPtr &pkt, bool miss)
{
    if (xsRtlPfFrameworkEnabled() && enableCDP) {
        cdp->trainPhysicalFilter(pkt, miss);
    }
    CompositeWithWorkerPrefetcher::probeNotify(pkt, miss);
}

void
L2CompositeWithWorkerPrefetcher::notify(const PacketPtr &pkt, const PrefetchInfo &pfi)
{
    WorkerPrefetcher::notify(pkt, pfi);
    Queued::notify(pkt, pfi);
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

    if (!xsRtlPfFrameworkEnabled() && !addressGenBuffer.empty()) {
        assert(pkt->req->hasVaddr());
        postNotifyInsert(pkt, addressGenBuffer);
    }
    addressGenBuffer.clear();
}

void
L2CompositeWithWorkerPrefetcher::setParentInfo(System *sys, ProbeManager *pm, CacheAccessor* _cache, unsigned blk_size)
{
    fatal_if(xsRtlPfFrameworkEnabled() &&
                 !dynamic_cast<SlicedCacheAccessor *>(_cache),
             "%s: use_xs_rtl_pf_framework requires an L2CacheWrapper",
             name());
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
    if (enableLLDP)
        lldp->regProbeListeners();
}

void
L2CompositeWithWorkerPrefetcher::setPacketReadyCallback(
    std::function<void(Tick)> callback)
{
    if (enableLLDP)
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
    const bool lldpReady = enableLLDP &&
        lldp->nextPrefetchReadyTime() <= curTick();
    const bool queuedReady = Queued::nextPrefetchReadyTime() <= curTick();
    if (lldpReady && (!queuedReady || preferLLDP)) {
        preferLLDP = false;
        return lldp->getPacket();
    }
    if (queuedReady) {
        preferLLDP = true;
        return Queued::getPacket();
    }
    return nullptr;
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
                                           const uint8_t *data, unsigned size)
{
    if (enableLLDP)
        lldp->hintData(hint, demand, data, size);
}

void
L2CompositeWithWorkerPrefetcher::notifyFill(const PacketPtr &pkt)
{
    if (enableCDP) {
        cdp->notifyFill(pkt, addressGenBuffer);
    }

    if (!xsRtlPfFrameworkEnabled() && !addressGenBuffer.empty()) {
        assert(pkt->req->hasVaddr());
        postNotifyInsert(pkt, addressGenBuffer);
    }
    addressGenBuffer.clear();
}

}  // namespace prefetch
}  // namespace gem5
