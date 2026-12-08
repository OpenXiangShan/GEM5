#include "mem/cache/prefetch/l2_composite_with_worker.hh"

#include "debug/CDPFilter.hh"
#include "mem/cache/base.hh"
#include "debug/HWPrefetch.hh"
#include "mem/cache/prefetch/composite_with_worker.hh"

namespace gem5
{
GEM5_DEPRECATED_NAMESPACE(Prefetcher, prefetch);
namespace prefetch
{

namespace
{

// The author's unified L2 activates on LOAD (including I-fetch). Store
// ownership requests and page walks carry RFO and TRANSLATION respectively.
bool
isPrismLoad(const PacketPtr &pkt)
{
    return pkt->isDemand() && pkt->isRead() && !pkt->needsWritable() &&
           !pkt->isWrite() && !pkt->req->isPrefetch() && !pkt->req->isPTWalk() &&
           !pkt->req->isUncacheable() && !pkt->isSecure();
}

} // anonymous namespace

L2CompositeWithWorkerPrefetcher::L2CompositeWithWorkerPrefetcher(const L2CompositeWithWorkerPrefetcherParams &p)
    : CompositeWithWorkerPrefetcher(p),
      prismLlc(p.prism_llc), prismInterval(p.prism_sample_interval),
      prismWindow(p.prism_sample_window),
      prismAwaitWarmup(p.prism_sample_after_warmup),
      ADD_STAT(prismEvents, statistics::units::Count::get(),
               "PRISM demand, metadata and partition events"),
      ADD_STAT(prismLoadTypes, statistics::units::Count::get(),
               "PRISM eligible L2 references and LLC instruction reads"),
      ADD_STAT(prismFeedback, statistics::units::Count::get(),
               "PRISM L2 fills and late demand requests by source"),
      ADD_STAT(prismPartitionTicks, statistics::units::Tick::get(),
               "Time in each PRISM Markov and PAT allocation"),
      cdp(p.cdp),
      largeBOP(p.bop_large),
      smallBOP(p.bop_small),
      cmc(p.cmc),
      despacitoStream(p.despacito_stream),
      enableBOP(p.enable_bop),
      enableCDP(p.enable_cdp),
      enableCMC(p.enable_cmc),
      enableDespacitoStream(p.enable_despacito_stream)
{
    const char *names[] = {
        "demands", "failedTraining", "markovReads", "markovHits",
        "markovWrites", "recurrent", "filteredWrites", "patReads",
        "patHits", "patWrites", "frontierSteps", "markovAccepted",
        "patAccepted", "rejected", "usefulHits", "windows", "grows",
        "shrinks", "markovWays", "patWays", "dataWays", "llcSets",
        "sampledLlcHits", "sampledLlcLoads", "sampledUseful",
        "sampledAccepted", "sampledFailedTraining", "trainingReads"
    };
    prismEvents.init(std::size(names));
    for (unsigned index = 0; index < std::size(names); ++index)
        prismEvents.subname(index, names[index]);
    prismLoadTypes.init(4);
    prismLoadTypes.subname(0, "l2Data");
    prismLoadTypes.subname(1, "l2Instruction");
    prismLoadTypes.subname(2, "llcInstructionHit");
    prismLoadTypes.subname(3, "llcInstructionMiss");
    prismFeedback.init(4);
    prismFeedback.subname(0, "markovFills");
    prismFeedback.subname(1, "patFills");
    prismFeedback.subname(2, "markovLate");
    prismFeedback.subname(3, "patLate");
    const char *partitions[] = {"markov1", "markov8", "pat0", "pat1", "pat2"};
    prismPartitionTicks.init(std::size(partitions));
    for (unsigned index = 0; index < std::size(partitions); ++index)
        prismPartitionTicks.subname(index, partitions[index]);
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
    WorkerPrefetcher::notify(pkt, pfi);
    Queued::notify(pkt, pfi);
}

void
L2CompositeWithWorkerPrefetcher::startup()
{
    CompositeWithWorkerPrefetcher::startup();
    if (!prismLlc)
        return;
    fatal_if(prismLlc->prismWayCount() <=
                 PrismLogic::MaxMarkovWays + PrismLogic::MaxPatWays ||
             !prismWindow || prismInterval <= prismWindow,
             "%s: invalid PRISM LLC geometry or sample interval", name());
    prism = std::make_unique<PrismLogic>(prismLlc->prismSetCount(),
                                         prismInterval, prismWindow);
    prismMarkovWays = prism->markovWays();
    prismPatWays = prism->patWays();
    prismPartitionSince = curTick();
    prismLlc->reservePrismWays(prismMarkovWays + prismPatWays);
    if (!prismAwaitWarmup)
        prism->beginSampling();
}

void
L2CompositeWithWorkerPrefetcher::regProbeListeners()
{
    CompositeWithWorkerPrefetcher::regProbeListeners();
    if (!prismLlc)
        return;
    auto *manager = prismLlc->getProbeManager();
    prismListeners.push_back(manager->connect<LlcListener>(
        this, "Hit", &L2CompositeWithWorkerPrefetcher::prismLlcHit));
    prismListeners.push_back(manager->connect<LlcListener>(
        this, "Miss", &L2CompositeWithWorkerPrefetcher::prismLlcMiss));
}

void
L2CompositeWithWorkerPrefetcher::prismLlcHit(const PacketPtr &pkt)
{
    if (prism && isPrismLoad(pkt)) {
        if (pkt->req->isInstFetch())
            ++prismLoadTypes[2];
        prism->recordLlcLoad(true);
    }
}

void
L2CompositeWithWorkerPrefetcher::prismLlcMiss(const PacketPtr &pkt)
{
    if (prism && isPrismLoad(pkt)) {
        if (pkt->req->isInstFetch())
            ++prismLoadTypes[3];
        prism->recordLlcLoad(false);
    }
}

void
L2CompositeWithWorkerPrefetcher::resetStats()
{
    CompositeWithWorkerPrefetcher::resetStats();
    if (!prism)
        return;
    prism->resetCounts();
    prismPartitionSince = curTick();
    if (prismAwaitWarmup && curTick() > 0) {
        prismAwaitWarmup = false;
        prism->beginSampling();
    }
}

void
L2CompositeWithWorkerPrefetcher::preDumpStats()
{
    CompositeWithWorkerPrefetcher::preDumpStats();
    if (!prism)
        return;
    accountPrismPartition();
    const auto &c = prism->counts();
    const uint64_t values[] = {
        c.demands, c.failedTraining, c.markovReads, c.markovHits,
        c.markovWrites, c.recurrent, c.filteredWrites, c.patReads,
        c.patHits, c.patWrites, c.frontierSteps, c.markovAccepted,
        c.patAccepted, c.rejected, c.usefulHits, c.windows, c.grows,
        c.shrinks, prism->markovWays(), prism->patWays(),
        prismLlc->prismWayCount() - prism->markovWays() - prism->patWays(),
        prismLlc->prismSetCount(), c.sampledLlcHits, c.sampledLlcLoads,
        c.sampledUseful, c.sampledAccepted, c.sampledFailedTraining,
        c.trainingReads
    };
    for (unsigned index = 0; index < std::size(values); ++index)
        prismEvents[index] = values[index];
}

void
L2CompositeWithWorkerPrefetcher::notifyBlockInvalidated(Addr addr, bool secure)
{
    if (prism && !secure)
        prism->evictL2(addr / blkSize);
}

void
L2CompositeWithWorkerPrefetcher::accountPrismPartition()
{
    const Tick elapsed = curTick() - prismPartitionSince;
    prismPartitionTicks[prismMarkovWays == 1 ? 0 : 1] += elapsed;
    prismPartitionTicks[2 + prismPatWays] += elapsed;
    prismPartitionSince = curTick();
}

void
L2CompositeWithWorkerPrefetcher::notifyUnfilteredDemand(
    const PacketPtr &pkt, bool miss)
{
    if (!prism || !isPrismLoad(pkt) || !pkt->req->hasPC() ||
        !pkt->req->getPC() || pkt->getAddr() / blkSize == 0)
        return;

    ++prismLoadTypes[pkt->req->isInstFetch() ? 1 : 0];

    const auto paddr = pkt->getAddr();
    const bool useful = !miss && hasBeenPrefetched(paddr, false);
    const PrefetchInfo pfi(pkt, paddr, miss);

    if (pkt->missOnLatePf) {
        if (pkt->getPFSource() == PrefetchSourceType::PrismMarkov)
            ++prismFeedback[2];
        else if (pkt->getPFSource() == PrefetchSourceType::PrismPat)
            ++prismFeedback[3];
    }
    prism->access(pfi.getPC(), paddr / blkSize, !miss, useful,
        [this, &pfi](Addr block, PrismLogic::Source source) {
            return submitPrism(pfi, block * blkSize, source);
        },
        [this](unsigned markov, unsigned pat) {
            accountPrismPartition();
            prismMarkovWays = markov;
            prismPatWays = pat;
            prismLlc->reservePrismWays(markov + pat);
        });
}

bool
L2CompositeWithWorkerPrefetcher::submitPrism(
    const PrefetchInfo &pfi, Addr target, PrismLogic::Source source)
{
    if (pfq.size() >= queueSize || !system->isMemAddr(target))
        return false;
    for (const auto &queued : pfq) {
        if (queued.pkt->getAddr() == target &&
            queued.pkt->isSecure() == pfi.isSecure())
            return false;
    }

    const auto pf_source = source == PrismLogic::Source::Markov ?
        PrefetchSourceType::PrismMarkov : PrefetchSourceType::PrismPat;
    PrefetchInfo target_info(pfi, target);
    target_info.setXsMetadata(Request::XsMetadata(pf_source, 0));
    DeferredPacket candidate(this, target_info, 0, 0);
    candidate.pfahead = false;
    candidate.pfahead_host = 0;
    candidate.createPkt(target, blkSize, requestorId, tagPrefetch,
                        clockEdge(latency), pf_source, 0, true);
    ++statsQueued.pfIdentified;
    addToQueue(pfq, candidate);
    return true;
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
    CompositeWithWorkerPrefetcher::setParentInfo(sys, pm, _cache, blk_size);
}

void
L2CompositeWithWorkerPrefetcher::notifyFill(const PacketPtr &pkt)
{
    if (prism && inCache(pkt->getAddr(), pkt->isSecure())) {
        const auto source = pkt->req->getPFSource();
        if (source == PrefetchSourceType::PrismMarkov)
            ++prismFeedback[0];
        else if (source == PrefetchSourceType::PrismPat)
            ++prismFeedback[1];
    }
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
