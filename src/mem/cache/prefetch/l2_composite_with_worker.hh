#ifndef __MEM_CACHE_PREFETCH_COMPOITE_WITH_WORKER_L2_HH__
#define __MEM_CACHE_PREFETCH_COMPOITE_WITH_WORKER_L2_HH__

#include <vector>

#include "mem/cache/prefetch/bop.hh"
#include "mem/cache/prefetch/cdp.hh"
#include "mem/cache/prefetch/cmc.hh"
#include "mem/cache/prefetch/composite_with_worker.hh"
#include "mem/cache/prefetch/despacito_stream.hh"
#include "mem/cache/prefetch/hint_feedback.hh"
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

    using Queued::notifyPrefetchUseful;
    using Queued::prefetchUnused;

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
    void addTLB(BaseTLB *tlb, bool functional) override;
    void regProbeListeners() override;
    void setPacketReadyCallback(std::function<void(Tick)> callback) override;
    bool hasPendingPacket() override;
    PacketPtr getPacket() override;
    Tick nextPrefetchReadyTime() const override;
    lldp::Hint loadTrain(const PacketPtr &pkt, bool miss) override;
    void hintData(const lldp::Hint &hint, const PacketPtr &demand,
                  Addr addr_p, const uint8_t *data, unsigned size) override;
    void notifyPrefetchUseful(PrefetchSourceType source,
                              uint64_t candidate_id) override;
    void notifyPrefetchDemandHit(PrefetchSourceType source, uint64_t id,
        const PacketPtr &pkt, bool ready, bool miss) override;
    void notifyPrefetchDemandMerge(PrefetchSourceType source,
                                   uint64_t id,
                                   const PacketPtr &pkt) override;
    void notifyPrefetchSent(const PacketPtr &pkt) override;
    void notifyPrefetchMerged(uint64_t candidate_id) override;
    void notifyCandidateDemand(uint64_t candidate_id,
                               const PacketPtr &demand) override;
    void pfHitInCache(PrefetchSourceType source,
                      uint64_t candidate_id) override;
    void pfHitInMSHR(PrefetchSourceType source,
                     uint64_t candidate_id) override;
    void pfHitInWB(PrefetchSourceType source,
                   uint64_t candidate_id) override;
    void prefetchUnused(Addr paddr, PrefetchSourceType source,
                        uint64_t candidate_id) override;

    void prefetchDropped(const DeferredPacket &dpp) override;

    void notify(const PacketPtr &pkt, const PrefetchInfo &pfi) override;

    void recvCustomInfoFrmUpStream(CustomPfInfo& info) override;

    void notifyFill(const PacketPtr &pkt) override;
    void notifyIns(int ins_num) override { cdp->notifyIns(ins_num); }

  private:
    HintFeedbackRouteTable<> hintFeedbackRoutes;
    void registerHintFeedback(const DeferredPacket &dpp);
    void forwardHintFeedback(unsigned source, uint64_t candidate_id,
                             HintFeedbackEvent event);
    void traceHintFeedback(unsigned source, uint64_t candidate_id,
                           const char *phase, Addr addr = 0,
                           bool has_addr = false);

    statistics::Scalar lldpScanDownstream;
    statistics::Scalar lldpScanPrefetchHits;
    statistics::Scalar lldpScanDemandHits;
    statistics::Scalar lldpScanReadyHits;
    statistics::Scalar lldpScanDemandMerges;
    statistics::Formula lldpScanUsefulRate;
    statistics::Formula lldpScanReadyRate;
    statistics::Formula lldpScanHitRate;
    CDP* cdp;
    BOP* largeBOP;
    BOP* smallBOP;
    CMCPrefetcher* cmc;
    DespacitoStreamPrefetcher* despacitoStream;

    const bool enableBOP;
    const bool enableCDP;
    const bool enableCMC;
    const bool enableDespacitoStream;
    LLDPrefetcher *lldp;
    const bool enableLLDP;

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
