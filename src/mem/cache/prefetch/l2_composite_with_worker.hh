#ifndef __MEM_CACHE_PREFETCH_COMPOITE_WITH_WORKER_L2_HH__
#define __MEM_CACHE_PREFETCH_COMPOITE_WITH_WORKER_L2_HH__

#include <vector>

#include "mem/cache/prefetch/bop.hh"
#include "mem/cache/prefetch/cdp.hh"
#include "mem/cache/prefetch/cmc.hh"
#include "mem/cache/prefetch/composite_with_worker.hh"
#include "mem/cache/prefetch/despacito_stream.hh"
#include "mem/cache/prefetch/prism_logic.hh"
#include "params/L2CompositeWithWorkerPrefetcher.hh"

namespace gem5
{

GEM5_DEPRECATED_NAMESPACE(Prefetcher, prefetch);
namespace prefetch
{

class L2CompositeWithWorkerPrefetcher : public CompositeWithWorkerPrefetcher
{
  public:
    L2CompositeWithWorkerPrefetcher(const L2CompositeWithWorkerPrefetcherParams &p);

    using CompositeWithWorkerPrefetcher::prefetchUnused;

    void calculatePrefetch(const PrefetchInfo &pfi, std::vector<AddrPriority> &addresses) override {}

    void calculatePrefetch(const PrefetchInfo &pfi, std::vector<AddrPriority> &addresses, bool late,
                           PrefetchSourceType source, bool miss_repeat) override;

    void prefetchUnused(Addr paddr, PrefetchSourceType pfSource) override;

    void addToQueue(std::list<DeferredPacket> &queue, DeferredPacket &dpp) override;

    void addHintDownStream(Base *down_stream) override
    {
        hintDownStream = down_stream;
        cdp->addHintDownStream(down_stream);
    }
    void rxHint(BaseMMU::Translation *dpp) override;
    void pfHitNotify(float accuracy, PrefetchSourceType pf_source, const PacketPtr &pkt) override;

    void setParentInfo(System *sys, ProbeManager *pm, CacheAccessor* _cache, unsigned blk_size) override;

    void notify(const PacketPtr &pkt, const PrefetchInfo &pfi) override;

    void recvCustomInfoFrmUpStream(CustomPfInfo& info) override;

    void notifyFill(const PacketPtr &pkt) override;
    void notifyBlockInvalidated(Addr addr, bool secure) override;
    void startup() override;
    void regProbeListeners() override;
    void resetStats() override;
    void preDumpStats() override;
    void notifyIns(int ins_num) override { cdp->notifyIns(ins_num); }

  private:
    using LlcListener = ProbeListenerArg<L2CompositeWithWorkerPrefetcher,
                                         PacketPtr>;
    void prismLlcHit(const PacketPtr &pkt);
    void prismLlcMiss(const PacketPtr &pkt);
    void notifyUnfilteredDemand(const PacketPtr &pkt, bool miss) override;
    bool submitPrism(const PrefetchInfo &pfi, Addr target,
                     PrismLogic::Source source);
    void accountPrismPartition();

    BaseCache *const prismLlc;
    const unsigned prismInterval;
    const unsigned prismWindow;
    bool prismAwaitWarmup;
    std::unique_ptr<PrismLogic> prism;
    std::vector<ProbeListenerPtr<LlcListener>> prismListeners;
    statistics::Vector prismEvents;
    statistics::Vector prismLoadTypes;
    statistics::Vector prismFeedback;
    statistics::Vector prismPartitionTicks;
    Tick prismPartitionSince = 0;
    unsigned prismMarkovWays = 0;
    unsigned prismPatWays = 0;

    CDP* cdp;
    BOP* largeBOP;
    BOP* smallBOP;
    CMCPrefetcher* cmc;
    DespacitoStreamPrefetcher* despacitoStream;

    const bool enableBOP;
    const bool enableCDP;
    const bool enableCMC;
    const bool enableDespacitoStream;

    bool offloadLowAccuracy = true;
    protected:
    void InsertPFRequestToBuffer(const AddrPriority &addr_prio) override{
      panic("SMS:InsertPFRequestToBuffer not implemented");
    };
  public:
    bool GetPFRequestsFromBuffer(std::vector<AddrPriority> &addresses) override;
    bool hasPFRequestsInBuffer() override;
};

}  // namespace prefetch
}  // namespace gem5


#endif  // __MEM_CACHE_PREFETCH_COMPOITE_WITH_WORKER_L2_HH__
