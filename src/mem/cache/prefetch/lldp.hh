// Load-load dependency learning and miss-data driven prefetch generation.
#ifndef __MEM_CACHE_PREFETCH_LLDP_HH__
#define __MEM_CACHE_PREFETCH_LLDP_HH__

#include <array>
#include <deque>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "cpu/o3/dyn_inst_xsmeta.hh"
#include "mem/cache/prefetch/hint_feedback.hh"
#include "mem/cache/prefetch/hint_mode_control.hh"
#include "mem/cache/prefetch/queued.hh"

namespace gem5
{
class BaseCPU;
struct LLDPrefetcherParams;
namespace prefetch
{
class HintPolicyLink;

class LLDPrefetcher : public Queued, public HintFeedbackSink
{
    friend class LldpTpCooperation;
    LldpTpCooperation *cooperation = nullptr;
  private:
    static constexpr unsigned TableEntries = 64;
    static constexpr unsigned SubEntries = 1;
    struct LoadObserver
    {
        uint8_t lineConf{0};
        uint8_t offsetConf{0};
    };
    struct SubEntry
    {
        bool valid{false};
        Addr consumerPC{0};
        lldp::ReplayDescriptor chain;
        lldp::ScaledBase base;
        int16_t loadImm{0}; // Signed 12-bit direct-load displacement.
        uint8_t loadSizeLog2{0}; // 2 functional bits.
        bool loadSigned{false};
        bool loadReplayable{true};
        uint64_t aliasGeneration{0};
        LoadObserver observer;
        uint8_t immConf{0};
        uint8_t cConf{0};
        uint64_t updateCount{0};
        uint64_t replacementCount{0};
        uint64_t exactImmStableCount{0};
        uint64_t lineImmStableCount{0};
        uint64_t candidateCount{0};
        uint64_t usefulCount{0};
        uint64_t lateCount{0};
        uint64_t demandHitCount{0};
    };
    struct Entry
    {
        bool valid{false};
        Addr producerPC{0};
        ContextID context{InvalidContextID};
        uint64_t generation{0};
        uint8_t pConf{0};
        uint64_t updateCount{0};
        uint64_t replacementCount{0};
        uint64_t candidateCount{0};
        uint64_t usefulCount{0};
        uint64_t lateCount{0};
        uint64_t activePeak{0};
        uint64_t consumerReplacement{0};
        uint64_t consumerOverflow{0};
        Addr lastDemandPC{0};
        uint64_t lastDemandChainId{0};
        PrefetchSourceType lastDemandSource{PrefetchSourceType::PF_NONE};
        uint64_t demandHitCount{0};
        std::array<SubEntry, SubEntries> consumers{};
        lldp::PLRU<SubEntries> replacement;
    };
    struct Training
    {
        o3::XsDynInstMetaPtr owner;
        lldp::ReplayDescriptor chain;
        Addr producerPC;
        Addr consumerPC;
        ContextID context;
        int16_t loadImm; // Signed 12-bit direct-load displacement.
        uint8_t loadSize{0};
        bool loadSigned{false};
        bool loadReplayable{true};
    };
    struct LookupTraining : Training
    {
        int producer{-1};
        int consumer{-1};
        uint64_t version{0};
    };
    struct Update
    {
        LookupTraining training;
        unsigned row;
        Entry entry;
    };
    std::array<Entry, TableEntries> table{};
    lldp::PLRU<TableEntries> replacement;

    uint64_t generation{0};
    uint64_t candidateId{0};
    uint64_t version{0};
    std::deque<Training> input;
    static constexpr unsigned TlbFilterEntries = 64;
    std::deque<Addr> tlbFilter;
    std::unordered_set<Addr> tlbFilterSet;
    std::deque<std::pair<ContextID, InstSeqNum>> observedLoads;
    struct CandidateOwner
    {
        unsigned row;
        unsigned col;
        uint64_t generation;
        Addr consumerPC;
        PrefetchSourceType source;
        uint64_t consumerGeneration{0}; // Observation identity only.
    };
    Entry *feedbackProducer(const CandidateOwner &owner);
    SubEntry *feedbackConsumer(const CandidateOwner &owner, Entry &entry);
    std::unordered_map<uint64_t, CandidateOwner> candidateOwners;
    std::optional<LookupTraining> s0;
    std::optional<Update> s1;
    EventFunctionWrapper learningEvent;
    // Refill data and the trigger packet are borrowed for hintData() only.
    struct ScanBatch
    {
        RequestPtr request;
        lldp::Hint hint;
        unsigned row;
        Addr consumerPC;
        uint64_t aliasGeneration;
        lldp::ReplayDescriptor chain;
        lldp::ScaledBase base;
        int16_t loadImm;
        uint8_t consumerLoadSizeLog2;
        bool consumerLoadSigned;
        bool consumerLoadReplayable;
        std::vector<uint8_t> bytes;
        std::vector<Addr> seen;
        unsigned cursor{0};
        unsigned fieldLimit{0};
        unsigned probeField{0};
        bool probe{false};
    };
    static constexpr unsigned ScanFeedbackSlots = 256;
    BoundedHintFeedback<ScanFeedbackSlots> scanFeedback;
    HintFieldGateTable scanGates;
    const char *scanCancelReason = nullptr;
    std::deque<ScanBatch> scans;
    EventFunctionWrapper scanEvent;
    const unsigned scanDegree;
    const unsigned scanQueueSize;
    const HintPolicyLink *hintPolicyLink{nullptr};
    hint_mode::ScanProbeSampler scanProbe;
    Tick lastReplay = MaxTick;
    void startScan(const PacketPtr &pkt, const lldp::Hint &hint,
                   const uint8_t *data, unsigned row, Addr primary);
    bool scanRuleCurrent(const ScanBatch &batch) const;
    void scanTick();
    void queueScan(const ScanBatch &batch, Addr address, unsigned field);
    bool legacyScanFeedbackEnabled() const;
    unsigned scanHintMode() const;
    unsigned scanHintTier() const;
    uint64_t allocateCandidateId();
    HintFieldGateTable::Key scanGateKey(const ScanBatch &batch,
                                        unsigned field) const;
    const unsigned dependenceQueueSize;
    const uint8_t maxConf;
    const uint8_t initialConf;
    const uint8_t producerInitialConf;
    const uint8_t producerThreshold;
    const uint8_t consumerThreshold;
    const uint8_t immediateThreshold;
    const uint8_t baseThreshold;
    const unsigned maxChainDepth;
    const bool enableFpDirect;
    BaseCPU *trainingCPU;

    class DependenceListener : public ProbeListenerArgBase<o3::XsDynInstMetaPtr>
    {
        LLDPrefetcher &parent;
      public:
        DependenceListener(LLDPrefetcher &p, std::string name)
            : ProbeListenerArgBase(std::move(name)), parent(p) {}
        void notify(const o3::XsDynInstMetaPtr &meta) override
        { parent.dependenceTrain(meta); }
    };
    ProbeListenerPtr<DependenceListener> dependenceListener;
    class FlushListener : public ProbeListenerArgBase<ContextID>
    {
        LLDPrefetcher &parent;
      public:
        FlushListener(LLDPrefetcher &p, std::string name)
            : ProbeListenerArgBase(std::move(name)), parent(p) {}
        void notify(const ContextID &context) override
        { parent.translationFlush(context); }
    };
    ProbeListenerPtr<FlushListener> flushListener;
    void translationFlush(ContextID context);
    void cancelScaled(uint64_t oldGeneration);
    struct LLDPStats : public statistics::Group
    {
        LLDPStats(statistics::Group *parent);
        statistics::Scalar trainAccepted, trainDropped, trainSquashed;
        statistics::Scalar dualSourceReplayExcluded;
        statistics::Scalar shAddSamples, shAddUnpaired, shAddChanged,
            shAddBlocked, shAddStale, shAddIssued;
        statistics::Vector candidatesByType;
        statistics::Scalar producerWrites, producerReplacements;
        statistics::Scalar producerMatches, pipelineBypasses;
        statistics::Scalar spatialLoadTrain, spatialHints;
        statistics::Scalar lengthChanges, opChanges, immChanges;
        statistics::Scalar exactImmStable, lineImmStable, offsetImmStable;
        statistics::Scalar sameLineImmUpdates, nextLineImmUpdates,
            otherLineImmUpdates;
        statistics::Vector immValueHist, lineDeltaHist, offsetDeltaHist,
            byteOffsetHist;
        statistics::Scalar hints, hitHintsDiscarded, hitHintsRetained,
            returnedHints, staleHints;
        statistics::Scalar candidates, filtered, duplicates, unsupported;
        statistics::Scalar scanBatches, scanFull, scanStale, scanBusy,
            scanFields, scanDuplicates, scanFiltered, scanQueued,
            scanDropped, scanToL2;
        statistics::Scalar scanGateOutcomes, scanGateUseful, scanGateSkipped,
            scanGateProbes, scanGateDisabled, scanGateRecovered;
        statistics::Scalar scanModeA, scanModeB, scanModeC, scanModeD;
        statistics::Vector scanTier;
        statistics::Scalar scanFieldCapped, scanProbeBatches,
            scanThrottleSkipped, scanFeedbackIgnored;
        statistics::Vector scanProbeFields;
        statistics::Scalar scanFeedbackFull, scanFeedbackStale;
        statistics::Scalar scanFeedbackReceived, scanFeedbackQueued,
            scanFeedbackSent, scanFeedbackDemand, scanFeedbackTimely,
            scanFeedbackNotReady, scanFeedbackLate, scanFeedbackUpper,
            scanFeedbackUnused, scanFeedbackDropped, scanFeedbackDuplicate,
            scanFeedbackCancelled;
        statistics::Scalar candidateGenerated, candidateQueued, candidateIssued,
            candidateDropped, candidateMerged, candidateUseful, candidateUnused,
            candidateLate;
        statistics::Scalar staleConsumerFeedback;
        statistics::Scalar dependenceQueueCapacity;
        statistics::Scalar candidateCacheHit, candidateMshrHit, candidateWbHit;
        statistics::Vector childrenAtReplacement, childrenAtDump;
        statistics::Vector pcpActiveHistogram;
        statistics::Vector pcpActivePeak, pcpConsumerReplacement,
            pcpConsumerOverflow, pcpCandidate, pcpUseful, pcpLate;
        statistics::Vector pcpProducerPC, pcpContext, pcpValid, pcpConf;
        statistics::Vector pcpDemandPC, pcpDemandChainId, pcpDemandSource,
            pcpDemandHits;
        statistics::Vector consumerValid, consumerPC, consumerLength,
            consumerOp1, consumerOp2, consumerImmLoad, consumerImmConf,
            consumerLineConf, consumerOffsetConf, consumerConf,
            consumerUpdates, consumerReplacements, consumerExactImmStable,
            consumerLineImmStable,
            consumerCandidates, consumerUseful, consumerLate,
            consumerDemandHits;
        statistics::Scalar validProducers;
        statistics::Scalar fpDirectEligible, fpTrainAccepted, fpTrainDropped,
            fpReplayRejected, fpProducerEntries, fpConsumerEntries;
        statistics::Vector trainLoadKinds, producerEvictions,
            consumerEvictions;
    } stats;

    int findProducer(Addr pc, ContextID context) const;
    int findConsumer(const Entry &entry, Addr pc) const;
    static bool hasFpDependency(const Entry &entry);
    bool qualified(const SubEntry &sub) const;
    void learningTick();
    Update makeUpdate(LookupTraining training);
    void commitUpdate(const Update &update);
    unsigned validChildren(const Entry &entry) const;
    lldp::Hint pfHint(const PacketPtr &pkt);
    bool isSpatialPrefetch(const PacketPtr &pkt) const;
    void queueCandidate(const PacketPtr &demand, const lldp::Hint &hint,
                        Addr addr_c, PrefetchSourceType source,
                        unsigned row, unsigned consumer);
    bool filterCandidate(Addr line);
    bool rejectTranslatedPrefetch(const DeferredPacket &dpp,
                                  Addr paddr) override;
    bool rejectPrefetchCandidate(const PrefetchInfo &pfi,
                                 const AddrPriority &addr_prio) override;
    void prefetchDropped(const DeferredPacket &dpp) override;

  public:
    LLDPrefetcher(const LLDPrefetcherParams &p);
    void addHintDownStream(Base *down_stream) override;
    void regProbeListeners() override;
    void preDumpStats() override;
    void dependenceTrain(const o3::XsDynInstMetaPtr &meta);
    lldp::Hint loadTrain(const PacketPtr &pkt, bool miss) override;
    void hintData(const lldp::Hint &hint, const PacketPtr &demand,
                  Addr addr_p, const uint8_t *data, unsigned size) override;
    void notifyPrefetchUseful(PrefetchSourceType source) override;
    void notifyPrefetchUseful(PrefetchSourceType source,
                              uint64_t candidate_id) override;
    void prefetchUnused(PrefetchSourceType source) override;
    void prefetchUnused(PrefetchSourceType source,
                        uint64_t candidate_id) override;
    void prefetchUnused(Addr paddr, PrefetchSourceType source,
                        uint64_t candidate_id) override;
    void notifyPrefetchMerged(uint64_t candidate_id) override;
    void onHintFeedback(unsigned source, uint64_t candidate_id,
                        HintFeedbackEvent event) override;
    void notifyCandidateDemand(uint64_t candidate_id,
                               const PacketPtr &demand) override;
    void pfHitInCache(PrefetchSourceType source) override;
    void pfHitInCache(PrefetchSourceType source,
                      uint64_t candidate_id) override;
    void pfHitInMSHR(PrefetchSourceType source) override;
    void pfHitInMSHR(PrefetchSourceType source,
                     uint64_t candidate_id) override;
    void pfHitInWB(PrefetchSourceType source) override;
    void pfHitInWB(PrefetchSourceType source,
                   uint64_t candidate_id) override;
    void recordIssuedPrefetchStats(const PacketPtr &pkt) override;
    void calculatePrefetch(const PrefetchInfo &,
                           std::vector<AddrPriority> &) override {}
    void addToQueue(std::list<DeferredPacket> &queue,
                    DeferredPacket &dpp) override;
    void rxHint(BaseMMU::Translation *dpp) override;
};
} // namespace prefetch
} // namespace gem5
#endif // __MEM_CACHE_PREFETCH_LLDP_HH__
