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
      offloadLowAccuracy(p.offload_low_accuracy),
      rtlTlbPort(p.rtl_tlb_port), tlbPortStats(this)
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
    cdp->setRtlTlbArbiter([this] { return grantCdpTranslation(); });
    if (p.rtl_bop_buffer && cdp->rtlEnabled())
        bopRtl = std::make_unique<BOPRtl>(*this);
}

void
L2CompositeWithWorkerPrefetcher::insert(const PacketPtr &pkt,
    PrefetchInfo &new_pfi, const AddrPriority &addr_prio)
{
    if (bopRtl && addr_prio.pfSource == PrefetchSourceType::HWP_BOP) {
        bopRtl->insert(pkt, addr_prio.addr);
        return;
    }
    Queued::insert(pkt, new_pfi, addr_prio);
}

L2CompositeWithWorkerPrefetcher::TlbPortStats::TlbPortStats(
    statistics::Group *parent)
    : statistics::Group(parent, "rtlTlbPort"),
      ADD_STAT(queuedGrants, statistics::units::Count::get(), "Queued L2 TLB grants"),
      ADD_STAT(cdpGrants, statistics::units::Count::get(), "CDP L2 TLB grants"),
      ADD_STAT(queuedStalls, statistics::units::Count::get(), "Queued L2 TLB port stalls"),
      ADD_STAT(cdpStalls, statistics::units::Count::get(), "CDP L2 TLB port stalls")
{
}

bool
L2CompositeWithWorkerPrefetcher::grantQueuedTranslation()
{
    if (!rtlTlbPort || !cdp->rtlEnabled())
        return true;
    const bool granted = translationPort.grant(uint64_t(curCycle()));
    (granted ? tlbPortStats.queuedGrants : tlbPortStats.queuedStalls)++;
    return granted;
}

bool
L2CompositeWithWorkerPrefetcher::grantCdpTranslation()
{
    if (!rtlTlbPort || !cdp->rtlEnabled())
        return true;
    const bool bop_waiting = (bopRtl && bopRtl->wantsTranslation()) ||
        std::any_of(pfqMissingTranslation.begin(),
        pfqMissingTranslation.end(),
        [](const auto &dp) { return !dp.ongoingTranslation; });
    const bool granted = translationPort.grant(uint64_t(curCycle()), bop_waiting);
    (granted ? tlbPortStats.cdpGrants : tlbPortStats.cdpStalls)++;
    return granted;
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
            if (!cdp->rtlEnabled() &&
                cdp->needFilter(dpp.pkt->req->getPaddr())) {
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
        largeBOP->calculatePrefetch(
            pfi, addresses, late && pf_source == PrefetchSourceType::HWP_BOP);
        smallBOP->calculatePrefetch(
            pfi, addresses, late &&
                pf_source == PrefetchSourceType::HWP_PBOP);
    }
    if (enableDespacitoStream) {
        despacitoStream->calculatePrefetch(pfi, addresses, late && pf_source == PrefetchSourceType::DespacitoStream);
    }
}

void
L2CompositeWithWorkerPrefetcher::rxHint(BaseMMU::Translation *dpp)
{
    if (offloadLowAccuracy) {
        auto ptr = reinterpret_cast<DeferredPacket *>(dpp);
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

void
L2CompositeWithWorkerPrefetcher::probeNotify(const PacketPtr &pkt, bool miss)
{
    if (enableCDP && cdp->rtlEnabled())
        cdp->observeRtlAccess(pkt, miss);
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
    cdp->addTLB(tlb, functional);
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
L2CompositeWithWorkerPrefetcher::setPacketAdmissionCallback(
    std::function<bool(Addr)> callback)
{
    bankAdmission = callback;
    cdp->setPacketAdmissionCallback(std::move(callback));
}

void
L2CompositeWithWorkerPrefetcher::setPacketReadyCallback(
    std::function<void(Tick)> callback)
{
    if (enableLLDP)
        lldp->setPacketReadyCallback(callback);
    if (enableCDP)
        cdp->setPacketReadyCallback(callback);
    Base::setPacketReadyCallback(std::move(callback));
}

bool
L2CompositeWithWorkerPrefetcher::hasPendingPacket()
{
    return Queued::hasPendingPacket() ||
        (bopRtl && bopRtl->readyTime() <= curTick()) ||
        (enableCDP && cdp->rtlReadyTime() <= curTick()) ||
        (enableLLDP && lldp->hasPendingPacket());
}

PacketPtr
L2CompositeWithWorkerPrefetcher::getPacket()
{
    const bool lldpReady = enableLLDP &&
        lldp->nextPrefetchReadyTime() <= curTick();
    const bool queuedReady = Queued::nextPrefetchReadyTime() <= curTick();
    const bool bopReady = bopRtl && bopRtl->readyTime() <= curTick();
    const bool queuedAdmitted = queuedReady &&
        (!bopRtl || !bankAdmission ||
         bankAdmission(pfq.front().pkt->getAddr()));
    // Receiver hints precede virtual BOP; physical BOP follows it. The
    // existing queued-source order remains owned by the parent queue.
    const bool receiverReady = queuedAdmitted &&
        pfq.front().pkt->req->getPFSource() != PrefetchSourceType::HWP_PBOP;
    if (lldpReady && (!queuedReady || preferLLDP)) {
        preferLLDP = false;
        return lldp->getPacket();
    }
    if (bopReady && !receiverReady) {
        if (auto pkt = bopRtl->getPacket())
            return pkt;
    }
    if (queuedAdmitted) {
        preferLLDP = true;
        return Queued::getPacket();
    }
    if (enableCDP && cdp->rtlReadyTime() <= curTick())
        return cdp->getRtlPacket();
    return nullptr;
}

Tick
L2CompositeWithWorkerPrefetcher::nextPrefetchDeadline() const
{
    const auto deadline = [this](Tick ready) {
        if (ready == MaxTick)
            return MaxTick;
        const Tick end = ready + clockPeriod() - 1;
        // A previous CDP pulse may still be present before its cycle event
        // clears it. It must not hide a current BOP sampling deadline.
        return end > curTick() ? end : MaxTick;
    };
    return std::min(deadline(enableCDP ? cdp->rtlReadyTime() : MaxTick),
                    deadline(bopRtl ? bopRtl->readyTime() : MaxTick));
}

Tick
L2CompositeWithWorkerPrefetcher::nextPrefetchReadyTime() const
{
    const Tick parent = std::min(Queued::nextPrefetchReadyTime(),
        bopRtl ? bopRtl->readyTime() : MaxTick);
    const Tick cdp_ready = enableCDP ? cdp->rtlReadyTime() : MaxTick;
    const Tick queued = std::min(parent, cdp_ready);
    return enableLLDP ? std::min(queued, lldp->nextPrefetchReadyTime()) : queued;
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
