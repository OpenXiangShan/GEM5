#ifndef __CPU_PRED_BTB_DECOUPLED_BPRED_HH__
#define __CPU_PRED_BTB_DECOUPLED_BPRED_HH__

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "arch/generic/pcstate.hh"
#include "base/types.hh"
#include "cpu/o3/cpu_def.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/pred/bpred_unit.hh"
#include "cpu/pred/btb/abtb.hh"
#include "cpu/pred/btb/bpu_profiler.hh"
#include "cpu/pred/btb/btb_ittage.hh"
#include "cpu/pred/btb/btb_mgsc.hh"
#include "cpu/pred/btb/btb_tage.hh"
#include "cpu/pred/btb/btb_ubtb.hh"
#include "cpu/pred/btb/common.hh"
#include "cpu/pred/btb/ftq.hh"
#include "cpu/pred/btb/h2p_table.hh"
#include "cpu/pred/btb/history_manager.hh"
#include "cpu/pred/btb/mbtb.hh"
#include "cpu/pred/btb/microtage.hh"
#include "cpu/pred/btb/pairtage.hh"
#include "cpu/pred/btb/ras.hh"
#include "cpu/pred/btb/timed_base_pred.hh"
#include "cpu/pred/general_arch_db.hh"
#include "debug/BTB.hh"
#include "debug/DBPBTBStats.hh"
#include "debug/DecoupleBP.hh"
#include "debug/DecoupleBPProbe.hh"
#include "enums/SMTFTQMode.hh"
#include "enums/SMTFTQPolicy.hh"
#include "params/DecoupledBPUWithBTB.hh"

namespace gem5
{

namespace branch_prediction
{

namespace btb_pred
{

using DynInstPtr = o3::DynInstPtr;
using CPU = o3::CPU;

/**
 * @class DecoupledBPUWithBTB
 * @brief A decoupled branch predictor implementation using BTB-based design
 *
 * This predictor implements a decoupled front-end with:
 * - Multiple prediction stages (UBTB -> BTB/TAGE/ITTAGE)
 * - Fetch Target Queue (FTQ) for managing predicted targets
 * - Speculative history updates and squash recovery
 */
class DecoupledBPUWithBTB : public BPredUnit
{
    static constexpr int MaxThreads = o3::MaxThreads;

  public:
    typedef DecoupledBPUWithBTBParams Params;
    class AlternateCheckpoint
    {
        friend class DecoupledBPUWithBTB;
        const DecoupledBPUWithBTB *owner;
        TimedBaseBTBPredictor::SpeculativeCheckpoint restore;

        AlternateCheckpoint(const DecoupledBPUWithBTB *owner,
            TimedBaseBTBPredictor::SpeculativeCheckpoint restore)
            : owner(owner), restore(std::move(restore))
        {}

      public:
        AlternateCheckpoint() : owner(nullptr) {}
        explicit operator bool() const { return bool(restore); }
    };

    DecoupledBPUWithBTB(const Params &params);

  private:
    CPU *cpu;
    ThreadID nextPredictTid = 0;
    const unsigned numPredictingThreads;
    unsigned predictWidth;  // Prediction block width in bytes
    unsigned maxInstsNum;

    const unsigned historyBits;

    const Addr MaxAddr{~(0ULL)};

    UBTB *ubtb{};
    AheadBTB *abtb{};
    MBTB *mbtb{};
    MicroTAGE *microtage{};
    PairTAGE *pairtage{};
    BTBTAGE *tage{};
    BTBITTAGE *ittage{};
    BTBMGSC *mgsc{};
    btb_pred::BTBRAS *ras{};

    std::vector<std::string> bpDBSwitches;
    bool someDBenabled{false};
    bool enableBranchTrace{false};
    bool enablePredFSQTrace{false};
    bool enableFetchBlockTrace{false};

    bool checkGivenSwitch(std::vector<std::string> switches, std::string switchName) {
        for (auto &sw : switches) {
            if (sw == switchName) {
                return true;
            }
        }
        return false;
    }
    void removeGivenSwitch(std::vector<std::string> &switches, std::string switchName) {
        auto it = std::remove(switches.begin(), switches.end(), switchName);
        switches.erase(it, switches.end());
    }
    DataBase bpdb;
    TraceManager *bptrace;
    TraceManager *predTraceManager;  // Trace manager for prediction-time events
    TraceManager *fetchBlockTrace{};  // Trace manager for FTQ block lifetimes

    void initDB();

    /** Record FTQ blocks [first, last] as they leave the FTQ. */
    void traceFetchBlocks(ThreadID tid, FetchTargetId first,
                          FetchTargetId last, bool squashed);

    std::vector<TimedBaseBTBPredictor*> components{};
    unsigned numComponents{};
    unsigned numStages{};
    unsigned ftqEntries;
    SMTFTQMode ftqMode;
    SMTFTQPolicy ftqPolicy;
    unsigned smtFTQThreshold;

    FetchTargetQueue ftq;

    struct
    {
        Addr s0PC;
        std::vector<FullBTBPrediction> predsOfEachStage{};
        boost::dynamic_bitset<> s0History;  ///< global History bits
        boost::dynamic_bitset<> s0PHistory;  ///< path History bits
        boost::dynamic_bitset<> s0BwHistory;  ///< global backward History bits
        std::vector<boost::dynamic_bitset<>> s0LHistory;  ///< local History bits
        boost::dynamic_bitset<> commitHistory;
        FullBTBPrediction finalPred;      ///< Final prediction
        unsigned numOverrideBubbles{0};
        bool validprediction{false};
        bool squashing{false};
        bool nextPredictionAfterSquash{false};
        bool blockPredictionPending{false};
        bool redirectPending{false};
        bool consumedOverrideBubbleThisTick{false};
        bool blockedForUpdateThisTick{false};
    } threads[MaxThreads];

    std::vector<HistoryManager> historyManagers;
    std::vector<unsigned> resolveDequeueFailCounters;
    const unsigned resolveBlockThreshold;
    const bool enableH2PTable;
    const bool enableH2PWeakConfidence;
    const bool enableH2PProviderFilter;
    const unsigned h2pMinProviderTable;
    const uint64_t h2pAgeInsts;
    H2PTable h2pTable;
    uint64_t h2pAgeRemaining;
    bool alternateQuery = false;

    const unsigned twoTakenMaxRunAhead;
    const bool twoTakenFilterIndirectCallsAndReturns;

    bool sharedFTQMode() const;
    unsigned activeFTQThreads() const;
    unsigned totalFTQEntries() const;
    unsigned sharedFTQAllocation(unsigned entries) const;
    unsigned logicalMaxFTQEntries(ThreadID tid) const;
    unsigned logicalFreeFTQEntries(ThreadID tid) const;
    bool ftqFull(ThreadID tid) const;
    void classifyH2PBranches(FetchTarget &target, FullBTBPrediction &prediction);
    void trainH2P(const BranchOutcome &branch, const FetchTarget &target);
    AlternateCheckpoint checkpointAlternateState();
    TimedBaseBTBPredictor::SpeculativeCheckpoint enterAlternate(
        const AlternateCheckpoint &state = {});

    bool isThreadActive(ThreadID tid) const;
    bool canStartPrediction(ThreadID tid) const;
    std::vector<ThreadID> scheduleThreads();

    void processNewPrediction(ThreadID tid);
    void enqueueSecondBlock(ThreadID tid);
    void recordTwoTakenBlockEnqueue(FetchTarget &target,
                                  TwoTakenBlockKind kind);
    void recordTwoTakenBlockOutcome(const FetchTarget &target,
                                  const PreparedUpdate &update);

    void enqueuePrediction(ThreadID tid, FullBTBPrediction &pred);
    FetchTarget createFetchTargetEntry(ThreadID tid, Addr startPC, FullBTBPrediction &pred);

    void updateHistoryForPrediction(FetchTarget &entry, FullBTBPrediction &pred);

    void fillAheadPipeline(FetchTarget &entry);

    // Tick helper functions
    void requestNewPrediction(ThreadID tid);

#ifndef NDEBUG
    void checkFoldedHistories(ThreadID tid, const char *reason);
#endif

    void histShiftIn(int shamt, bool taken, boost::dynamic_bitset<> &history);

    void pHistShiftIn(int shamt, bool taken, boost::dynamic_bitset<> &history, Addr pc, Addr target);

    void printTarget(const FetchTarget &e)
    {
        DPRINTFR(DecoupleBPProbe, "FSQ Predicted target: ");
        DPRINTFR(DecoupleBPProbe,
                 "%#lx-[%#lx, %#lx) --> %#lx, taken: %lu\n",
                 e.startPC, e.predBranchInfo.pc,
                 e.predBranchInfo.pc + e.predBranchInfo.size,
                 e.predBranchInfo.target,
                 e.predTaken);
    }

    /**
     * @brief Generate final prediction from all stages
     *
     * Collects predictions from all stages and:
     * - Selects the latest valid stage, including fallthrough
     * - Generates necessary bubbles
     * - Updates prediction state
     */
    void generateFinalPredAndCreateBubbles(ThreadID tid);
    int selectS3Source(ThreadID tid, const FullBTBPrediction &pred,
                       bool use_live_dynamic_meta) const;
    void setPredictionSources(ThreadID tid);
    void fastTrainPredictors(ThreadID tid);

    void clearPreds(ThreadID tid) {
        for (int i = 0; i < threads[tid].predsOfEachStage.size(); ++i) {
            threads[tid].predsOfEachStage[i] = FullBTBPrediction();
            threads[tid].predsOfEachStage[i].predSource = i;
        }
    }

    void printBTBEntry(const BranchPrediction &e) {
        DPRINTF(BTB,
            "Branch candidate: valid %d, pc:%#lx, size:%d, taken:%d, "
            "target:%#lx, cond:%d, indirect:%d, call:%d, return:%d\n",
            e.valid, e.branch.pc, e.branch.size, e.taken, e.branch.target, e.branch.isCond, e.branch.isIndirect,
            e.branch.isCall, e.branch.isReturn);
    }

    void printFullBTBPrediction(const FullBTBPrediction &pred) {
        DPRINTF(DecoupleBP, "dumping FullBTBPrediction\n");
        DPRINTF(DecoupleBP, "bbStart: %#lx, valid: %d, btbEntry:\n",
                pred.bbStart, pred.valid);
        for (auto &e: pred.btbEntries) {
            printBTBEntry(e);
        }
    }

    /**
     * @brief Statistics collection for branch prediction
     *
     * Tracks detailed statistics about:
     * - Branch types and mispredictions
     * - Predictor component usage
     * - Queue utilization
     * - Per-stage sources and overrides
     */
    struct DBPBTBStats : public statistics::Group {
        // Branch type statistics
        statistics::Scalar condNum;      ///< Number of conditional branches
        statistics::Scalar uncondNum;    ///< Number of unconditional branches
        statistics::Scalar returnNum;    ///< Number of return instructions
        statistics::Scalar otherNum;     ///< Number of other control instructions

        // Misprediction statistics
        statistics::Scalar condMiss;     ///< Conditional branch mispredictions
        statistics::Scalar uncondMiss;   ///< Unconditional branch mispredictions
        statistics::Scalar returnMiss;   ///< Return mispredictions
        statistics::Scalar otherMiss;    ///< Other control mispredictions

        statistics::Scalar h2pTruePositive;
        statistics::Scalar h2pFalsePositive;
        statistics::Scalar h2pFalseNegative;
        statistics::Formula h2pCoverage;
        statistics::Formula h2pPrecision;
        statistics::Scalar h2pAllocations;
        statistics::Scalar h2pAllocationDrops;

        // Fine-grained branch classification statistics
        statistics::Vector branchClassCounts; ///< Classified branch occurrences
        statistics::Vector branchClassMisses; ///< Mispredictions per class
        statistics::Scalar branchClassCountsTotal; ///< Total classified branches
        statistics::Vector controlSquashByClass; ///< Commit/Resolve-path squashes per class

        // Branch coverage statistics
        statistics::Scalar staticBranchNum;           ///< Total static branches seen
        statistics::Scalar staticBranchNumEverTaken;  ///< Static branches ever taken

        statistics::Vector predsOfEachStage;
        statistics::Scalar overrideBubbleNum;
        statistics::Scalar overrideCount;

        statistics::Vector commitPredsFromEachStage;
        statistics::Formula commitOverrideBubbleNum;
        statistics::Formula commitOverrideCount;
        // Track override reasons
        statistics::Scalar overrideFallThruMismatch;
        statistics::Scalar overrideControlAddrMismatch;
        statistics::Scalar overrideTargetMismatch;

        statistics::Distribution ftqEntryDist;
        statistics::Scalar ftqEntryEnqueued;
        statistics::Scalar ftqEntryCommitted;
        statistics::Scalar controlSquashFromDecode;
        statistics::Scalar controlSquashFromCommit;
        statistics::Scalar controlSquashFromPredecode;
        statistics::Scalar nonControlSquash;
        statistics::Scalar trapSquash;

        statistics::Scalar ftqNotValid;
        statistics::Scalar ftqFullCannotEnq;
        statistics::Distribution commitFtqInstBytes;
        statistics::Distribution commitFtqEntryHasInsts;
        // Write back once an FTQ entry finishes fetch.
        statistics::Distribution commitFtqEntryFetchedInsts;
        statistics::Scalar commitFtqEntryOnlyHasOneJump;

        statistics::Scalar btbHit;
        statistics::Scalar btbMiss;
        statistics::Scalar btbEntriesWithDifferentStart;
        statistics::Scalar btbEntriesWithOnlyOneJump;

        statistics::Scalar predFalseHit;
        statistics::Scalar commitFalseHit;

        // Window blocking statistics
        statistics::Scalar predictionBlockedForUpdate;  // Times prediction was blocked for update priority
        statistics::Scalar scheduleIneligibleThreadSkips;
        statistics::Scalar scheduleNoEligibleThread;
        statistics::Scalar redirectPendingPredictionSkips;
        statistics::Distribution predictionsStartedPerCycle;
        statistics::Vector predictionsStartedByThread;

        statistics::Scalar s1PredWrongFallthrough;
        statistics::Scalar s1PredWrongUbtb;
        statistics::Scalar s1PredWrongAbtb;
        statistics::Scalar s1PredWrongPairtage;
        statistics::Vector2d s1PredWrongBySourceAndReason;
        statistics::Scalar s3PredWrongMbtb;
        statistics::Scalar s3PredWrongTage;
        statistics::Scalar s3PredWrongSc;
        statistics::Scalar s3PredWrongIttage;
        statistics::Scalar s3PredWrongRas;

        DBPBTBStats(statistics::Group* parent, unsigned numStages,
                    unsigned ftqSize, unsigned predictWidth, unsigned maxInstsNum,
                    unsigned numThreads);
    } dbpBtbStats;

    struct TwoTakenStats : public statistics::Group
    {
        explicit TwoTakenStats(statistics::Group *parent);

        statistics::Scalar firstblockEnqueued;
        statistics::Scalar secondBlockEnqueued;
        statistics::Scalar secondBlockFtqBlocked;
        statistics::Scalar secondBlockTypeFiltered;
        statistics::Vector2d blockEnqueuedByType;
        statistics::Vector2d blockCommitedByType;
        statistics::Vector2d blockCorrectByType;
    } twoTakenStats;

    std::unique_ptr<BPUProfiler> profiler;

  public:
    /**
     * @brief Main prediction cycle function
     *
     * This function handles:
     * - FTQ management
     * - Prediction generation
     * - Speculative history updates
     * - Statistics collection
     */
    void tick();

    // A fork is query-local; trained tables and the live FTQ remain shared.
    // Retain the source's TAGE metadata when saving a request: an ID alone can
    // be reused after squash. An expired source returns an empty checkpoint.
    // Use only with one thread and the standard MBTB/TAGE pair;
    // no SMT or UpperBound shadow state.
    AlternateCheckpoint startAlternate(FetchTargetId targetId,
        const std::shared_ptr<void> &sourceTageMeta,
        const BranchInfo &branch, bool predictedTaken);
    FullBTBPrediction predictAlternate(const AlternateCheckpoint &state, Addr pc);
    void advanceAlternate(AlternateCheckpoint &state, FullBTBPrediction &prediction);

    void squash(const InstSeqNum &squashed_sn, ThreadID tid)
    {
        panic("Squashing decoupled BP with tightly coupled API\n");
    }
    void squash(const InstSeqNum &squashed_sn, const PCStateBase &corr_target,
                bool actually_taken, ThreadID tid)
    {
        panic("Squashing decoupled BP with tightly coupled API\n");
    }

    void setCpu(CPU *_cpu) { cpu = _cpu; }

    void consumeFetchTarget(unsigned fetched_inst_num, ThreadID tid);

    /** Mark the current fetching block as fetched by 2-Fetch. */
    void markTwoFetchBlock(ThreadID tid);

    struct BpTrace : public Record
    {
        void set(uint64_t fsqId, uint64_t startPC, uint64_t controlPC, uint64_t controlType,
            uint64_t taken, uint64_t mispred, uint64_t fallThruPC,
            uint64_t source, uint64_t target) {
            _uint64_data["fsqId"] = fsqId;
            _uint64_data["startPC"] = startPC;
            _uint64_data["controlPC"] = controlPC;
            _uint64_data["controlType"] = controlType;
            _uint64_data["taken"] = taken;
            _uint64_data["mispred"] = mispred;
            _uint64_data["fallThruPC"] = fallThruPC;
            _uint64_data["source"] = source;
            _uint64_data["target"] = target;
        }
        BpTrace(uint64_t fsqId, const FetchTarget &target,
                const DynInstPtr &inst, bool mispred);
    };

    // Prediction trace record for tracking prediction-time information
    struct PredictionTrace : public Record
    {
        void set(uint64_t fsqId, uint64_t startPC, uint64_t predTaken, uint64_t predEndPC,
                 uint64_t controlPC, uint64_t target,
                 uint64_t predSource, uint64_t btbHit) {
            _uint64_data["fsqId"] = fsqId;
            _uint64_data["startPC"] = startPC;
            _uint64_data["predTaken"] = predTaken;
            _uint64_data["predEndPC"] = predEndPC;
            _uint64_data["controlPC"] = controlPC;
            _uint64_data["target"] = target;
            _uint64_data["predSource"] = predSource;
            _uint64_data["btbHit"] = btbHit;
        }

        PredictionTrace(uint64_t id, const FetchTarget &entry) {
            _tick = curTick();
            set(id, entry.startPC, entry.predTaken, entry.predEndPC,
                entry.predBranchInfo.pc, entry.predBranchInfo.target,
                entry.predSource, entry.isHit ? 1 : 0);
        }
    };

    // Fetch block trace recorded when a block leaves FTQ by commit or squash
    struct FetchBlockTrace : public Record
    {
        // Branch type of a block without a predicted taken branch
        static constexpr uint64_t noBranchType = 0xff;

        FetchBlockTrace(ThreadID tid, FetchTargetId id, const FetchTarget &e,
                        bool squashed)
        {
            _tick = curTick();
            const bool taken = e.predTaken;
            const Addr end = taken ? e.predBranchInfo.getEnd() : e.predEndPC;
            // Fingerprint
            _uint64_data["tid"] = tid;
            _uint64_data["fsqId"] = id;
            _uint64_data["startPC"] = e.startPC;
            _uint64_data["taken"] = taken;
            _uint64_data["brPC"] = taken ? e.predBranchInfo.pc : 0;
            _uint64_data["target"] =
                taken ? e.predBranchInfo.target : e.predEndPC;
            _uint64_data["brType"] =
                taken ? e.predBranchInfo.getType() : noBranchType;
            // Features
            _uint64_data["byteSize"] = end - e.startPC;
            _uint64_data["fetchInstNum"] = e.fetchInstNum;
            _uint64_data["commitInstNum"] = e.commitInstNum;
            _uint64_data["commitInstBytes"] = e.commitInstBytes;
            // Events
            _uint64_data["predSource"] = e.predSource;
            _uint64_data["isTwoTakenBlock"] = e.isTwoTakenBlock;
            _uint64_data["isTwoFetchBlock"] = e.isTwoFetchBlock;
            _uint64_data["squashed"] = squashed;
            // Timing
            _uint64_data["predTick"] = e.predTick;
            _uint64_data["enqTick"] = e.enqTick;
            _uint64_data["fetchTick"] = e.fetchTick;
        }
    };

    enum class BpuBlameSource : uint8_t { BTB, TAGE, SC, ITTAGE, RAS };

    BpuBlameSource classifyS3WrongSource(
        const FetchTarget &entry, const BranchInfo &actualBranch,
        bool actuallyTaken) const;

    BpuBlameSource classifyControlRedirectBlame(
        const DynInstPtr &inst, bool actually_taken) const;

    // redirect the target
    void controlSquash(unsigned fsq_id,
                       const PCStateBase &control_pc,
                       const PCStateBase &target_pc,
                       const DynInstPtr &inst,
                       const StaticInstPtr &static_inst, unsigned inst_bytes,
                       bool actually_taken, const InstSeqNum &squashed_sn,
                       ThreadID tid, const unsigned &currentLoopIter,
                       const bool fromCommit, bool fromPredecode = false,
                       const bool trustTargetPc = false);

    // keep the target: original prediction might be right
    // For memory violation, target continues after squashing
    void nonControlSquash(unsigned fsq_id,
                          const PCStateBase &inst_pc, Addr redirect_pc,
                          const InstSeqNum seq, ThreadID tid, const unsigned &currentLoopIter);

    // Not a control. But target is actually disturbed
    void trapSquash(
        unsigned fsq_id, Addr last_committed_pc,
        const PCStateBase &inst_pc, ThreadID tid,
        const unsigned &currentLoopIter,
        const std::vector<BranchOutcome> &committed_branches);

    void commit(
        FetchTargetId fsqID, ThreadID tid,
        const std::vector<CommittedFetchBlock> &committedBlocks);

    // Fetch-facing interface: read the current FTQ fetch head.
    bool ftqHasFetching(ThreadID tid) const { return ftq.hasTarget(ftq.fetchId(tid), tid); }
    bool ftqHasTarget(ThreadID tid, FetchTargetId id) const
    {
        return ftq.hasTarget(id, tid);
    }
    FetchTargetId ftqFetchId(ThreadID tid) const { return ftq.fetchId(tid); }
    FetchTargetId ftqBpuPtr(ThreadID tid) const
    {
        return ftq.empty(tid) ? 0 : ftq.backId(tid) + 1;
    }
    FetchBlockPrediction ftqFetchBlockById(ThreadID tid,
                                           FetchTargetId id) const
    {
        assert(ftq.hasTarget(id, tid));
        const auto &target = ftq.get(id, tid);
        return {id, target.startPC, target.predEndPC, target.predTaken,
                target.predBranchInfo.pc, target.predBranchInfo.target,
                static_cast<unsigned>(target.predBranchInfo.size)};
    }
    FetchBlockPrediction ftqFetchBlock(ThreadID tid, unsigned offset = 0) const
    {
        return ftqFetchBlockById(tid, ftq.fetchId(tid) + offset);
    }
    bool ftqHasNext(ThreadID tid) const
    {
        return ftq.hasTarget(ftq.fetchId(tid) + 1, tid);
    }
    bool canFetchAcrossTargets(ThreadID tid) const
    {
        return ftqHasNext(tid) || !ftqFull(tid);
    }
    bool consumedOverrideBubble(ThreadID tid) const
    {
        return threads[tid].consumedOverrideBubbleThisTick;
    }
    bool blockedForUpdate(ThreadID tid) const
    {
        return threads[tid].blockedForUpdateThisTick;
    }
    bool isFtqFull(ThreadID tid) const { return ftqFull(tid); }
    int getTargetTidByFetchQueueSize(const std::array<bool, MaxThreads> &eligible,
                                     unsigned *ineligibleSkips,
                                     const std::array<unsigned, MaxThreads> &fetchQueueSizes)
    {
        return ftq.getTargetTidByFetchQueueSize(eligible, ineligibleSkips, fetchQueueSizes);
    }

    // Legacy BPredUnit interface; decoupled prediction uses the FTQ APIs.
    void uncondBranch(ThreadID tid, Addr pc, void *&bp_history) override {}

    void squash(ThreadID tid, void *bp_history) override {}

    void btbUpdate(ThreadID tid, Addr instPC, void *&bp_history) override {}

    void update(ThreadID tid, Addr instPC, bool taken, void *bp_history,
                bool squashed, const StaticInstPtr &inst,
                Addr corrTarget) override
    {
    }

    bool lookup(ThreadID tid, Addr instPC, void *&bp_history) override { return false; }

    void overrideStats(OverrideReason overrideReason);

    void checkHistories(const boost::dynamic_bitset<> &history,
                        const boost::dynamic_bitset<> &phistory,
                        ThreadID tid);

    Addr getPreservedReturnAddr(const DynInstPtr &dynInst);

    void recoverHistoryForSquash(
        const HistoryRecoveryContext &context,
        FetchTargetId targetId,
        const DirectionHistoryUpdate &ghistUpdate,
        const DirectionHistoryUpdate &bwhistUpdate,
        const PathHistoryUpdate &phistUpdate,
        const BranchInfo &recoveryBranch,
        bool actuallyTaken,
        SquashType squashType);

    // Common logic for squash handling
    void handleSquash(
        ThreadID tid, unsigned target_id,
        SquashType squash_type,
        const PCStateBase &squash_pc,
        Addr redirect_pc,
        bool is_conditional = false,
        bool actually_taken = false,
        const BranchInfo *control_branch = nullptr,
        const std::vector<BranchOutcome> *trap_committed_branches = nullptr);

    BranchInfo makeBranchInfo(Addr control_pc, Addr target_pc,
                              const DynInstPtr &inst,
                              const StaticInstPtr &static_inst,
                              unsigned inst_size) const;

    void resetPC(Addr new_pc);
    void resetPC(ThreadID tid, Addr new_pc);

    // Helper functions for update
    bool resolveUpdate(const std::vector<BranchOutcome> &events);
    void updatePredictorComponents(const PredictionUpdateContext &context,
                                   const PreparedUpdate &update);
    void updateStatistics(const FetchTarget &target,
                          const PreparedUpdate &update);
    void notifyResolveSuccess(ThreadID tid);
    void notifyResolveFailure(ThreadID tid);
    void blockPredictionOnce(ThreadID tid);
    void setRedirectPending(ThreadID tid, bool pending);

    /**
     * @brief Types of control flow instructions for misprediction tracking
     */
    enum CfiType
    {
        COND,     ///< Conditional branch
        UNCOND,   ///< Unconditional branch
        RETURN,   ///< Return instruction
        OTHER     ///< Other control flow instruction
    };

    /**
     * @brief Fine-grained branch classes used to tie stats to predictors
     */
    enum class BranchClass : uint8_t
    {
        CondBranch = 0,   ///< Conditional direct branches (TAGE focus)
        DirectCall,       ///< Direct call instructions (RAS + BTB)
        IndirectCall,     ///< Indirect call instructions (ITTAGE + RAS)
        Return,           ///< Return instructions (RAS)
        DirectJump,       ///< Direct, non-call control transfers (BTB)
        IndirectJump,     ///< Indirect jumps that are not calls/returns (ITTAGE)
        Unknown,          ///< Fallback for unexpected classifications
        NumClasses        ///< Sentinel used for sizing stat containers
    };

    static constexpr size_t NumBranchClasses =
        static_cast<size_t>(BranchClass::NumClasses);

    void addCfi(CfiType type, bool mispred) {
        switch (type) {
            case COND:
                dbpBtbStats.condNum++;
                if (mispred)
                    dbpBtbStats.condMiss++;
                break;
            case UNCOND:
                dbpBtbStats.uncondNum++;
                if (mispred)
                    dbpBtbStats.uncondMiss++;
                break;
            case RETURN:
                dbpBtbStats.returnNum++;
                if (mispred)
                    dbpBtbStats.returnMiss++;
                break;
            case OTHER:
                dbpBtbStats.otherNum++;
                if (mispred)
                    dbpBtbStats.otherMiss++;
                break;
        }
        DPRINTF(DBPBTBStats, "Miss type: %d\n", type);
    }

    BranchClass classifyBranch(const DynInstPtr &inst) const;
    BranchClass classifyBranch(const StaticInstPtr &inst) const;
    static const char *branchClassName(BranchClass cls);
    void addBranchClassStat(BranchClass cls, bool mispred);
    void addControlSquashCommitStat(BranchClass cls);

    void addFtqNotValid() {
        dbpBtbStats.ftqNotValid++;
    }

    /**
     * @brief Process a branch instruction during commit
     *
     * Records branch statistics and notifies component commit hooks.
     *
     * @param inst Dynamic instruction pointer
     * @param miss Whether the branch was mispredicted
     */
    void commitBranch(const DynInstPtr &inst, bool miss);


    void commitPredWrongSource(
        const FetchTarget &entry, const BranchInfo &actualBranch,
        bool actuallyTaken);

    /**
     * @brief Record FTQ instruction retirement and notify the profiler
     *
     * @param inst Dynamic instruction pointer of the committed instruction
     */
    void notifyInstCommit(const DynInstPtr &inst);

    /**
     * @brief Dump statistics on program exit
     *
     * This method dumps various predictor statistics to output files when
     * the simulation ends. It tracks mispredictions by branch type,
     * phase information, and other metrics.
     */
    void dumpStats();

};

}  // namespace btb_pred
}  // namespace branch_prediction
}  // namespace gem5

#endif  // __CPU_PRED_BTB_DECOUPLED_BPRED_HH__
