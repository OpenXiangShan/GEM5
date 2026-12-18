#ifndef __MEM_CACHE_PREFETCH_COMPOUND_BOP_HH__
#define __MEM_CACHE_PREFETCH_COMPOUND_BOP_HH__

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "base/statistics.hh"
#include "mem/cache/prefetch/bop_discovery.hh"
#include "mem/cache/prefetch/compound_bop_policy.hh"
#include "mem/cache/prefetch/queued.hh"
#include "params/CompoundBOPPrefetcher.hh"

namespace gem5
{

GEM5_DEPRECATED_NAMESPACE(Prefetcher, prefetch);
namespace prefetch
{

class CompoundBOP : public Queued
{
  public:
    explicit CompoundBOP(const CompoundBOPPrefetcherParams &p);

    void calculatePrefetch(const PrefetchInfo &pfi,
        std::vector<AddrPriority> &addresses) override;
    using Queued::calculatePrefetch;
    void calculatePrefetch(const PrefetchInfo &pfi,
        std::vector<AddrPriority> &addresses, bool late, bool merged = false);

    bool hasPFRequestsInBuffer() override;
    bool GetPFRequestsFromBuffer(
        std::vector<AddrPriority> &addresses) override;
    bool drainRequests(std::vector<AddrPriority> &addresses, bool spare);

    uint64_t getRRInsertCount() const { return rrInsertCount; }
    void recordUseful(Addr addr);
    void recordUnused(Addr addr);

  private:
    using Family = compound_bop::Family;
    using Role = compound_bop::Role;
    using StudentEntry = compound_bop::StudentEntry;
    using SelectedOffset = compound_bop::SelectedOffset;
    using Verification = compound_bop::Verification;
    using PrimaryPolicy = compound_bop::PrimaryPolicy;
    using GlobalChoice = compound_bop::GlobalChoice;
    using PairReset = compound_bop::PairReset;

    static constexpr size_t FamilyCount = 2;
    static constexpr size_t GlobalSlots = 2;
    enum class GlobalMode { Off, Shadow, Extra, Both };

    struct TeacherOffsetEntry
    {
        int64_t offset;
        unsigned score;
        Family family;
    };

    struct RREntry
    {
        Addr fullAddr = 0;
        Addr hashAddr = 0;
    };

    struct DelayQueueEntry
    {
        RREntry rrEntry;
        std::optional<uint8_t> source;
        Tick readyTick;
    };

    struct StudentDelayQueueEntry
    {
        Tick readyTick;
        unsigned filterIndex;
        uint64_t mask;
    };

    struct RecentKey
    {
        Addr addr;
        ContextID context;
        bool secure;
        Addr originPage = 0;
        RequestorID source = 0;
        bool write = false;

        bool operator==(const RecentKey &other) const
        {
            return addr == other.addr && context == other.context &&
                secure == other.secure && originPage == other.originPage &&
                source == other.source && write == other.write;
        }
    };

    struct RecentKeyHash
    {
        size_t operator()(const RecentKey &key) const;
    };

    struct PendingRequest
    {
        AddrPriority request;
        Role role;
        RecentKey key;
        Tick enqueueTick;
        bool lateObserved = false;
        bool global = false;
    };

    struct CompoundBOPStats : public statistics::Group
    {
        explicit CompoundBOPStats(statistics::Group *parent,
            unsigned round_max, unsigned student_slots,
            unsigned student_delay_entries);

        statistics::Scalar deliveryMerges;
        statistics::Scalar deliveryHeld;
        statistics::Scalar deliveryCommits;
        statistics::Scalar deliveryHitCommits;
        statistics::Scalar deliverySkippedHits;
        statistics::Scalar deliveryTrainFull;
        statistics::Scalar deliveryWriteStalls;
        statistics::Scalar deliveryRrConflicts;
        statistics::Scalar deliveryRrRetries;
        statistics::Scalar deliveryFlips;
        statistics::Scalar deliveryFull;
        statistics::Scalar deliveryBorrowed;
        statistics::Scalar deliveryBlocked;
        statistics::Scalar deliveryHitVotes;
        statistics::Scalar deliveryFallback;
        statistics::Scalar thirdGenerated;
        statistics::Scalar thirdEnqueued;
        statistics::Scalar thirdFull;
        statistics::Scalar thirdDequeued;
        statistics::Scalar thirdQueueDelayCycles;
        statistics::Scalar thirdLocalLate;
        statistics::Scalar thirdWait;
        statistics::Scalar thirdParallel;
        statistics::Scalar thirdBypass;
        statistics::Scalar thirdRescued;
        statistics::Scalar teacherPhaseCount;
        statistics::Scalar teacherTestCount;
        statistics::Scalar teacherRoundCount;
        statistics::Distribution teacherVBOPBestScoreDist;
        statistics::Distribution teacherPBOPBestScoreDist;
        statistics::Distribution teacherVBOPWinnerOffsetDist;
        statistics::Distribution teacherPBOPWinnerOffsetDist;
        statistics::Scalar teacherVBOPQualifiedCount;
        statistics::Scalar teacherVBOPRejectedCount;
        statistics::Scalar teacherPBOPQualifiedCount;
        statistics::Scalar teacherPBOPRejectedCount;
        statistics::Scalar rrDelayQueueFullDropCount;

        statistics::Distribution vbopIssueConfidenceDist;
        statistics::Distribution pbopIssueConfidenceDist;
        statistics::Scalar vbopGateBlockedCount;
        statistics::Scalar pbopGateBlockedCount;
        statistics::Scalar extraPromotedCount;

        statistics::Scalar studentPhaseCount;
        statistics::Distribution studentPoolOccupancyDist;
        statistics::Distribution studentPrimaryOffsetDist;
        statistics::Distribution studentExtraOffsetDist;
        statistics::Distribution studentPrimaryCoveragePctDist;
        statistics::Distribution studentExtraMarginalPctDist;
        statistics::Distribution studentCrossOverlapPctDist;
        statistics::Scalar studentVBOPInjectedCount;
        statistics::Scalar studentPBOPInjectedCount;
        statistics::Scalar studentVBOPEvictedCount;
        statistics::Scalar studentPBOPEvictedCount;
        statistics::Scalar studentDelayQueueInsertCount;
        statistics::Scalar studentDelayQueueDrainCount;
        statistics::Scalar studentDelayQueueFullDropCount;
        statistics::Scalar studentTimedOverlapRemoved;
        statistics::Scalar studentTimedExtraAdmitted;
        statistics::Scalar studentBroadcastWrites;
        statistics::Scalar studentMarginalChanges;
        statistics::Distribution studentDelayQueueOccupancyDist;
        statistics::Scalar teacherFallbackIssueCount;
        statistics::Scalar globalProposed;
        statistics::Scalar poolAdmitted;
        statistics::Scalar poolFixedEvictions;
        statistics::Scalar globalOpportunities;
        statistics::Scalar globalTrainCount;
        statistics::Scalar globalCoverageGain;
        statistics::Scalar globalPrimary;
        statistics::Scalar globalExtra;
        statistics::Scalar globalGenerated;
        statistics::Scalar globalCold;
        statistics::Scalar globalReplaced;
        statistics::Scalar globalDequeued;
        statistics::Scalar globalDelayDrops;
        statistics::Scalar globalDelayInserts;
        statistics::Scalar globalPrimaryMissMatches;
        statistics::Scalar globalPrimaryChecks;
        statistics::Scalar globalPrimaryConfirmed;
        statistics::Scalar globalPrimaryTrialOverlap;
        statistics::Scalar globalPrimaryExtraOverlap;
        statistics::Scalar globalRetested;
        statistics::Scalar globalRetestWins;
        statistics::Scalar globalExtraProtected;

        statistics::Distribution issuedOffsetDist;
        statistics::Scalar primaryGeneratedCount;
        statistics::Scalar extraGeneratedCount;
        statistics::Scalar primaryRecentFilteredCount;
        statistics::Scalar extraRecentFilteredCount;
        statistics::Scalar primaryEnqueuedCount;
        statistics::Scalar extraEnqueuedCount;
        statistics::Scalar primaryOverwrittenCount;
        statistics::Scalar extraOverwrittenCount;
        statistics::Scalar primaryDequeuedCount;
        statistics::Scalar extraDequeuedCount;
        statistics::Scalar primaryLocalLateCount;
        statistics::Scalar extraLocalLateCount;
        statistics::Scalar primaryDownstreamLateCount;
        statistics::Scalar extraDownstreamLateCount;
        statistics::Scalar primaryUsefulCount;
        statistics::Scalar extraUsefulCount;
        statistics::Scalar primaryUnusedCount;
        statistics::Scalar extraUnusedCount;
        statistics::Scalar primaryQueueDelayCycles;
        statistics::Scalar extraQueueDelayCycles;
        statistics::Scalar primaryQueueDelayMax;
        statistics::Scalar extraQueueDelayMax;
    };

    const bool delivery;
    const unsigned poolVotes;
    const unsigned poolDomain;
    const unsigned poolScale;
    const bool borrowPort;
    const unsigned thirdEntries;
    const bool globalMarginal;
    const bool thirdParallel;
    const unsigned thirdBypassPct;
    const int keepExtraPct;
    const unsigned globalFeedback;
    const unsigned holdPct;
    const bool globalFallback;
    const bool secondChance;
    const bool repeatHits;
    const unsigned teacherTestsPerAccess;
    const unsigned teacherScoreMax;
    const unsigned teacherRoundMax;
    const unsigned teacherFallbackBadScore;
    const std::array<unsigned, FamilyCount> teacherFamilyBadScore;

    const unsigned rrEntries;
    const Addr tagMask;
    const unsigned rrDelayQueueSize;
    const Tick rrDelayTicks;
    const bool crossPage;

    const unsigned studentVBOPSlots;
    const unsigned studentPBOPSlots;
    const unsigned firstGlobal;
    const bool timedPBOPOverlap;
    const bool broadcastVBOP;
    const bool marginalExtra;
    const GlobalMode globalMode;
    const unsigned globalRoute;
    const unsigned globalVerify;
    const bool globalResidualVote;
    const bool globalConfirmPrimary;
    const PrimaryPolicy globalPrimaryPolicy;
    const bool globalRetest;
    const unsigned globalRenewPct;
    const unsigned globalReplacePct;
    const bool globalGuardExtra;
    const PairReset globalPairReset;
    const GlobalChoice globalChoice;
    const unsigned globalMajorityMin;
    const unsigned globalWindow;
    const unsigned globalSourceDepth;
    const bool globalEarly;
    const bool globalColdOnly;
    const bool globalWaitTeacher;
    const unsigned globalCredit;
    const unsigned globalSourceMin;
    const unsigned globalDropLimit;
    const unsigned globalDenseVotes;
    const unsigned globalWeakGuard;
    const std::vector<int> globalControlOffsets;
    const unsigned globalResidualTap;
    const bool globalTapOnly;
    const unsigned globalProtectPct;
    const unsigned globalMinVotes;
    const bool globalMissOnly;
    const bool globalRRAnchor;
    const unsigned globalMinConfirm;
    const unsigned globalMinGainPct;
    const unsigned globalDelayEntries;
    const double studentConfAlpha;
    const unsigned studentFilterEntries;
    const unsigned studentHashAddrBits;
    const unsigned studentDelayQueueSize;
    const Tick studentDelayTicks;
    const unsigned studentPrimaryThresholdPct;
    const unsigned studentExtraThresholdPct;

    const unsigned issueConfidenceThreshold;
    const unsigned issueConfidenceMax;
    const unsigned issueConfidencePassDecrement;
    const unsigned issueConfidenceFailIncrement;
    const unsigned recentFilterEntries;

    std::vector<TeacherOffsetEntry> teacherOffsets;
    size_t teacherOffsetIndex = 0;
    unsigned teacherBestScore = 0;
    unsigned teacherRound = 0;
    int64_t teacherPhaseBestOffset = 0;
    int64_t teacherFallbackOffset = 0;
    bool teacherFallbackValid = false;
    std::array<bool, FamilyCount> familyQualified{};
    std::array<uint8_t, FamilyCount> familyIssueConfidence{};

    std::vector<RREntry> rrLeft;
    std::vector<RREntry> rrRight;
    std::deque<DelayQueueEntry> rrDelayQueue;
    uint64_t rrInsertCount = 0;
    EventFunctionWrapper rrDelayQueueEvent;

    // The delivery scheduler advances only cycles with useful work. The
    // DQ prefix already inserted in RR still occupies physical slots.
    struct TrainEntry
    {
        std::unique_ptr<PrefetchInfo> pfi;
        bool merged;
    };
    std::deque<TrainEntry> trainBuffer;
    std::deque<StudentDelayQueueEntry> filterWrites;
    std::vector<bool> rrValid;
    size_t rrDone = 0;
    unsigned rrReadMask = 0;
    Tick nextTrain = 0;
    Tick phaseFreeze = 0;
    Tick phaseCommit = 0;
    std::unique_ptr<PrefetchInfo> tail;
    std::vector<int64_t> tailWinners;
    EventFunctionWrapper deliveryEvent;

    std::vector<StudentEntry> studentEntries;
    std::vector<uint64_t> studentFilter;
    std::vector<uint32_t> crossFamilyOverlap;
    std::vector<uint64_t> timedPBOPFilter;
    std::vector<uint32_t> timedCrossOverlap;
    std::deque<StudentDelayQueueEntry> studentDelayQueue;
    std::vector<BopDiscovery> discovery;
    std::vector<BopDiscovery> poolDiscovery;
    BopRegionHistory poolRegion{8};
    std::deque<uint16_t> poolHistory;
    std::optional<Addr> globalReadyLine;
    std::optional<BopRegionHistory> regionHistory;
    std::deque<BopRegionHistory::Source> routeHistory;
    BopMajority majority;
    std::optional<uint8_t> trialSource;
    unsigned routeSamples = 0;
    unsigned verifyMatches = 0;
    unsigned verifyCost = 0;
    unsigned verifyExtraOnly = 0;
    uint64_t primaryMask = 0;
    uint64_t extraMask = 0;
    size_t skipTrialSources = 0;
    size_t skipExtraSources = 0;
    uint64_t timedHits = 0;
    bool verifyFixed = false;
    bool retesting = false;
    bool mayReplace = false;
    bool bypassThird = false;
    compound_bop::ExtraContinuity extraContinuity;
    compound_bop::ExtraChoice extraChoice;
    compound_bop::TrainingTags trainingTags;
    compound_bop::ChoiceInterval choiceInterval;
    Cycles lastVerifyCycle = Cycles(-1);
    Cycles lastPrimaryCheck = Cycles(-1);
    uint8_t routeDrops = 0;
    bool firstTeacherDone = false;
    std::array<std::optional<uint8_t>, GlobalSlots> routeBudget{};
    BopSourceCounts routeCounts;
    std::array<BopDiscovery::Vote, GlobalSlots> routeWinners{};
    std::deque<Addr> residualHistory;
    std::array<uint32_t, GlobalSlots> residualHits{};
    uint32_t residualExtraHits = 0;
    int64_t residualFixedExtra = 0;
    std::array<uint8_t, GlobalSlots> globalConfirm{};
    Cycles lastConfirmCycle = Cycles(-1);
    std::vector<uint32_t> globalOverlap;
    std::deque<StudentDelayQueueEntry> globalDelayQueue;
    uint32_t studentPhaseTrainCount = 0;
    std::vector<SelectedOffset> studentSelectedOffsets;
    bool studentSelectedValid = false;
    bool studentSelectedEnable = false;

    compound_bop::OverwriteFifo<PendingRequest> primaryFifo;
    compound_bop::OverwriteFifo<PendingRequest> extraFifo;
    compound_bop::OverwriteFifo<PendingRequest> thirdFifo;
    compound_bop::WeightedArbiter outputArbiter;
    std::deque<RecentKey> recentFilterOrder;
    std::unordered_set<RecentKey, RecentKeyHash> recentFilterSet;
    std::unordered_map<Addr, Role> dequeuedRoleByAddress;
    std::unordered_set<Addr> downstreamLateRecorded;

    CompoundBOPStats stats;

    static size_t familyIndex(Family family);
    Family offsetFamily(int64_t offset) const;
    unsigned familySlotBegin(Family family) const;
    unsigned familySlotEnd(Family family) const;
    unsigned studentOccupancy() const;

    Addr rrTag(Addr addr) const;
    unsigned rrIndex(Addr addr) const;
    bool testRR(Addr addr) const;
    void insertIntoRR(const RREntry &entry);
    void enqueueRR(Addr addr, std::optional<uint8_t> source);
    void observeRoute(Addr line, std::optional<uint8_t> source, bool miss);
    void scoreGlobalTrial(Addr line, const PrefetchInfo &pfi,
                          uint64_t hits, bool merged);
    void enqueueFilterTrial(Addr addr);
    void writeDelayedSource(Addr addr);
    void clearFilterBits(uint64_t mask);
    void updateFilterRoles();
    void finishGlobalTrial();
    void routeExtra(const PrefetchInfo &pfi, uint8_t source,
                    std::vector<SelectedOffset> &selected);
    void rrDelayQueueEventWrapper();
    void scheduleDelivery(Tick when);
    void deliveryStep();
    void commitTraining(const PrefetchInfo &pfi, bool merged = false);
    void issueOffsets(const PrefetchInfo &pfi, std::optional<uint8_t> source);
    void consumeHistory(const DelayQueueEntry &ready);
    bool runTeacherTest(Addr addr, const PrefetchInfo &pfi,
        std::vector<int64_t> &qualified_winners);
    bool runTeacherTests(Addr addr, const PrefetchInfo &pfi,
        std::vector<int64_t> &qualified_winners);
    void commitTeacherPhase(std::vector<int64_t> &qualified_winners);
    void updateFamilyIssueConfidence();

    unsigned studentHashIndex(Addr line_addr) const;
    void studentDrainDelayQueue();
    void writeDelayedFixed(Addr addr);
    void studentInsertFilterMask(unsigned index, uint64_t mask);
    void studentEnqueuePrediction(Addr train_addr, size_t slot);
    std::optional<unsigned> predictionIndex(Addr addr, int64_t offset) const;
    uint64_t studentObserve(Addr addr);
    size_t globalOverlapIndex(size_t lhs, size_t rhs) const;
    void observeGlobal(Addr line, bool miss);
    void nominateGlobalOffsets();
    uint32_t overlapFor(size_t lhs, size_t rhs) const;
    void updateStudentEntryConfidence();
    void insertTeacherWinner(int64_t offset);
    void admitPoolNominee();
    void finishStudentPhase(const std::vector<int64_t> &teacher_winners);
    void clearStudentPhase(bool extra_changed);

    RecentKey recentKey(const PrefetchInfo &pfi, Addr addr) const;
    bool recentFilterAccept(const RecentKey &key);
    void enqueueCandidate(const PrefetchInfo &pfi, int64_t offset,
        Role role, bool global, Family port, bool third);
    void observeLocalFifoLate(const PrefetchInfo &pfi);
    void forwardRequest(std::vector<AddrPriority> &addresses,
                        std::optional<Role> role);
    void recordDownstreamLate(Addr addr);
    void recordRoleEvent(Addr addr, statistics::Scalar &primary_stat,
        statistics::Scalar &extra_stat, bool erase);

    void InsertPFRequestToBuffer(const AddrPriority &addr_prio) override
    {
        panic("CompoundBOP uses separate Primary and Extra FIFOs");
    }
};

} // namespace prefetch
} // namespace gem5

#endif // __MEM_CACHE_PREFETCH_COMPOUND_BOP_HH__
