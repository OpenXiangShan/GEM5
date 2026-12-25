#ifndef __MEM_CACHE_PREFETCH_COMPOITE_WITH_WORKER_L2_HH__
#define __MEM_CACHE_PREFETCH_COMPOITE_WITH_WORKER_L2_HH__

#include <functional>
#include <memory>
#include <vector>

#include "mem/cache/prefetch/bop.hh"
#include "mem/cache/prefetch/bop_rtl.hh"
#include "mem/cache/prefetch/cdp.hh"
#include "mem/cache/prefetch/cdp_tables.hh"
#include "mem/cache/prefetch/cmc.hh"
#include "mem/cache/prefetch/composite_with_worker.hh"
#include "mem/cache/prefetch/despacito_stream.hh"
#include "mem/cache/prefetch/lldp.hh"
#include "params/L2CompositeWithWorkerPrefetcher.hh"

namespace gem5
{

GEM5_DEPRECATED_NAMESPACE(Prefetcher, prefetch);
namespace prefetch
{

class L2CompositeWithWorkerPrefetcher : public CompositeWithWorkerPrefetcher
{
    friend class BOPRtl;

  public:
    L2CompositeWithWorkerPrefetcher(const L2CompositeWithWorkerPrefetcherParams &p);

    using CompositeWithWorkerPrefetcher::prefetchUnused;

    void calculatePrefetch(const PrefetchInfo &pfi, std::vector<AddrPriority> &addresses) override {}

    void calculatePrefetch(const PrefetchInfo &pfi, std::vector<AddrPriority> &addresses, bool late,
                           PrefetchSourceType source, bool miss_repeat) override;

    void prefetchUnused(Addr paddr, PrefetchSourceType pfSource) override;

    void addToQueue(std::list<DeferredPacket> &queue, DeferredPacket &dpp) override;
    void insert(const PacketPtr &pkt, PrefetchInfo &new_pfi,
                const AddrPriority &addr_prio) override;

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
    void setPacketAdmissionCallback(
        std::function<bool(Addr)> callback) override;
    bool hasPendingPacket() override;
    PacketPtr getPacket() override;
    Tick nextPrefetchReadyTime() const override;
    Tick nextPrefetchDeadline() const override;
    lldp::Hint loadTrain(const PacketPtr &pkt, bool miss) override;
    void hintData(const lldp::Hint &hint, const PacketPtr &demand,
                  const uint8_t *data, unsigned size) override;

    void notify(const PacketPtr &pkt, const PrefetchInfo &pfi) override;
    void probeNotify(const PacketPtr &pkt, bool miss) override;

    void recvCustomInfoFrmUpStream(CustomPfInfo& info) override;

    void notifyFill(const PacketPtr &pkt) override;
    void notifyIns(int ins_num) override { cdp->notifyIns(ins_num); }

  protected:
    bool grantQueuedTranslation() override;
    bool grantCdpTranslation();
    bool usePrefetchTlb(PrefetchSourceType source) const override
    {
        return source == HWP_BOP || source == CMC ||
               Queued::usePrefetchTlb(source);
    }

  private:
    std::unique_ptr<BOPRtl> bopRtl;
    std::function<bool(Addr)> bankAdmission;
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
    bool preferLLDP{false};

    const bool offloadLowAccuracy;
    const bool rtlTlbPort;
    cdp_rtl::TranslationPort translationPort;
    struct TlbPortStats : public statistics::Group
    {
        explicit TlbPortStats(statistics::Group *parent);
        statistics::Scalar queuedGrants;
        statistics::Scalar cdpGrants;
        statistics::Scalar queuedStalls;
        statistics::Scalar cdpStalls;
    } tlbPortStats;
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
