#ifndef __MEM_CACHE_PREFETCH_COMPOITE_WITH_WORKER_L2_HH__
#define __MEM_CACHE_PREFETCH_COMPOITE_WITH_WORKER_L2_HH__

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include "mem/cache/prefetch/bop.hh"
#include "mem/cache/prefetch/cdp.hh"
#include "mem/cache/prefetch/cmc.hh"
#include "mem/cache/prefetch/composite_with_worker.hh"
#include "mem/cache/prefetch/despacito_stream.hh"
#include "mem/cache/prefetch/hint_feedback.hh"
#include "mem/cache/prefetch/hint_policy_link.hh"
#include "mem/cache/prefetch/l2_hint_policy.hh"
#include "params/L2CompositeWithWorkerPrefetcher.hh"

namespace gem5
{

GEM5_DEPRECATED_NAMESPACE(Prefetcher, prefetch);
namespace prefetch
{

class L2CompositeWithWorkerPrefetcher : public CompositeWithWorkerPrefetcher,
                                        public HintPolicyLink
{
  public:
    L2CompositeWithWorkerPrefetcher(const L2CompositeWithWorkerPrefetcherParams &p);
    ~L2CompositeWithWorkerPrefetcher() override;

    unsigned hintMode(bool scan) const override;
    unsigned hintTier(bool scan) const override;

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
    void preDumpStats() override;
    void resetStats() override;

  private:
    struct HintLinkSlot
    {
        std::unique_ptr<DeferredPacket> dpp;
        uint64_t readyCycle{0};
    };

    mutable L2HintPolicy hintPolicy;
    std::array<L2HintPolicy::Snapshot, L2HintPolicy::SourceCount>
        hintPolicyBaselines{};
    EventFunctionWrapper hintLinkEvent;
    std::array<HintLinkSlot, L2HintPolicy::MaxLinkCycles> hintLinkSlots{};

    HintFeedbackRouteTable<> hintFeedbackRoutes;

    statistics::Vector hintPolicyMode;
    statistics::Vector hintReceived;
    statistics::Vector hintA0Bypass;
    statistics::Vector hintPolicyAdmitted;
    statistics::Vector hintPolicyRejected;
    statistics::Vector hintLinkAccepted;
    statistics::Vector hintLinkArbitrationLost;
    statistics::Vector hintLinkFull;
    statistics::Vector hintLinkReturned;
    statistics::Vector hintLinkInflight;
    statistics::Vector hintBankAccepted;
    statistics::Vector hintBankConflict;
    statistics::Vector hintBankAcceptedByBank;
    statistics::Vector hintBankConflictByBank;
    statistics::Vector hintQueued;
    statistics::Vector hintDropped;
    statistics::Vector hintWorkerQueueRejected;
    statistics::Vector hintDuplicateCache;
    statistics::Vector hintDuplicateMshr;
    statistics::Vector hintDuplicateWb;
    statistics::Vector hintSent;
    statistics::Vector hintTimely;
    statistics::Vector hintNotReady;
    statistics::Vector hintUnused;
    statistics::Vector hintLateMerged;
    statistics::Vector hintUpperPrefetch;
    statistics::Vector hintNeutral;
    statistics::Vector hintPressure;
    statistics::Scalar hintTrainingEvents;
    statistics::Scalar hintWindowTrainEvents;
    statistics::Vector hintWindowClosures;
    statistics::Vector hintCurrentTier;
    statistics::Vector hintReturnedTier;
    statistics::Vector hintTierUps;
    statistics::Vector hintTierDowns;
    statistics::Vector hintTierProbeUps;
    statistics::Vector hintInsufficientWindows;
    statistics::Vector hintWindowsAtTier0;
    statistics::Vector hintWindowsAtTier1;
    statistics::Vector hintWindowsAtTier2;
    statistics::Vector hintWindowsAtTier3;
    statistics::Vector hintCandidatesAtTier0;
    statistics::Vector hintCandidatesAtTier1;
    statistics::Vector hintCandidatesAtTier2;
    statistics::Vector hintCandidatesAtTier3;
    statistics::Vector hintReturnUpdates;
    statistics::Vector hintReturnCoalesced;
    statistics::Vector hintPendingReturns;
    statistics::Vector hintLocalBufferPending;
    statistics::Vector hintPfqPending;
    statistics::Vector hintLegacyRegistered;
    statistics::Vector hintLegacyCallbacks;

    static bool toHintSource(PrefetchSourceType source,
                             L2HintPolicy::Source &policy_source);
    bool legacyFeedbackEnabled(PrefetchSourceType source) const;
    void recordPolicyOutcome(PrefetchSourceType source,
                             L2HintPolicy::Outcome outcome);
    void hintLinkTick();
    void drainReadyHintLinks();
    void scheduleHintLinkEvent();
    void processHintArrival(std::unique_ptr<DeferredPacket> dpp);
    void rejectLinkIngress(const DeferredPacket &dpp, const char *reason);
    void prefetchQueueRejected(const DeferredPacket &dpp) override;
    unsigned hintBank(Addr addr) const;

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
