#ifndef __MEM_CACHE_PREFETCH_TEMPORAL_HH__
#define __MEM_CACHE_PREFETCH_TEMPORAL_HH__

#include <array>
#include <cstddef>
#include <deque>
#include <functional>
#include <optional>
#include <unordered_map>

#include "cpu/o3/dyn_inst_xsmeta.hh"
#include "mem/cache/prefetch/hint_feedback.hh"
#include "mem/cache/prefetch/hint_mode_control.hh"
#include "mem/cache/prefetch/probe_eligibility.hh"
#include "mem/cache/prefetch/queued.hh"
#include "mem/cache/prefetch/temporal_logic.hh"
#include "mem/cache/prefetch/temporal_observation.hh"
#include "mem/cache/prefetch/temporal_tail.hh"

namespace gem5
{
class BaseCPU;
struct TemporalPrefetcherParams;
namespace prefetch
{
class HintPolicyLink;

class TemporalPrefetcher : public Queued, public HintFeedbackSink
{
    friend class LldpTpCooperation;
    friend class XSCompositePrefetcher;
    LldpTpCooperation *cooperation = nullptr;
    temporal::Engine engine;
    temporal_tail::Controller tailController;
    const HintPolicyLink *hintPolicyLink{nullptr};
    hint_mode::ProbeSampler32 tpl2Probe;
    temporal::Counters lastDumpCounters;
    std::array<uint64_t, 5> lastPoolCounters{};
    BaseCPU *trainingCPU;
    const unsigned throttleCycles;
    const unsigned probeSlots;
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
    temporal_observation::PfqObservationTable pfqObservations;
    struct Owner
    {
        Addr pc;
        ContextID context;
        temporal::RecordRef record;
        temporal::ConfidenceRef confidence;
        uint64_t groupId{0};
        uint64_t window;
        uint8_t kindRole;
        temporal::OutcomeState outcome;
        bool dependent{false};
        bool issueProbe{false};
        uint8_t originalPosition{0};
        uint8_t admissionPosition{0};
        uint16_t ownerSlot{probe_eligibility::InvalidOwnerSlot};
    };
    std::unordered_map<uint64_t, Owner> owners;
    probe_eligibility::Table<> probeEligibility;
    uint16_t nextOwnerSlot{0};
    struct RecoveryKey
    {
        uint64_t pch;
        int context;

        bool operator==(const RecoveryKey &other) const
        {
            return pch == other.pch && context == other.context;
        }
    };
    struct RecoveryKeyHash
    {
        std::size_t operator()(const RecoveryKey &key) const
        {
            const auto pc = std::hash<uint64_t>{}(key.pch);
            return pc ^ (std::hash<int>{}(key.context) +
                         0x9e3779b97f4a7c15ULL + (pc << 6) + (pc >> 2));
        }
    };
    struct RecoveryTrace
    {
        uint64_t id{0};
        uint64_t probeGroup{0};
        uint64_t probeCid{0};
        uint64_t pch{0};
        Addr rawpc{0};
        int context{-1};
        uint64_t recoveredTick{0};
        uint64_t recoveredWindow{0};
        uint64_t firstNormalTick{0};
        uint64_t firstNormalGroup{0};
        uint64_t firstUseTick{0};
        uint64_t firstUseCid{0};
        temporal::RecordRef probeRecord;
        temporal::ConfidenceRef confidence;
        unsigned remaining{0};
        unsigned unresolved{0};
        unsigned stale{0};
        unsigned otherTimely{0};
        bool firstNormal{false};
        bool timely{false};
    };
    enum class RecoveryFailure : uint8_t
    {
        False,
        Stale,
        Unresolved,
        Superseded,
    };
    std::unordered_map<uint64_t, RecoveryTrace> recoveryTraces;
    std::unordered_map<RecoveryKey, uint64_t, RecoveryKeyHash>
        recoveryPending;
    std::unordered_map<uint64_t, uint64_t> recoveryOwners;
    uint64_t nextRecoveryTrace{0};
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
            issueProbes;
        statistics::Vector probeRecovery;
        statistics::Scalar probeFirstNormalCycles, probeL1dQueueCycles,
            probeL1dQueueSamples, probeTpl2QueueCycles,
            probeTpl2QueueSamples;
        statistics::Scalar probeTableAlloc, probeTableHit, probeTableMiss,
            probeTableFull, probeTableStale, probeTableWrapClears,
            probeTableOwnerClears, probeTableOccupancy, probeTablePeak;
        statistics::Scalar metaProbes, candidates, queued, useful, late, dropped,
            ownerExpired, l1dAccepted, l2Accepted, tailGroups, tailCuts,
            tailProbeAccepted, tailQueuePressure, routeRejected, routeUnchecked;
        statistics::Scalar monitorHits, monitorUnused, accuracyWindows,
            backoffs, pausedCycles, backoffDrops, pausedGroups,
            pausedCooperative;
        statistics::Scalar tpl2ModeA, tpl2ModeB, tpl2ModeC, tpl2ModeD;
        statistics::Vector tpl2Tier;
        statistics::Scalar tpl2ProbeGroups, tpl2ThrottleCuts,
            tpl2FeedbackIgnored;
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
    static const char *feedbackEventName(FeedbackEvent kind, bool demandRead);
    void event(FeedbackEvent kind, const Owner *owner = nullptr);
    void finish(uint64_t id, FeedbackEvent kind,
                std::optional<temporal::FeedbackKind> reward = std::nullopt,
                bool demandRead = false);
    void invalidateRecord(unsigned slot);
    std::optional<temporal::ConfidenceUpdate> outcome(
        uint64_t id, temporal::OutcomeEvent event);
    void invalidateConfidence(unsigned set, unsigned way);
    std::optional<uint64_t> beginRecoveryGroup(
        const temporal::Replay &record, Addr rawpc, uint64_t gid);
    void registerRecovery(uint64_t id, const Owner &owner,
                          const temporal::ConfidenceUpdate &update,
                          const temporal::ConfidenceRef &confidence);
    void failRecovery(uint64_t trace, const char *reason,
                      RecoveryFailure failure = RecoveryFailure::False);
    void completeRecoveryOwner(uint64_t id, FeedbackEvent kind,
                               bool recordValid,
                               const temporal::ConfidenceUpdate *update =
                                   nullptr,
                               bool demandRead = false);
    bool trainLoad(const PacketPtr &pkt, bool miss);
    unsigned tpl2HintMode() const;
    unsigned tpl2HintTier() const;
    bool legacyTpl2FeedbackEnabled() const;
    void refreshIssueSchedule();
    void processL2Issue();
    void observePfqEnqueue(const DeferredPacket &dpp);
    void forgetPfqObservation(const DeferredPacket &dpp);
    void recordPfqDequeue(uint64_t id, PrefetchSourceType source);
    void traceG0State();
    uint64_t queueCooperativeTarget(const PacketPtr &pkt, Addr pc,
                                   Addr target);
    unsigned replay(const PacketPtr &pkt, Addr pc, ContextID context,
        Addr line, uint8_t kind, const temporal::Replay &record, bool miss,
        uint64_t gid, std::optional<uint64_t> recovery = std::nullopt);

  public:
    explicit TemporalPrefetcher(const TemporalPrefetcherParams &p);
    void addHintDownStream(Base *down_stream) override;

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
