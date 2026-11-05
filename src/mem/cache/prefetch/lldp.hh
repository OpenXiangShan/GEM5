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
#include "mem/cache/prefetch/queued.hh"

namespace gem5
{
class BaseCPU;
struct LLDPrefetcherParams;
namespace prefetch
{
class LLDPrefetcher : public Queued
{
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

    static constexpr unsigned SamplerWays = 2;
    static constexpr unsigned SamplerSets = 256;
    static constexpr unsigned SamplerEntries = SamplerSets * SamplerWays;
    static constexpr unsigned MetaWays = 1;
    static constexpr unsigned MetaSets = 256;
    static constexpr unsigned MetaEntries = MetaSets * MetaWays;
    static constexpr uint8_t SamplerThreshold = 2;
    struct SamplerEntry
    {
        bool valid{false};
        uint64_t addrPTag{0};
        Addr producerPC{0};
        Addr consumerPC{0};
        ContextID context{InvalidContextID};
        Addr addrC{0};
        uint8_t alias{0};
        uint64_t dependencyGeneration{0};
        uint8_t stableCount{0};
        uint8_t rrpv{3};
        uint8_t matchesSincePromotion{0};
        bool fpDirect{false};
    };
    struct MetaEntry
    {
        bool valid{false};
        uint64_t addrPTag{0};
        Addr addrC{0};
        Addr producerPC{0};
        Addr consumerPC{0};
        ContextID context{InvalidContextID};
        uint32_t generation{0};
        uint8_t trainConf{0};
        uint8_t qualityConf{0};
        uint8_t tokens{0};
        bool busy{false};
        uint8_t rrpv{3};
        uint8_t ageDeadline{0};
        bool fpDirect{false};
    };
    std::array<std::array<SamplerEntry, SamplerWays>, SamplerSets>
        samplerTable{};
    std::array<std::array<MetaEntry, MetaWays>, MetaSets>
        metaTable{};
    uint64_t generation{0};
    uint64_t candidateId{0};
    uint64_t version{0};
    std::deque<Training> input;
    struct AddressTraining
    {
        o3::XsDynInstMetaPtr owner;
        Addr producerPC;
        Addr producerAddress;
        Addr consumerAddress;
        Addr consumerPC;
        ContextID context;
        unsigned retries{0};
        bool fpDirect{false};
    };
    std::deque<AddressTraining> addressInput;
    static constexpr unsigned TlbFilterEntries = 64;
    std::deque<Addr> tlbFilter;
    std::unordered_set<Addr> tlbFilterSet;
    std::deque<std::pair<ContextID, InstSeqNum>> observedLoads;
    uint32_t tableEpoch{0};
    struct CandidateOwner
    {
        unsigned row;
        unsigned col;
        uint64_t generation;
        Addr consumerPC;
        PrefetchSourceType source;
        bool meta{false};
        unsigned metaSet{0};
        unsigned metaWay{0};
        uint32_t metaGeneration{0};
        bool fpDirect{false};
        uint64_t consumerGeneration{0}; // Observation identity only.
    };
    Entry *feedbackProducer(const CandidateOwner &owner);
    SubEntry *feedbackConsumer(const CandidateOwner &owner, Entry &entry);
    std::unordered_map<uint64_t, CandidateOwner> candidateOwners;
    std::optional<LookupTraining> s0;
    std::optional<Update> s1;
    EventFunctionWrapper learningEvent;
    const unsigned dependenceQueueSize;
    const unsigned addressQueueSize;
    const unsigned addressRetryLimit;
    const uint8_t maxConf;
    const uint8_t initialConf;
    const uint8_t producerInitialConf;
    const uint8_t producerThreshold;
    const uint8_t consumerThreshold;
    const uint8_t immediateThreshold;
    const unsigned maxChainDepth;
    const bool enableFpDirect;
    BaseCPU *trainingCPU;

    class DependenceListener : public ProbeListenerArgBase<o3::XsDynInstMetaPtr>
    {
        LLDPrefetcher &parent;
      public:
        DependenceListener(LLDPrefetcher &p, ProbeManager *manager)
            : ProbeListenerArgBase(manager, "dependenceTrain"), parent(p) {}
        void notify(const o3::XsDynInstMetaPtr &meta) override
        { parent.dependenceTrain(meta); }
    };
    std::unique_ptr<DependenceListener> dependenceListener;
    class AddressListener : public ProbeListenerArgBase<o3::XsDynInstMetaPtr>
    {
        LLDPrefetcher &parent;
      public:
        AddressListener(LLDPrefetcher &p, ProbeManager *manager)
            : ProbeListenerArgBase(manager, "lldpAddressTrain"), parent(p) {}
        void notify(const o3::XsDynInstMetaPtr &meta) override
        { parent.addressTrain(meta); }
    };
    std::unique_ptr<AddressListener> addressListener;

    struct LLDPStats : public statistics::Group
    {
        LLDPStats(statistics::Group *parent);
        statistics::Scalar trainAccepted, trainDropped, trainSquashed;
        statistics::Scalar dualSourceReplayExcluded;
        statistics::Scalar addressTrainAccepted, addressTrainDropped,
            addressTrainSquashed, addressTrainNoAlias;
        statistics::Scalar samplerAllocations, samplerMatches,
            samplerAliasRebinds,
            metaAllocations, metaUpdates;
        statistics::Vector samplerAlias, candidatesByType;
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
        statistics::Scalar samplerOutputsToMeta, metaTableHits,
            metaTablePrefetches, samplerValidEntries, metaValidEntries;
        statistics::Scalar samplerTargetMismatch, samplerRepromotions,
            metaInvalidations, metaTokenStalls, metaFallbacks;
        statistics::Vector samplerReplacementCnt;
        statistics::Scalar candidateGenerated, candidateQueued, candidateIssued,
            candidateDropped, candidateMerged, candidateUseful, candidateUnused,
            candidateLate;
        statistics::Scalar staleConsumerFeedback;
        statistics::Scalar dependenceQueueCapacity, addressQueueCapacity,
            addressRetryBudget;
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
            fpAddressTrainAccepted, fpAddressTrainDropped, fpAddressPairs,
            fpDemandLookups, fpMetaHits, fpMetaQueued, fpMetaIssued,
            fpMetaUseful, fpMetaLate, fpMetaMerged, fpMetaUnused, fpMetaDropped,
            fpReplayRejected;
        statistics::Scalar fpSamplerValidEntries, fpMetaValidEntries,
            fpProducerEntries, fpConsumerEntries;
        statistics::Vector trainLoadKinds, addressLoadKinds,
            producerEvictions, consumerEvictions, samplerEvictions,
            metaEvictions;
    } stats;

    int findProducer(Addr pc, ContextID context) const;
    int findConsumer(const Entry &entry, Addr pc) const;
    static bool hasFpDependency(const Entry &entry);
    bool isFpMetaCandidate(uint64_t id) const;
    void learningTick();
    Update makeUpdate(LookupTraining training);
    void commitUpdate(const Update &update);
    unsigned validChildren(const Entry &entry) const;
    lldp::Hint pfHint(const PacketPtr &pkt);
    bool isSpatialPrefetch(const PacketPtr &pkt) const;
    static bool isLldpSource(PrefetchSourceType source);
    unsigned samplerSet(Addr addr_p) const;
    unsigned metaSet(Addr addr_p) const;
    unsigned samplerVictim(unsigned set);
    unsigned metaVictim(unsigned set);
    void trainAddressPair(Addr addr_p, Addr addr_c, Addr producer_pc,
                          Addr consumer_pc, ContextID context,
                          unsigned alias, uint64_t dependency_generation,
                          bool fp_direct);
    void updateMetaTable(const SamplerEntry &sample, Addr addr_p);
    struct MetaHit
    {
        Addr addrC{0};
        unsigned set{0};
        unsigned way{0};
        uint32_t generation{0};
    };
    std::optional<MetaHit> lookupMetaTable(Addr addr_p, Addr producer_pc,
                                           Addr consumer_pc, ContextID context);
    void ageMetaTable();
    void updateMetaOwner(uint64_t candidate_id, int result);
    bool queueCandidate(const PacketPtr &demand, const lldp::Hint &hint,
                        Addr addr_p, Addr addr_c,
                        PrefetchSourceType source,
                        std::optional<unsigned> consumer,
                        std::optional<MetaHit> meta_hit = std::nullopt);
    bool filterCandidate(Addr line);
    bool rejectTranslatedPrefetch(const DeferredPacket &dpp,
                                  Addr paddr) override;
    bool rejectPrefetchCandidate(const PrefetchInfo &pfi,
                                 const AddrPriority &addr_prio) override;
    void prefetchDropped(const DeferredPacket &dpp) override;

  public:
    LLDPrefetcher(const LLDPrefetcherParams &p);
    void regProbeListeners() override;
    void preDumpStats() override;
    void dependenceTrain(const o3::XsDynInstMetaPtr &meta);
    void addressTrain(const o3::XsDynInstMetaPtr &meta);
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
