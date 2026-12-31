#ifndef __CPU_O3_ISSUE_QUEUE_HH__
#define __CPU_O3_ISSUE_QUEUE_HH__

#include <array>
#include <cassert>
#include <cstdint>
#include <deque>
#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <queue>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <boost/dynamic_bitset/dynamic_bitset.hpp>
#include <boost/heap/priority_queue.hpp>

#include "base/statistics.hh"
#include "base/stats/group.hh"
#include "config/gem5_enable_matrix.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/fp_wakeup.hh"
#include "cpu/o3/limits.hh"
#include "cpu/o3/smt_sched.hh"
#include "cpu/reg_class.hh"
#include "cpu/timebuf.hh"
#include "enums/SMTQueuePolicy.hh"
#include "params/BaseSelector.hh"
#include "params/IssuePort.hh"
#include "params/IssueQue.hh"
#include "params/PAgeSelector.hh"
#include "params/Scheduler.hh"
#include "params/SpecWakeupChannel.hh"
#include "sim/eventq.hh"
#include "sim/sim_object.hh"

namespace gem5
{

class FUDesc;

namespace o3
{

class FUPool;
class CPU;
class IEW;
class Scheduler;
class MemDepUnit;

using ReadyQue = std::list<DynInstPtr>;
struct SelectedInst
{
    uint32_t first;
    DynInstPtr second;
    uint64_t attempt;
};
using SelectQue = std::vector<SelectedInst>;

/**
 *          insert into queue
 *                 |
 *                 V
 *         speculative schedule <-------+
 *                 |                    |
 *                 V                    |
 *      schedule (issueStage 0)   ------+
 *                 |                    |
 *                 V                    |
 *       delay (issueStage n)     wake or cancel
 *                 |                    |
 *                 V                    |
 *      issue success bypass datas      |
 *                 |                    |
 *                 V                    |
 *              execute ----------------+
 */

class IssuePort : public SimObject
{
  public:
    std::vector<int> rp;  // [typeid, portid]
    std::vector<FUDesc*> fu;
    std::bitset<Num_OpClasses> opbits;
    IssuePort(const IssuePortParams& params);
};

class BaseSelector : public SimObject
{
    Scheduler* scheduler = nullptr;
    IssueQue* iq = nullptr;
  protected:
    ReadyQue::iterator end;
  public:
    BaseSelector(const BaseSelectorParams& params) : SimObject(params) {}
    virtual void setparent(Scheduler* scheduler, IssueQue* iq) { this->scheduler = scheduler; this->iq = iq; }
    virtual void allocate(const DynInstPtr& inst) {}
    virtual void deallocate(const DynInstPtr& inst) {}
    void begin(ReadyQue* readyQ) { end = readyQ->end(); }
    virtual ReadyQue::iterator select(ReadyQue::iterator begin, int portid);
    virtual bool canSelect(const DynInstPtr& inst) const { return true; }
};

class PAgeSelector : public BaseSelector
{
    std::deque<int> freelist;
    SelectQue* iqselectQ = nullptr;
    int numInstperGroup = 0;
  public:
    PAgeSelector(const PAgeSelectorParams& params) : BaseSelector(params), numInstperGroup(params.piece) {}
    void setparent(Scheduler* scheduler, IssueQue* iq) override;
    void allocate(const DynInstPtr& inst) override;
    void deallocate(const DynInstPtr& inst) override;
    ReadyQue::iterator select(ReadyQue::iterator begin, int portid) override;
    bool canSelect(const DynInstPtr& inst) const override;
};

class IssueQue : public SimObject
{
    friend class Scheduler;
    friend class BaseSelector;
    friend class PAgeSelector;

    std::string _name;
    const int inports;
    const int outports;
    const int iqsize;
    const uint64_t replayQsize;
    const int scheduleToExecDelay;
    const bool deferNewEnqueueSelection;
    const std::string iqname;
    std::vector<std::bitset<Num_OpClasses>> portFuDescs;
    std::vector<FUDesc*> fuDescs;
    std::vector<bool> opPipelined;
    int IQID = -1;

    int numLoadPipe = 0;
    int numStorePipe = 0;
    int loadPipeId = -1;

    enum class VectorSplitKind
    {
        Load,
        Store
    };

    const unsigned vectorSplitUnits;
    unsigned nextVectorLoadSplitUnit = 0;
    unsigned nextVectorStoreSplitUnit = 0;

    struct select_policy
    {
        bool operator()(const DynInstPtr& a, const DynInstPtr& b) const;
    };

    struct IssueStream
    {
        int size;
        DynInstPtr insts[8];
        uint64_t attempts[8];
        void push(const DynInstPtr& inst);
        DynInstPtr pop();
    };

    std::vector<DynInstPtr> skidBuffer;
    TimeBuffer<IssueStream> inflightIssues;
    unsigned issueTicksRemaining = 0;
    TimeBuffer<IssueStream>::wire toIssue;
    TimeBuffer<IssueStream>::wire toFu;

    std::list<DynInstPtr> instList;
    uint64_t instNumInsert = 0;
    // Bounded by this IQ's enqueue bandwidth; cleared before dispatch each tick.
    std::vector<InstSeqNum> enqueuedThisCycle;

    std::vector<uint8_t*> instNumClassify;
    uint64_t instNum = 0;

    // issueport : regfileport : priority
    std::vector<std::vector<std::pair<int, int>>> intRdRfTPI;
    std::vector<std::vector<std::pair<int, int>>> fpRdRfTPI;
#if GEM5_ENABLE_MATRIX
    std::vector<std::vector<std::pair<int, int>>> rMiscRdRfTPI;
#endif

    std::vector<std::vector<std::pair<int, int>>> intWrRfTPI;
#if GEM5_ENABLE_MATRIX
    std::vector<std::vector<std::pair<int, int>>> rMiscWrRfTPI;
#endif

    std::vector<int64_t> portBusy;

    // TX dynamic port optimization control
    bool enableMainRdpOpt = false;

    // opclass mapping to pipeid
    std::vector<ReadyQue*> readyQclassify;
    // s0: wakeup inst, add ready inst to readyInstsQue
    std::vector<ReadyQue*> readyQs;
    // s1: schedule readyInsts
    SelectQue selectQ;

    // srcIdx : inst
    std::vector<std::vector<std::pair<uint8_t, DynInstPtr>>> subDepGraph;

    struct VectorSplitUnitState
    {
        std::queue<DynInstPtr> splitQ;
        std::queue<Tick> splitQReleaseTicks;
        std::queue<bool> splitQReplay;
        std::unordered_set<InstSeqNum> blockingSeqs;

        bool blocked() const { return !blockingSeqs.empty(); }
    };

    // Per-IQ load/store replay queue (LRQ). FIFO order is retained unless the
    // opt-in load-fanout LRQ priority path is enabled.
    std::deque<DynInstPtr> replayQ;
    std::queue<DynInstPtr> vectorLoadReadyQ;
    std::queue<bool> vectorLoadReadyQReplay;
    std::queue<DynInstPtr> vectorStoreReadyQ;
    std::queue<bool> vectorStoreReadyQReplay;
    std::vector<VectorSplitUnitState> vectorLoadSplitStates;
    std::vector<VectorSplitUnitState> vectorStoreSplitStates;
    std::queue<DynInstPtr> vectorDelayedReadyQ;
    std::queue<bool> vectorDelayedReadyQReplay;
    std::unordered_set<InstSeqNum> vectorReadyQSeqs;
    // Cleared only after observing all vector queues empty.
    bool vectorWorkPending = false;
    EventFunctionWrapper vectorReadyQEvent;

    CPU* cpu = nullptr;
    bool orderedDispatch = false;
    Scheduler* scheduler = nullptr;
    BaseSelector* selector = nullptr;
    bool loadFanoutEnabled = false;
    bool loadFanoutIqPriorityEnabled = false;
    bool loadFanoutLrqPriorityEnabled = false;

    // iq per-thread occupancy counter, used for fetch-side feedback stats
    InstsCounter* instsCounter = nullptr;

    // SMT IQ partitioning
    SMTQueuePolicy smtIQPolicy = SMTQueuePolicy::Dynamic;
    int smtIQWatermark = 0;
    int numThreads = 1;
    uint32_t threadEntries[MaxThreads] = {};

    struct IssueQueStats : public statistics::Group
    {
        IssueQueStats(statistics::Group* parent, IssueQue* que, std::string name);
        statistics::Scalar retryMem;
        statistics::Scalar canceledInst;
        statistics::Scalar loadmiss;
        statistics::Scalar arbFailed;
        statistics::Scalar tagRefillBlock;
        statistics::Scalar issueOccupy;
        /** Late load-cancel recoveries found during issue selection. */
        statistics::Scalar lateLoadCancel;
        statistics::Vector insertDist;
        statistics::Vector issueDist;
        statistics::Vector portissued;
        statistics::Vector portBusy;
        statistics::Average avgInsts;
        statistics::Vector instsNum;
    }* iqstats = nullptr;

    void replay(const DynInstPtr& inst);
    void addToFu(const DynInstPtr& inst);
    bool checkScoreboard(const DynInstPtr& inst);
    bool isVectorNonContinuousMemInst(const DynInstPtr& inst) const;
    VectorSplitKind vectorSplitKind(const DynInstPtr& inst) const;
    const char* vectorSplitKindName(VectorSplitKind kind) const;
    bool isBlockingVectorSplitInst(const DynInstPtr& inst) const;
    std::vector<VectorSplitUnitState>& vectorSplitStatesFor(VectorSplitKind kind);
    const std::vector<VectorSplitUnitState>& vectorSplitStatesFor(VectorSplitKind kind) const;
    unsigned& nextVectorSplitUnitFor(VectorSplitKind kind);
    bool hasAvailableVectorSplitUnit(VectorSplitKind kind) const;
    int selectVectorSplitUnit(VectorSplitKind kind);
    Tick nextVectorSplitReleaseTick(VectorSplitKind kind) const;
    Tick nextVectorSplitReleaseTick() const;
    void eraseVectorSplitBlocker(InstSeqNum seq_num);
    void enqueueVectorMemDelay(const DynInstPtr& inst, bool replay);
    void tryStartVectorMemSplit(VectorSplitKind kind);
    void tryStartVectorMemSplit();
    void releaseVectorSplitUnits(VectorSplitKind kind);
    void scheduleVectorReadyQEvent();
    void releaseVectorDelayedReadyQ();
    void issueToFu();
    bool portAvailable(const DynInstPtr& inst, int pi);
    void selectReadyInst(ReadyQue* readyQ, ReadyQue::iterator it, int pi);
    void wakeUpDependents(const DynInstPtr& inst, bool speculative,
                          bool update_reg_cache = true);
    void selectInst();
    void scheduleInst();
    void addIfReady(const DynInstPtr& inst);
    void cancel(const DynInstPtr& inst);
    void processVectorReadyQ();
    bool issueHasOlderInsts(const DynInstPtr& replay_inst) const;

  public:
    inline void clearBusy(uint32_t pi) { portBusy.at(pi) = 0; }

    IssueQue(const IssueQueParams& params);
    void setIQID(int id) { IQID = id; }
    void setCPU(CPU* cpu);
    void setMainRdpOpt(bool enable) { enableMainRdpOpt = enable; }
    void resetDepGraph(int numPhysRegs);

    InstsCounter* getInstsCounter() const {return instsCounter; }

    void incInIQInstsCounter(ThreadID tid);
    void decInIQInstsCounter(ThreadID tid);
    bool hasInstsCounter() const { return instsCounter != nullptr; }

    void tick();
    bool ready(ThreadID tid);
    int emptyEntries() const { return iqsize - instNum; }
    void insert(const DynInstPtr& inst);
    void insertNonSpec(const DynInstPtr& inst);

    void markMemDepDone(const DynInstPtr& inst);
    /** move the mem inst to readyQ, and try it again. */
    void retryMem(const DynInstPtr& inst);

    bool idle();

    void doCommit(const InstSeqNum inst, ThreadID tid);
    void doSquash(SquashInfo squashInfo);

    bool hasReadyVectorInst() const { return !vectorDelayedReadyQ.empty(); }
    DynInstPtr popReadyVectorInst();

    int getIssueStages() { return scheduleToExecDelay; }
    int getId() { return IQID; }
    int getLoadPipeId() const { return loadPipeId; }
    // return IQ's name
    std::string getName() { return iqname; }
    // return gem5 simobject's name
    std::string name() const override { return _name; }
};

class SpecWakeupChannel : public SimObject
{
  public:
    std::vector<std::string> srcIQs;
    std::vector<std::string> dstIQs;
    SpecWakeupChannel(const SpecWakeupChannelParams& params)
        : SimObject(params), srcIQs(params.srcs), dstIQs(params.dsts)
    {
    }
};

class Scheduler : public SimObject
{
    friend class IssueQue;

  public:
    enum class LoadFanoutPriority : uint8_t
    {
        IQ = 1u << 0,
        LRQ = 1u << 1,
        Bank = 1u << 2,
    };

  private:
    class SpecWakeupCompletion;
    // structured as <instruction seqNum -> [pending speculate wakeup events]>
    using PendingWakeEventsType = std::unordered_map<uint64_t, std::unordered_set<SpecWakeupCompletion*>>;
    class SpecWakeupCompletion : public Event
    {
      public:
        DynInstPtr inst;
        PendingWakeEventsType* owner;
        IssueQue* to_issue_queue = nullptr;
        uint64_t attempt;

        SpecWakeupCompletion(const DynInstPtr& inst, IssueQue* to, PendingWakeEventsType* owner);
        void process() override;
        const char* description() const override;
    };

    CPU* cpu;
    IEW* iew = nullptr;
    MemDepUnit* memDepUnit;
    LSQ* lsq;
    const int intel_fewops = 4;
    bool old_disp = false;
    const int intRegfileBanks;

    /** Load/store pipe counts derived from scheduler issue ports. */
    unsigned loadPipeCount = 0;
    unsigned storePipeCount = 0;

    struct SchedulerStats : public statistics::Group
    {
        SchedulerStats(statistics::Group* parent);
        statistics::Scalar fpM2Hits;
        statistics::Scalar fpM4Hits;
        statistics::Scalar fpM4ArbFailed;
        statistics::Scalar fpConfirmFailed;
        statistics::Scalar fpRetries;
        statistics::Scalar fpOutputConflicts;
        statistics::Scalar fpStatePeak;
        statistics::Scalar exec_stall_cycle;
        statistics::Scalar memstall_any_load;
        statistics::Scalar memstall_any_store;
        statistics::Scalar memstall_l1miss;
        statistics::Scalar memstall_l2miss;
        statistics::Scalar memstall_l3miss;
        statistics::Scalar lldpWakeups;
        statistics::Scalar lldpChains;
        statistics::Scalar lldpSingleSrcImmediateArithmetic;
        statistics::Scalar lldpDualSrcRegisterArithmetic;
        statistics::Distribution lldpChainLengths;
        statistics::Vector lldpArithmeticTypes;
        statistics::Scalar loadFanoutLastSourceWakeups;
        statistics::Scalar loadFanoutReplayDedup;
        statistics::Scalar loadFanoutCanceledConsumers;
        statistics::Scalar loadFanoutCommittedLoads;
        statistics::Scalar loadFanoutUniqueConsumers;
        statistics::Scalar loadFanoutSpeculativeConsumers;
        statistics::Scalar loadFanoutCommittedHigh;
        statistics::Scalar loadFanoutPredictions;
        statistics::Scalar loadFanoutPredictedHigh;
        statistics::Scalar loadFanoutPredictionHits;
        statistics::Scalar loadFanoutTrueHighPredicted;
        statistics::Scalar loadFanoutFalseHighPredicted;
        statistics::Scalar loadFanoutTableUpdates;
        statistics::Scalar loadFanoutRobFallbackCycles;
        statistics::Scalar loadFanoutAgeFallbackEvents;
        statistics::Scalar loadFanoutIqPrioritySelects;
        statistics::Scalar loadFanoutLrqPrioritySelects;
        statistics::Scalar loadFanoutLsqReplayPrioritySelects;
        statistics::Scalar loadFanoutBankPriorityCycles;
        statistics::Scalar loadFanoutBankPrioritySends;
        statistics::Distribution loadFanoutCommittedHistogram;
    } stats;

    struct disp_policy
    {
        OpClass disp_op;
        disp_policy(OpClass op) : disp_op(op) {}
        bool operator()(IssueQue* a, IssueQue* b) const;
    };
    using IQGroup = std::vector<IssueQue*>;

    std::vector<uint32_t> opExecTimeTable;
    std::vector<bool> opPipelined;
    std::vector<std::vector<IQGroup>> dispTable;
    std::vector<IssueQue*> issueQues;
    IQGroup storeDataFirst;
    std::vector<std::vector<IssueQue*>> wakeMatrix;
    uint32_t combinedFus;

    std::vector<uint8_t> totalDispCounter;
    std::vector<std::vector<uint8_t*>> dispOpdist;

    struct FpPendingInst
    {
        DynInstPtr inst;
        uint64_t attempt;
    };
    std::vector<FpPendingInst> instsToFu;

    struct LoadFanoutRecord
    {
        struct Consumer
        {
            InstSeqNum seqNum = 0;
            bool speculative = false;
        };
        ThreadID tid = 0;
        std::vector<Consumer> consumers;
        uint64_t tableIndex = 0;
        uint8_t counterSnapshot = 0;
        uint64_t speculativeConsumers = 0;
        bool predictionValid = false;
        bool predictedHigh = false;
    };
    std::unordered_map<InstSeqNum, LoadFanoutRecord> loadFanoutRecords;

    const bool enableFpSpecWakeup;
    const bool enableFpDivSqrtPipelining;
    const bool enableLoadFanoutStats;
    const bool enableLoadFanoutPredictor;
    const uint64_t loadFanoutPriorityMask;
    const uint64_t loadFanoutTrainThreshold;
    const uint64_t loadFanoutPredictThreshold;
    const uint64_t loadFanoutRobStallCycles;
    const uint64_t loadFanoutAgeLimitCycles;
    std::vector<uint8_t> loadFanoutTable;
    std::array<uint64_t, MaxThreads> loadFanoutRobStallCount{};
    std::array<bool, MaxThreads> loadFanoutRobFallback{};
    unsigned numThreads = 1;
    FpWakeupState fpWakeState;
    struct FpRecord
    {
        DynInstPtr inst;
        uint64_t attempt = 0;
        bool canceled = false;
        FpWakeupState::Token output;
        std::vector<FpWakeupState::Binding> sources;
    };
    struct FpWakeEvent
    {
        DynInstPtr inst;
        FpWakeupState::Token token;
        FpWakePath path;
    };
    std::unordered_map<InstSeqNum, FpRecord> fpRecords;
    std::unordered_map<RegIndex, FpWakeupState::Token> fpRegisters;
    std::multimap<Tick, FpWakeEvent> fpWakeDue;
    struct FpDataCheck
    {
        FpWakeupState::Binding binding;
        FpWakeIdentity consumer;
    };
    std::multimap<Tick, FpDataCheck> fpDataDue;

    FpWakeIdentity fpIdentity(const DynInstPtr& inst) const;
    bool fpProducer(const DynInstPtr& inst) const;
    bool fpConsumer(const DynInstPtr& inst, unsigned source) const;
    bool fpAddend(const DynInstPtr& inst, unsigned source) const;
    FpRecord& fpRecord(const DynInstPtr& inst);
    void fpSelected(const DynInstPtr& inst, unsigned port);
    void fpPublished(const DynInstPtr& inst);
    void fpProcessWakes();
    void fpBroadcast(const FpWakeEvent& event);
    bool fpAdmission(const DynInstPtr& inst);
    bool fpBound(const DynInstPtr& inst, unsigned source) const;
    bool fpCancel(const DynInstPtr& inst, bool recovering = false);
    void fpArbitrationFailed(const DynInstPtr& inst);
    void fpForget(const DynInstPtr& inst);
    void fpInsert(const DynInstPtr& inst);
    uint32_t getOutputDistance(const DynInstPtr& inst);


    std::vector<bool> earlyScoreboard;
    std::vector<bool> bypassScoreboard;
    std::vector<bool> scoreboard;

    // typePortId : [inst : priority]
    using OccupancyType = std::vector<std::pair<DynInstPtr, int>>;
    std::vector<OccupancyType> rdRfPortOccupancy;
    // typePortId : [inst : priority : time]
    std::vector<std::tuple<DynInstPtr, int, uint32_t>> wrRfPortOccupancy;

    /**
     * The scheduler only caches membership and recency. Physical register
     * indices are dense, so each register can point directly to its LRU node.
     * A repeated producer broadcast does not refresh the register. Only an
     * actual read promotes a resident entry.
     */
    class RegCache
    {
      private:
        const unsigned capacity;
        std::list<unsigned> order;
        std::vector<std::list<unsigned>::iterator> positions;

      public:
        explicit RegCache(unsigned entries) : capacity(entries)
        {
            assert(capacity > 0);
        }

        // The iterators, including end(), belong to this instance.
        RegCache(const RegCache &) = delete;
        RegCache &operator=(const RegCache &) = delete;

        void
        init(unsigned num_regs)
        {
            assert(order.empty());
            positions.assign(num_regs, order.end());
        }

        bool
        contains(unsigned reg) const
        {
            return reg < positions.size() && positions[reg] != order.end();
        }

        void
        insert(unsigned reg)
        {
            assert(reg < positions.size());
            if (contains(reg))
                return;

            if (order.size() == capacity) {
                // Reuse the evicted node once the cache is full.
                positions[order.back()] = order.end();
                order.back() = reg;
                order.splice(order.begin(), order, std::prev(order.end()));
            } else {
                order.push_front(reg);
            }
            positions[reg] = order.begin();
        }

        void
        touch(unsigned reg)
        {
            assert(contains(reg));
            order.splice(order.begin(), order, positions[reg]);
        }
    };
    static constexpr unsigned RegCacheEntries = 28;

    // Legacy SMT shares one cache. Strict SpMT statically splits its total
    // capacity between the two threads.
    RegCache regCache{RegCacheEntries};
    RegCache spmtRegCache0{RegCacheEntries / 2};
    RegCache spmtRegCache1{RegCacheEntries / 2};
    bool enableSpMT = false;
    unsigned spmtIntRegsPerThread = 0;

    RegCache &regCacheFor(ThreadID tid);
    void insertRegCache(const DynInstPtr& inst, PhysRegIdPtr reg);
    bool containsRegCache(const DynInstPtr& inst, PhysRegIdPtr reg);
    bool accessRegCache(const DynInstPtr& inst, PhysRegIdPtr reg);

    // used for searching dependency chain
    std::stack<DynInstPtr> dfs;

    std::vector<int> dispSeqVec;

    // SMT IQ policy forwarded to each IssueQue in setCPU().
    SMTQueuePolicy smtIQPolicy = SMTQueuePolicy::Dynamic;

    // should call at issue first/last cycle,
    void specWakeUpDependents(const DynInstPtr& inst, IssueQue* from_issue_queue);
    bool ready(OpClass op, ThreadID tid, int disp_seq);
    bool isLoadFanoutEligible(const DynInstPtr& inst) const;
    void snapshotLoadFanoutPrediction(const DynInstPtr& inst);
    void recordLoadFanoutWakeup(const DynInstPtr& producer,
                                const DynInstPtr& consumer,
                                bool speculative);
    void cancelLoadFanoutConsumer(const DynInstPtr& producer,
                                  InstSeqNum consumerSeq);
    void trainLoadFanout(const DynInstPtr& inst);
    void discardLoadFanoutState(ThreadID tid, InstSeqNum squashSeqNum);
    void updateLoadFanoutRobState();

  public:
    PendingWakeEventsType specWakeEvents;

    bool fpSpecWakeupEnabled() const { return enableFpSpecWakeup; }
    bool fpAttemptCurrent(const DynInstPtr& inst, uint64_t attempt) const;
    void fpAtFU(const DynInstPtr& inst);
    bool fpNeedsDeferredRead(const DynInstPtr& inst) const;
    bool fpExecutionReady(const DynInstPtr& inst);
    void fpCheckDeadlines();
    void fpComplete(const DynInstPtr& inst);

    Scheduler(const SchedulerParams& params);
    unsigned getLoadPipeCount() const { return loadPipeCount; }
    unsigned getStorePipeCount() const { return storePipeCount; }
    void setCPU(CPU* cpu, LSQ* lsq, IEW* iew);
    void resetDepGraph(uint64_t numPhysRegs);
    void setAllScoreBoard(PhysRegIdPtr reg);
    void setMemDepUnit(MemDepUnit* memDepUnit) { this->memDepUnit = memDepUnit; }
    void setMainRdpOpt(bool enable);

    bool loadFanoutInstrumentationEnabled() const
    {
        return enableLoadFanoutStats || enableLoadFanoutPredictor;
    }
    bool loadFanoutPriorityConfigured(LoadFanoutPriority kind) const;
    bool loadFanoutPriorityActive(const DynInstPtr& inst,
                                  LoadFanoutPriority kind) const;
    bool loadFanoutRobFallbackActive(const DynInstPtr& inst) const;
    bool loadFanoutAgeFallback(const DynInstPtr& inst) const;
    void trainLoadFanoutAtCommit(const DynInstPtr& inst);
    void noteLoadFanoutPrioritySelect(LoadFanoutPriority kind);
    void noteLoadFanoutLsqReplayPrioritySelect();
    void noteLoadFanoutAgeFallback();
    void noteLoadFanoutBankPriorityCycle();
    void noteLoadFanoutBankPrioritySend();

    void tick();
    void issueAndSelect();
    void lookahead(std::deque<DynInstPtr>& insts);
    bool ready(const DynInstPtr& inst, int disp_seq);
    std::pair<int, uint8_t> dispatchBlock(const DynInstPtr& inst, int disp_seq);
    DynInstPtr getInstByDstReg(RegIndex flatIdx, ThreadID tid,
                               InstSeqNum consumerSeqNum);

    void addProducer(const DynInstPtr& inst);
    // return true if insert successful
    void insert(const DynInstPtr& inst, int disp_seq);
    void insertNonSpec(const DynInstPtr& inst);
    void addToFU(const DynInstPtr& inst);
    DynInstPtr getInstToFU();

    void useRfRdPort(const DynInstPtr& inst, const PhysRegIdPtr& regid, int typePortId, int pri);
    void useRfWrPort(const DynInstPtr& inst, const PhysRegIdPtr& regid, int typePortId, int pri);

    void specWakeUpFromVP(const DynInstPtr& inst);
    void specWakeUpFromLoadPipe(const DynInstPtr& inst);
    // Notify divider dependents up to two cycles before native result availability.
    void specWakeUpFromDiv(const DynInstPtr& inst, uint32_t latency);
    bool loadCancel(const DynInstPtr& inst);

    void writebackWakeup(const DynInstPtr& inst);
    void bypassWriteback(const DynInstPtr& inst);

    uint32_t getOpLatency(const DynInstPtr& inst);
    uint32_t getCorrectedOpLat(const DynInstPtr& inst);
    bool hasReadyInsts();
    bool isDrained();
    void doCommit(const InstSeqNum seqNum, ThreadID tid);
    void doSquash(SquashInfo squashInfo);
    uint32_t getIQInsts();
    uint32_t getIQInsts(ThreadID tid);

    SchedulerStats& getStats() { return stats; }
};


}  // namespace o3
}  // namespace gem5

#endif  //__CPU_O3_INST_QUEUE_HH__
