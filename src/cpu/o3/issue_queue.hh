#ifndef __CPU_O3_ISSUE_QUEUE_HH__
#define __CPU_O3_ISSUE_QUEUE_HH__

#include <bitset>
#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <queue>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <boost/compute/detail/lru_cache.hpp>
#include <boost/dynamic_bitset/dynamic_bitset.hpp>
#include <boost/heap/priority_queue.hpp>

#include "base/statistics.hh"
#include "base/stats/group.hh"
#include "config/gem5_enable_matrix.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/divider_output.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/fp_wakeup.hh"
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
    bool independentDivSibling = false;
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
    const int replayQsize = 32;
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
        // Use the immutable reservation generation on managed ports and
        // the FP attempt elsewhere. The time buffer clears each new slot.
        uint64_t attempts[8];
        std::bitset<8> divReservations;
        std::bitset<8> divSiblings;
        void push(const DynInstPtr &inst, bool div_sibling);
        DynInstPtr pop(bool &div_sibling);
    };

    std::vector<DynInstPtr> skidBuffer;
    TimeBuffer<IssueStream> inflightIssues;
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
    struct DivPort
    {
        std::bitset<Num_OpClasses> divOps;
        DividerOutput output;
        DynInstPtr tokenInst;
        bool independentOfDivider(const DynInstPtr &inst) const;
        uint64_t nativeDataCycle = 0;
    };
    std::vector<std::optional<DivPort>> divPorts;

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

    std::queue<DynInstPtr> replayQ;  // only for mem
    std::queue<DynInstPtr> vectorLoadReadyQ;
    std::queue<bool> vectorLoadReadyQReplay;
    std::queue<DynInstPtr> vectorStoreReadyQ;
    std::queue<bool> vectorStoreReadyQReplay;
    std::vector<VectorSplitUnitState> vectorLoadSplitStates;
    std::vector<VectorSplitUnitState> vectorStoreSplitStates;
    std::queue<DynInstPtr> vectorDelayedReadyQ;
    std::queue<bool> vectorDelayedReadyQReplay;
    std::unordered_set<InstSeqNum> vectorReadyQSeqs;
    EventFunctionWrapper vectorReadyQEvent;

    CPU* cpu = nullptr;
    bool orderedDispatch = false;
    Scheduler* scheduler = nullptr;
    BaseSelector* selector = nullptr;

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

    struct DividerStats : public statistics::Group
    {
        explicit DividerStats(statistics::Group *parent);

        statistics::Scalar divTokenBusyCycles;
        statistics::Scalar divBusyReadySiblingCycles;
        statistics::Scalar divSiblingIssued;
        statistics::Scalar divTokenDenied;
        statistics::Scalar divOutputGrantConflict;
        statistics::Distribution divOutputDelayDist;
        statistics::Scalar divReservationRollback;
        statistics::Scalar divStaleCompletionDiscard;
    };
    std::unique_ptr<DividerStats> divStats;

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
    void wakeUpDependents(const DynInstPtr& inst, bool speculative,
                          bool update_reg_cache = true);
    void selectInst();
    void scheduleInst();
    void addIfReady(const DynInstPtr& inst);
    void cancel(const DynInstPtr& inst);
    void processVectorReadyQ();
    bool issueHasOlderInsts(const DynInstPtr& replay_inst) const;
    bool configureDecoupledPorts();
    bool selectionDeferred(const DynInstPtr &inst) const;
    void sampleDivIssueOpportunity(int port, const ReadyQue &ready);
    uint64_t siblingOutputCycle(const DynInstPtr &inst,
                                uint64_t selection_cycle) const;
    void reserveDivPort(const DynInstPtr &inst, int port);
    void releasePortReservation(DivPort &port, const DivResOwner &owner,
                                bool rollback);
    void registerDivOutputGrant(const DynInstPtr &inst,
                                uint64_t native_data_cycle);
    void processDivOutputGrants();
    void processDivOutputGrant(DivPort &port, uint64_t cycle);
    bool hasPendingDivGrants() const;
    bool isDivStateDrained() const;

  public:
    inline void clearBusy(uint32_t pi) { portBusy.at(pi) = 0; }
    bool isDecoupledPort(int pi) const
    {
        return pi >= 0 && pi < static_cast<int>(divPorts.size()) &&
               divPorts[pi].has_value();
    }
    bool isDecoupledDivOp(int pi, OpClass op) const
    {
        return isDecoupledPort(pi) && divPorts[pi]->divOps.test(op);
    }
    void releasePortReservation(const DynInstPtr &inst, bool rollback);
    void recordStaleCompletionDiscard();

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
        uint64_t divResGen;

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
    std::vector<std::vector<IssueQue*>> wakeMatrix;
    uint32_t combinedFus;

    std::vector<uint8_t> totalDispCounter;
    std::vector<std::vector<uint8_t*>> dispOpdist;

    struct FpPendingInst
    {
        DynInstPtr inst;
        uint64_t attempt;
        uint64_t divResGen;
    };
    std::vector<FpPendingInst> instsToFu;

    const bool enableFpSpecWakeup;
    const bool enableFpDivSqrtPipelining;
    std::vector<IssueQue*> decoupledIQs;
    uint64_t nextDivResGen = 0;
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

    struct NullStruct {};

    using RegCache = boost::compute::detail::lru_cache<int, NullStruct>;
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
    void wakeUpFromDivGrant(const DynInstPtr &inst, uint64_t grant_cycle);
    void wakeDivDependents(const DynInstPtr &inst, uint32_t cycles_to_bypass);
    bool isDecoupledDivInst(const DynInstPtr& inst) const;
    bool divTokenDecouplingEnabled() const { return !decoupledIQs.empty(); }
    bool hasPendingDivGrants() const;
    void registerDivOutputGrant(const DynInstPtr &inst,
                                uint64_t native_data_cycle);
    void processDivOutputGrants();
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
