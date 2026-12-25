#include "mem/cache/prefetch/l2_composite_with_worker.hh"

#include <algorithm>
#include <utility>

#include "debug/CDPFilter.hh"
#include "debug/HWPrefetch.hh"
#include "mem/cache/prefetch/composite_with_worker.hh"
#include "mem/cache/prefetch/lldp.hh"

namespace gem5
{
GEM5_DEPRECATED_NAMESPACE(Prefetcher, prefetch);
namespace prefetch
{

L2CompositeWithWorkerPrefetcher::L2CompositeWithWorkerPrefetcher(const L2CompositeWithWorkerPrefetcherParams &p)
    : CompositeWithWorkerPrefetcher(p),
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
L2CompositeWithWorkerPrefetcher::rxHint(BaseMMU::Translation *dpp)
{
    const auto *ptr = static_cast<DeferredPacket *>(dpp);
    // A scan is terminal at L2, even if the L3 hint link is enabled.
    if (offloadLowAccuracy &&
        ptr->pfInfo.getXsMetadata().prefetchSource != PrefetchSourceType::LLDPScan) {
        float cdp_ratio =
            (prefetchStats.pfDequeued_srcs[PrefetchSourceType::CDP].value()) /
            (prefetchStats.pfDequeued.value());
        float acc = (prefetchStats.pfUseful_srcs[ptr->pfInfo.getXsMetadata().prefetchSource].value()) /
                    (prefetchStats.pfDequeued_srcs[ptr->pfInfo.getXsMetadata().prefetchSource].value());

        if (hasHintDownStream() && cdp_ratio > 0.5 && acc < 0.5) {
            hintDownStream->rxHint(dpp);
            return;
        }
    }
    // don't offload or accurate enough
    WorkerPrefetcher::rxHint(dpp);
}

static bool
isDataDemand(const PacketPtr &pkt)
{
    return pkt->isDemand() && pkt->cmd != MemCmd::StorePFTrain &&
        !pkt->req->isInstFetch() && !pkt->req->isPrefetch() &&
        !pkt->req->isUncacheable() && !pkt->req->isCacheMaintenance();
}

void
L2CompositeWithWorkerPrefetcher::notifyPrefetchDemandHit(
    PrefetchSourceType source, uint64_t id, const PacketPtr &pkt,
    bool ready, bool miss)
{
    if (source == PrefetchSourceType::LLDPScan && !miss) {
        if (isDataDemand(pkt)) {
            ++lldpScanDemandHits;
            lldpScanReadyHits += ready;
        } else if (pkt->req->isPrefetch()) {
            ++lldpScanPrefetchHits;
        }
    }
    Base::notifyPrefetchDemandHit(source, id, pkt, ready, miss);
}

void
L2CompositeWithWorkerPrefetcher::notifyPrefetchDemandMerge(
    PrefetchSourceType source, const PacketPtr &pkt)
{
    if (source == PrefetchSourceType::LLDPScan && isDataDemand(pkt))
        ++lldpScanDemandMerges;
}

void
L2CompositeWithWorkerPrefetcher::notifyPrefetchSent(const PacketPtr &pkt)
{
    if (pkt->req->hasXsMetadata() &&
        pkt->req->getXsMetadata().prefetchSource == PrefetchSourceType::LLDPScan)
        ++lldpScanDownstream;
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
    if (enableLLDP)
        lldp->notifyPrefetchUseful(source, candidate_id);
}

void
L2CompositeWithWorkerPrefetcher::notifyPrefetchMerged(uint64_t candidate_id)
{
    if (enableLLDP)
        lldp->notifyPrefetchMerged(candidate_id);
}

void
L2CompositeWithWorkerPrefetcher::notifyCandidateDemand(
    uint64_t candidate_id, const PacketPtr &demand)
{
    if (enableLLDP)
        lldp->notifyCandidateDemand(candidate_id, demand);
}

void
L2CompositeWithWorkerPrefetcher::pfHitInCache(
    PrefetchSourceType source, uint64_t candidate_id)
{
    CompositeWithWorkerPrefetcher::pfHitInCache(source);
    if (enableLLDP)
        lldp->pfHitInCache(source, candidate_id);
}

void
L2CompositeWithWorkerPrefetcher::pfHitInMSHR(
    PrefetchSourceType source, uint64_t candidate_id)
{
    CompositeWithWorkerPrefetcher::pfHitInMSHR(source);
    if (enableLLDP)
        lldp->pfHitInMSHR(source, candidate_id);
}

void
L2CompositeWithWorkerPrefetcher::pfHitInWB(
    PrefetchSourceType source, uint64_t candidate_id)
{
    CompositeWithWorkerPrefetcher::pfHitInWB(source);
    if (enableLLDP)
        lldp->pfHitInWB(source, candidate_id);
}

void
L2CompositeWithWorkerPrefetcher::prefetchUnused(
    Addr paddr, PrefetchSourceType source, uint64_t candidate_id)
{
    L2CompositeWithWorkerPrefetcher::prefetchUnused(paddr, source);
    if (enableLLDP)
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
