#ifndef __MEM_CACHE_PREFETCH_TEMPORAL_HH__
#define __MEM_CACHE_PREFETCH_TEMPORAL_HH__

#include <deque>
#include <unordered_map>

#include "cpu/o3/dyn_inst_xsmeta.hh"
#include "mem/cache/prefetch/hint_feedback.hh"
#include "mem/cache/prefetch/queued.hh"
#include "mem/cache/prefetch/temporal_logic.hh"
#include "mem/cache/prefetch/temporal_tail.hh"

namespace gem5
{
class BaseCPU;
struct TemporalPrefetcherParams;
namespace prefetch
{
class TemporalPrefetcher : public Queued, public HintFeedbackSink
{
    friend class LldpTpCooperation;
    friend class XSCompositePrefetcher;
    LldpTpCooperation *cooperation = nullptr;
    temporal::Engine engine;
    temporal_tail::Controller tailController;
    temporal::Counters lastDumpCounters;
    std::array<uint64_t, 5> lastPoolCounters{};
    BaseCPU *trainingCPU;
    const unsigned throttleCycles;
    const uint64_t accuracyBackoffCycles;
    temporal::AccuracyMonitor monitor;
    uint64_t pausedBaseline{0};
    enum class DropReason : uint8_t { Other, Demand, Full, Pause };
    DropReason dropReason{DropReason::Other};
    uint64_t traceGroupId{0};
    uint64_t g0StartCycle{0};
    uint64_t g0StartWindow{0};
    uint64_t g0PauseUntil{0};
    unsigned g0Hits{0};
    unsigned g0Unused{0};
    unsigned g0Blocked{0};
    bool g0WindowOpen{false};
    bool g0Paused{false};
    bool g0RecoveryPending{false};
    void resolveLine(bool useful, uint64_t id);
    Tick nextSend{0};
    Tick nextIssue{0};
    uint64_t candidateId{0};
    struct Owner
    {
        Addr pc;
        ContextID context;
        temporal::RecordRef record;
        uint64_t window;
        uint8_t kindRole;
        temporal::OutcomeState outcome;
        bool dependent{false};
        uint8_t originalPosition{0};
        uint8_t admissionPosition{0};
    };
    std::unordered_map<uint64_t, Owner> owners;
    std::deque<std::pair<ContextID, InstSeqNum>> observedLoads;
    std::deque<uint64_t> ownerOrder;
    uint64_t feedbackWindow{0};
    enum class FeedbackEvent
    {
        Queued, Sent, Timely, NotReady, PermissionMiss, LateDemand, Unused,
        CacheDuplicate, MshrDuplicate, WbDuplicate, Dropped, Expired,
        StaleRecord, DuplicateTerminal, Unknown, GenerationExpired,
        UnownedSent, ReadTimely, OtherTimely, Count
    };
    class DependenceListener : public ProbeListenerArgBase<o3::XsDynInstMetaPtr>
    {
        TemporalPrefetcher &parent;
      public:
        DependenceListener(TemporalPrefetcher &p)
            : ProbeListenerArgBase("dependenceTrain"), parent(p) {}
        void notify(const o3::XsDynInstMetaPtr &meta) override;
    };
    ProbeListenerPtr<DependenceListener> dependenceListener;
    struct TPStats : public statistics::Group
    {
        TPStats(statistics::Group *parent, unsigned metaSets, unsigned samplerSets);
        statistics::Scalar trains, filterHits, samplerHits, pairs, records,
            recorderReplacements, metaHits, metaBlocked, issueBlocked,
            issueProbes, metaProbes, candidates, queued, useful, late, dropped,
            ownerExpired, l1dAccepted, l2Accepted, tailGroups, tailCuts,
            tailProbeAccepted, tailQueuePressure, routeRejected, routeUnchecked;
        statistics::Scalar monitorHits, monitorUnused, accuracyWindows,
            backoffs, pausedCycles, backoffDrops, pausedGroups,
            pausedCooperative;
        statistics::Vector trainRoles, recordRoles;
        statistics::Vector degreeDistribution;
        statistics::Vector roleSets, filterSets, samplerSets, recorderSets,
            metaSets, confidenceSets;
        statistics::Vector feedbackEvents, previousWindowFeedback,
            recordControl;
        statistics::Vector trainingActivity;
        statistics::Vector compressionPotential;
        statistics::Vector compressionStorage;
        statistics::Vector onlineRoleKinds, replacementControl;
        statistics::Vector policyControl, effectFeedback, tailControl;
        statistics::Vector trainingKinds, lifecycleKinds, storageKinds;
        statistics::Vector rolelessTraining;
    } stats;
    std::array<uint64_t, 32> lastTailControl{};
    bool owns(uint64_t id) const;
    void event(FeedbackEvent kind, const Owner *owner = nullptr);
    void finish(uint64_t id, FeedbackEvent kind,
                std::optional<temporal::FeedbackKind> reward = std::nullopt);
    void invalidateRecord(unsigned slot);
    void outcome(uint64_t id, temporal::OutcomeEvent event);
    bool trainLoad(const PacketPtr &pkt, bool miss);
    void refreshIssueSchedule();
    void processL2Issue();
    void traceG0State();
    uint64_t queueCooperativeTarget(const PacketPtr &pkt, Addr pc,
                                   Addr target);
    unsigned replay(const PacketPtr &pkt, Addr pc, ContextID context,
        Addr line, uint8_t kind, const temporal::Replay &record, bool miss,
        uint64_t gid);

  public:
    explicit TemporalPrefetcher(const TemporalPrefetcherParams &p);

    using Queued::notifyPrefetchUseful;
    using Queued::prefetchUnused;

    void startup() override;
    void regProbeListeners() override;
    void resetStats() override;
    void preDumpStats() override;
    lldp::Hint loadTrain(const PacketPtr &pkt, bool miss) override;
    void calculatePrefetch(const PrefetchInfo &,
                          std::vector<AddrPriority> &) override {}
    void addToQueue(std::list<DeferredPacket> &queue,
                    DeferredPacket &dpp) override;
    void notify(const PacketPtr &pkt, const PrefetchInfo &pfi) override;
    PacketPtr getPacket() override;
    Tick nextPrefetchReadyTime() const override;
    bool hasPendingPacket() override;
    void prefetchDropped(const DeferredPacket &dpp) override;
    void notifyPrefetchUseful(PrefetchSourceType source, uint64_t id) override;
    void pfHitInCache(PrefetchSourceType source, uint64_t id) override;
    void pfHitInWB(PrefetchSourceType source, uint64_t id) override;
    void pfHitInMSHR(PrefetchSourceType source, uint64_t id) override;
    void prefetchUnused(PrefetchSourceType source, uint64_t id) override;
    void prefetchUnused(Addr paddr, PrefetchSourceType source,
                        uint64_t id) override;
    void notifyPrefetchMerged(uint64_t id) override;
    void notifyPrefetchSent(const PacketPtr &pkt) override;
    void notifyPrefetchRead(uint64_t id, bool hit, bool ready) override;
    void notifyPrefetchResidencyEnd(uint64_t id) override;
    void notifyPrefetchDemandHit(PrefetchSourceType source, uint64_t id,
        const PacketPtr &demand, bool ready, bool miss) override;
    void onHintFeedback(unsigned source, uint64_t candidate_id,
                        HintFeedbackEvent event) override;
    void rxHint(BaseMMU::Translation *) override {}

  private:
    EventFunctionWrapper l2IssueEvent;
};
} // namespace prefetch
} // namespace gem5
#endif
