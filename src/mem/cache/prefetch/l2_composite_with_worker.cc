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
      compoundBOP(p.compound_bop),
      cmc(p.cmc),
      despacitoStream(p.despacito_stream),
      enableBOP(p.enable_bop),
      useCompoundBOP(p.use_compound_bop),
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
    compoundBOP->setSharedFilterContextQualified(true);
    cmc->setSharedFilterContextQualified(true);
    despacitoStream->setSharedFilterContextQualified(true);
    cdp->pfLRUFilter = &pfLRUFilter;
    largeBOP->filter = &pfLRUFilter;
    smallBOP->filter = &pfLRUFilter;
    cmc->filter = &pfLRUFilter;
    despacitoStream->filter = &pfLRUFilter;
    assert(lldp);
    assert(compoundBOP);
    fatal_if(useCompoundBOP && !usePFBuffer,
        "%s: Compound BOP requires the parent prefetch buffer for its "
        "one-request-per-cycle output model", name());
    cdp->parentRid = p.sys->getRequestorId(this);
}

void
L2CompositeWithWorkerPrefetcher::prefetchUnused(Addr paddr, PrefetchSourceType pfSource)
{
    Base::prefetchUnused(pfSource);
    if (pfSource == PrefetchSourceType::CDP) {
        cdp->recordUnusedPrefetch(paddr);
    } else if (useCompoundBOP &&
            pfSource == PrefetchSourceType::HWP_BOP) {
        compoundBOP->recordUnused(paddr);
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
        const bool bop_late = late &&
            pf_source == PrefetchSourceType::HWP_BOP;
        const Addr pc = pfi.hasPC() ? pfi.getPC() : 0;
        const uint64_t context_id = pfi.hasContextId() ?
            pfi.contextId() : 0;
        if (useCompoundBOP) {
            if (archDBer && archDBer->dumpBopInputTrace &&
                activeAccessSeq != 0) {
                archDBer->bopInputTraceWrite(
                    activeAccessSeq, curTick(), "CompoundBOP", pfi.getAddr(),
                    compoundBOP->getRRInsertCount(), pfi.isCacheMiss(),
                    bop_late, static_cast<int>(pf_source), pc, pfi.hasPC(),
                    context_id, pfi.hasContextId());
            }
            compoundBOP->calculatePrefetch(
                pfi, addresses, bop_late, activePrefetchMerge);
        } else {
            if (archDBer && archDBer->dumpBopInputTrace &&
                activeAccessSeq != 0) {
                archDBer->bopInputTraceWrite(
                    activeAccessSeq, curTick(), "VBOP", pfi.getAddr(),
                    largeBOP->getRRInsertCount(), pfi.isCacheMiss(), bop_late,
                    static_cast<int>(pf_source), pc, pfi.hasPC(), context_id,
                    pfi.hasContextId());
            }
            largeBOP->calculatePrefetch(pfi, addresses, bop_late);
            if (archDBer && archDBer->dumpBopInputTrace &&
                activeAccessSeq != 0) {
                archDBer->bopInputTraceWrite(
                    activeAccessSeq, curTick(), "PBOP", pfi.getAddr(),
                    smallBOP->getRRInsertCount(), pfi.isCacheMiss(), bop_late,
                    static_cast<int>(pf_source), pc, pfi.hasPC(), context_id,
                    pfi.hasContextId());
            }
            smallBOP->calculatePrefetch(pfi, addresses, bop_late);
        }
    }
    if (enableDespacitoStream) {
        despacitoStream->calculatePrefetch(pfi, addresses, late && pf_source == PrefetchSourceType::DespacitoStream);
    }
}

std::pair<bool, PrefetchSourceType>
L2CompositeWithWorkerPrefetcher::probeLateInPFQ(
    const PrefetchInfo &pfi) const
{
    if (!queueSquash) {
        return {false, PrefetchSourceType::PF_NONE};
    }

    const PrefetchInfo block_pfi(pfi, blockAddress(pfi.getAddr()));
    bool late = false;
    PrefetchSourceType source = PrefetchSourceType::PF_NONE;
    for (const auto &entry : pfq) {
        if (entry.pfInfo.sameAddr(block_pfi)) {
            late = true;
            source = entry.pfInfo.getXsMetadata().prefetchSource;
        }
    }
    return {late, source};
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
L2CompositeWithWorkerPrefetcher::notify(const PacketPtr &pkt, const PrefetchInfo &pfi)
{
    const bool trace_enabled = archDBer &&
        (archDBer->dumpL2AccessTrace || archDBer->dumpBopInputTrace);
    activeAccessSeq = trace_enabled ? archDBer->nextL2AccessSeq() : 0;

    if (archDBer && archDBer->dumpL2AccessTrace) {
        const bool late_mshr = pkt->missOnLatePf;
        const auto [late_pfq, late_pfq_source] = probeLateInPFQ(pfi);
        PrefetchSourceType pf_source = PrefetchSourceType::PF_NONE;
        if (!pfi.isCacheMiss()) {
            pf_source = pfi.getXsMetadata().prefetchSource;
        } else if (late_mshr) {
            pf_source = pkt->getPFSource();
        } else if (late_pfq) {
            pf_source = late_pfq_source;
        }

        const bool has_vaddr = pkt->req->hasVaddr();
        const bool has_pc = pfi.hasPC();
        const bool has_context_id = pfi.hasContextId();
        archDBer->l2AccessTraceWrite(
            activeAccessSeq, curTick(), pfi.getPaddr(),
            has_vaddr ? pkt->req->getVaddr() : 0, has_vaddr,
            has_pc ? pfi.getPC() : 0, has_pc,
            has_context_id ? pfi.contextId() : 0, has_context_id,
            pfi.isSecure(), pfi.isCacheMiss(), late_mshr, late_pfq,
            static_cast<int>(pf_source), pfi.isEverPrefetched(),
            pfi.isPfHit(), pfi.isPfFirstHit(), enableBOP,
            enableBOP && !useCompoundBOP);
    }

    if (useCompoundBOP && !pfi.isCacheMiss() && pfi.isPfFirstHit() &&
            pfi.getXsMetadata().prefetchSource ==
                PrefetchSourceType::HWP_BOP) {
        compoundBOP->recordUseful(pfi.getAddr());
    }

    WorkerPrefetcher::notify(pkt, pfi);
    activePrefetchMerge = pkt->missOnLatePf;
    Queued::notify(pkt, pfi);
    activePrefetchMerge = false;
    activeAccessSeq = 0;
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
    compoundBOP->setParentInfo(sys, pm, _cache, blk_size);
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
    if (!L2PFsent && useCompoundBOP &&
            compoundBOP->hasPFRequestsInBuffer()) {
        const bool spare = pfq.size() + 1 < queueSize &&
            getMaxPermittedPrefetches(2) == 2;
        L2PFsent = compoundBOP->drainRequests(addresses, spare);
    }
    if (!L2PFsent && !useCompoundBOP &&
            largeBOP->hasPFRequestsInBuffer()){
        L2PFsent = largeBOP->GetPFRequestsFromBuffer(addresses);
    }
    if (!L2PFsent && !useCompoundBOP &&
            smallBOP->hasPFRequestsInBuffer()){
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
    const bool bop_pending = useCompoundBOP ?
        compoundBOP->hasPFRequestsInBuffer() :
        (largeBOP->hasPFRequestsInBuffer() ||
         smallBOP->hasPFRequestsInBuffer());
    return  bop_pending ||
            cmc->hasPFRequestsInBuffer() ||
            cdp->hasPFRequestsInBuffer() ||
            despacitoStream->hasPFRequestsInBuffer();
        }
}  // namespace prefetch
}  // namespace gem5
