/*
 * Copyright (c) 2010-2012, 2014, 2019 ARM Limited
 * All rights reserved
 *
 * The license below extends only to copyright in the software and shall
 * not be construed as granting a license to any other intellectual
 * property including but not limited to intellectual property relating
 * to a hardware implementation of the functionality of the software
 * licensed hereunder.  You may use the software subject to the license
 * terms below provided that you ensure that this notice is replicated
 * unmodified and in its entirety in all distributions of the software,
 * modified or unmodified, in source code or in binary form.
 *
 * Copyright (c) 2004-2006 The Regents of The University of Michigan
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef __CPU_O3_IEW_HH__
#define __CPU_O3_IEW_HH__

#include <array>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <queue>
#include <set>
#include <tuple>
#include <vector>

#include <boost/circular_buffer.hpp>

#include "base/statistics.hh"
#include "config/gem5_enable_matrix.hh"
#include "cpu/o3/comm.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/inst_queue.hh"
#include "cpu/o3/limits.hh"
#include "cpu/o3/lsq.hh"

#if GEM5_ENABLE_MATRIX
#include "cpu/o3/mls_unit.hh"

#endif
#include "cpu/o3/rob.hh"
#include "cpu/o3/scoreboard.hh"
#include "cpu/timebuf.hh"
#include "cpu/valuepred/valuepred_unit.hh"
#include "debug/IEW.hh"
#include "sim/eventq.hh"
#include "sim/probe/probe.hh"

namespace gem5
{

struct BaseO3CPUParams;

namespace o3
{

class FUPool;
class Scheduler;

/**
 * IEW handles both single threaded and SMT IEW
 * (issue/execute/writeback).  It handles the dispatching of
 * instructions to the LSQ/IQ as part of the issue stage, and has the
 * IQ try to issue instructions each cycle. The execute latency is
 * actually tied into the issue latency to allow the IQ to be able to
 * do back-to-back scheduling without having to speculatively schedule
 * instructions. This happens by having the IQ have access to the
 * functional units, and the IQ gets the execution latencies from the
 * FUs when it issues instructions. Instructions reach the execute
 * stage on the last cycle of their execution, which is when the IQ
 * knows to wake up any dependent instructions, allowing back to back
 * scheduling. The execute portion of IEW separates memory
 * instructions from non-memory instructions, either telling the LSQ
 * to execute the instruction, or executing the instruction directly.
 * The writeback portion of IEW completes the instructions by waking
 * up any dependents, and marking the register ready on the
 * scoreboard.
 */
class IEW
{
  public:
    /** Overall IEW stage status. Used to determine if the CPU can
     * deschedule itself due to a lack of activity.
     */
    enum Status
    {
        Active,
        Inactive
    };

    /** Status for Issue, Execute, and Writeback stages. */
    enum StageStatus
    {
        Running,
        Blocked,
        Idle,
        StartSquash,
        Squashing,
        Unblocking
    };

    enum StallEvent
    {
        CacheMiss=0,
        Translation,
        ROBWalk,
        IQFull,
        LSQFull,
        DispBWFull,
        StallEventCount
    };

    enum DQType
    {
        IntDQ,
        FVDQ,
        MemDQ,
        NumDQ
    };

  private:

    /** The dispatch queue capacity */
    std::vector<uint32_t> dqSize;

    /** Overall stage status. */
    Status _status;
    /** Execute status. */
    StageStatus exeStatus;
    /** Writeback status. */
    StageStatus wbStatus;

    // The pending barrier belongs to a dynamic instruction, even on retry.
    std::array<std::optional<InstSeqNum>, MaxThreads> serializeAfter{};

    /** Probe points. */
    ProbePointArg<DynInstPtr> *ppMispredict;
    ProbePointArg<DynInstPtr> *ppDispatch;
    /** To probe when instruction execution begins. */
    ProbePointArg<DynInstPtr> *ppExecute;
    /** To probe when instruction execution is complete. */
    ProbePointArg<DynInstPtr> *ppToCommit;

    StallSignals* stallSig;

  public:
    /** Constructs a IEW with the given parameters. */
    IEW(CPU *_cpu, const BaseO3CPUParams &params);

    /** Returns the name of the IEW stage. */
    std::string name() const;

    /** Registers probes. */
    void regProbePoints();

    /** Initializes stage; sends back the number of free IQ and LSQ entries. */
    void startupStage();

    /** Clear all thread-specific states */
    void clearStates(ThreadID tid);

    /** Sets main time buffer used for backwards communication. */
    void setTimeBuffer(TimeBuffer<TimeStruct> *tb_ptr);

    /** Sets time buffer for getting instructions coming from rename. */
    void setRenameQueue(TimeBuffer<RenameStruct> *rq_ptr);

    /** Sets time buffer to pass on instructions to commit. */
    void setIEWQueue(TimeBuffer<IEWStruct> *iq_ptr);

    /** Sets pointer to list of active threads. */
    void setActiveThreads(std::list<ThreadID> *at_ptr);

    /** Sets pointer to the scoreboard. */
    void setScoreboard(Scoreboard *sb_ptr);

    /** Wakeup depandents of value predicted load inst. */
    void lvpWakeDependents(const DynInstPtr &inst);

    /** Perform sanity checks after a drain. */
    void drainSanityCheck() const;

    /** Has the stage drained? */
    bool isDrained() const;

    /** Takes over from another CPU's thread. */
    void takeOverFrom();

    /** Squashes instructions in IEW for a specific thread. */
    void squash(ThreadID tid);

    /** Wakes all dependents of a completed instruction. */
    void wakeDependents(const DynInstPtr &inst);

    /** Tells memory dependence unit that a memory instruction needs to be
     * rescheduled. It will re-execute once replayMemInst() is called.
     */
    void rescheduleMemInst(const DynInstPtr &inst);

    /** Re-executes all rescheduled memory instructions. */
    void replayMemInst(const DynInstPtr &inst);

    /** Moves memory instruction onto the list of cache blocked instructions */
    void blockMemInst(const DynInstPtr &inst);

    /** Moves load instruction onto the Set of cache missed instructions */
    void cacheMissLdReplay(const DynInstPtr &inst);

    /** Notifies that the cache has become unblocked */
    void cacheUnblocked();

    /** Inst is ready to finish (The last cycle in FU) */
    void readyToFinish(const DynInstPtr &inst);

    /** Updates overall IEW status based on all of the stages' statuses. */
    void updateActivate();

    /** Resets entries of the IQ and the LSQ. */
    void resetEntries();

    /** Tells the CPU to wakeup if it has descheduled itself due to no
     * activity. Used mainly by the LdWritebackEvent.
     */
    void wakeCPU();

    /** Reports to the CPU that there is activity this cycle. */
    void activityThisCycle();

    /** Tells CPU that the IEW stage is active and running. */
    void activateStage();

    /** Tells CPU that the IEW stage is inactive and idle. */
    void deactivateStage();

    /** Returns if the LSQ has any stores to writeback. */
    bool hasStoresToWB() { return ldstQueue.hasStoresToWB(); }

    /** Returns if the LSQ has any stores to writeback. */
    bool hasStoresToWB(ThreadID tid) { return ldstQueue.hasStoresToWB(tid); }

    /** Just set the relevant flag in lsq and at the appropriate
     * time, lsq will attempt to write the data in the store buffer
     * back to the cache. returns true if there is no data in either
     * the store queue or the store buffer to write back to.
     */
    bool flushStores(ThreadID tid) { return ldstQueue.flushStores(tid); }
    bool flushStores(ThreadID tid, InstSeqNum seq_num)
    {
        return ldstQueue.flushStores(tid, seq_num);
    }

    /** Check if we need to squash after a load/store/branch is executed. */
    void SquashCheckAfterExe(DynInstPtr inst);

    /** notify the mem_dep_unit */
    void notifyExecuted(const DynInstPtr &inst) { instQueue.notifyExecuted(inst); }

    /**
     * Defers a memory instruction when its DTB translation incurs a hw
     * page table walk.
     */
    void deferMemInst(const DynInstPtr &deferred_inst) { instQueue.deferMemInst(deferred_inst); }

    /** Check misprediction  */
    void checkMisprediction(const DynInstPtr &inst);

    // hardware transactional memory
    // For debugging purposes, it is useful to keep track of the most recent
    // htmUid that has been committed (architecturally, not transactionally)
    // to ensure that the core and the memory subsystem are observing
    // correct ordering constraints.
    void setLastRetiredHtmUid(ThreadID tid, uint64_t htmUid)
    {
        ldstQueue.setLastRetiredHtmUid(tid, htmUid);
    }

    // if load tlb miss or cache miss
    void loadCancel(const DynInstPtr &inst);

    void stlfFailLdReplay(const DynInstPtr &inst, const InstSeqNum &store_seq_num);

    void mdpAddrReplayRegister(const DynInstPtr &inst,
                               const std::vector<InstSeqNum> &store_seq_nums);
    void mdpAddrReplayRegisterStrict(const DynInstPtr &inst,
                                     size_t required_store_completed_idx);
    void mdpAddrReplayPipeDone(const DynInstPtr &inst);
    void mdpAddrReplayUpdateStoreCompletedIdx(ThreadID tid,
                                              size_t store_completed_idx);

    uint32_t getIQInsts();

    void setStallSignals(StallSignals* stall_signals) { stallSig = stall_signals; }

  private:
    /** Sends commit proper information for a squash due to a branch
     * mispredict.
     */
    void squashDueToBranch(const DynInstPtr &inst, ThreadID tid);

    /** Sends commit proper information for a squash due to a memory order
     * violation.
     */
    void squashDueToMemOrder(const DynInstPtr &inst, ThreadID tid);

    /** Sends commit proper information for a squash due to a value
     * mispredict.
     */
    void squashDueToValuePrediction(const DynInstPtr &inst, ThreadID tid);

    bool canInsertLDSTQue(ThreadID tid);

    /** Dispatches instructions to IQ and LSQ. */
    void dispatchInsts();
    void setDispatchAgeCtr(const DynInstPtr& inst, int dispatch_pos);

    unsigned dispatchInstFromRename(ThreadID tid, unsigned max_insts,
                                    unsigned dispatch_offset);

    /** dispatchQueue is the buffer between rename and iq
     *  first, dispatch the inst from DispatchQueue to IQ
     *  second, receive new inst from rename, store it to DQ
     */
    void dispatchInstFromDispQue();
    unsigned classifyInstToDispQue(ThreadID tid, unsigned max_insts,
                                   unsigned dispatch_offset);

    /** Executes instructions. In the case of memory operations, it informs the
     * LSQ to execute the instructions. Also handles any redirects that occur
     * due to the executed instructions.
     */
    void executeInsts();

    /** Writebacks instructions. In our model, the instruction's execute()
     * function atomically reads registers, executes, and writes registers.
     * Thus this writeback only wakes up dependent instructions, and informs
     * the scoreboard of registers becoming ready.
     */
    void writebackInsts();

    /** Returns true for vector memory operations covered by completion delay. */
    bool isVectorMemCompletionDelayInst(const DynInstPtr &inst) const;

    /** Returns whether a completed instruction should wait before writeback. */
    bool shouldDelayVectorMemCompletion(const DynInstPtr &inst) const;

    /** Queues a completed vector memory instruction for delayed writeback. */
    void enqueueVectorMemCompletionDelay(const DynInstPtr &inst);

    /** Releases vector memory completions whose delay has elapsed. */
    void processDelayedVectorMemCompletions();

    /** Original readyToFinish body after optional completion delay filtering. */
    void enqueueWritebackNow(const DynInstPtr &inst);

    /** Removes delayed vector memory completions squashed for one thread. */
    void squashDelayedVectorMemCompletions(ThreadID tid);

    bool checkSerialize(const DynInstPtr& inst);

    /** Processes inputs and changes state accordingly. */
    void checkSquash();

    /** Sorts instructions coming from rename into lists separated by thread. */
    void moveInstsToBuffer();

    /** Returns whether a thread has pending or in-flight IEW work. */
    bool threadHasStageWork(ThreadID tid);

    /** Marks that IEW observed real work for the thread this cycle. */
    void recordThreadWork(ThreadID tid);

    /** Marks that IEW observed squashing for the thread this cycle. */
    void recordThreadSquash(ThreadID tid);

  public:
    /** Ticks IEW stage, causing Dispatch, the IQ, the LSQ, Execute, and
     * Writeback to run for one cycle.
     */
    void tick();

  private:
    /** Updates execution stats based on the instruction. */
    void updateExeInstStats(const DynInstPtr &inst);

    /** Pointer to main time buffer used for backwards communication. */
    TimeBuffer<TimeStruct> *timeBuffer;

    /** Wire to write information heading to previous stages. */
    TimeBuffer<TimeStruct>::wire toFetch;

    /** Wire to get commit's output from backwards time buffer. */
    TimeBuffer<TimeStruct>::wire fromCommit;

    /**
     * Wire to read IEW's own TimeStruct slot from the previous cycle.
     * The LSQ borrowing donor decision needs the stall reasons that
     * dispatchInsts() wrote last cycle; toFetch (getWire(0)) is the
     * current-cycle write port and always reads as zero here. A dedicated
     * getWire(-1) keeps this independent of commitToIEWDelay.
     */
    TimeBuffer<TimeStruct>::wire prevIewInfo;

    /** Wire to write information heading to previous stages. */
    TimeBuffer<TimeStruct>::wire toRename;

    /** Rename instruction queue interface. */
    TimeBuffer<RenameStruct> *renameQueue;

    /** Wire to get rename's output from rename queue. */
    TimeBuffer<RenameStruct>::wire fromRename;

    /** Issue stage queue. */
    TimeBuffer<IssueStruct> issueToExecQueue;

    /** Wire to read information from the issue stage time queue. */
    TimeBuffer<IssueStruct>::wire fromIssue;

    /**
     * IEW stage time buffer.  Holds ROB indices of instructions that
     * can be marked as completed.
     */
    TimeBuffer<IEWStruct> *iewQueue;

    /** Wire to write infromation heading to commit. */
    TimeBuffer<IEWStruct>::wire toCommit;

    /** Queue of all instructions coming from rename this cycle. */
    std::deque<DynInstPtr> fixedbuffer[MaxThreads];

    std::deque<DynInstPtr> dispQue[3];

    /** Scoreboard pointer. */
    Scoreboard* scoreboard;

    SquashVersion localSquashVer[MaxThreads];

    /** Value predictor */
    valuepred::VPUnit *valuePred;

    struct LatePredictionKey
    {
        ThreadID tid = 0;
        InstSeqNum seqNo = 0;

        bool operator<(const LatePredictionKey &other) const
        {
            return std::tie(tid, seqNo) < std::tie(other.tid, other.seqNo);
        }
    };

    std::map<LatePredictionKey, DynInstPtr> latePredictionTargets;
    std::map<LatePredictionKey, uint64_t> latePredictionCycles;
    std::map<uint64_t, std::set<LatePredictionKey>> latePredictionByCycle;
    std::set<LatePredictionKey> readyLatePredictions;
    EventFunctionWrapper latePredictionEvent;

    /** Enable selective VP flush path */
    bool enableSelectiveVPFlush;

  private:
    /** CPU pointer. */
    CPU *cpu;

    Scheduler* scheduler;

#if GEM5_ENABLE_MATRIX
    void initMatrix(const BaseO3CPUParams &params);
    std::unique_ptr<MlsUnit> matrixMem;
#endif

    /** Records if IEW has written to the time buffer this cycle, so that the
     * CPU can deschedule itself if there is no activity.
     */
    bool wroteToTimeBuffer;

    /** Debug function to print instructions that are issued this cycle. */
    void printAvailableInsts();

  public:

    Scheduler* getScheduler() { return scheduler; }
    void registerLatePrediction(const DynInstPtr &inst);
    void latePredictionReady(const valuepred::VPLatePredictReadyInfo &info);
    void processLatePredictionEvent();
    void processLatePredictions();
    void unregisterLatePrediction(const DynInstPtr &inst);
    bool tryLateValuePrediction(const DynInstPtr &inst);
    void notifyPredictionApplied(const DynInstPtr &inst);
    void notifyValueAvailable(const DynInstPtr &inst, RegVal actualValue);
    void notifyValueMispredicted(const DynInstPtr &inst);
    /** Instruction queue. */
    InstructionQueue instQueue;

    /** Load / store queue. */
    LSQ ldstQueue;

    std::vector<uint32_t> dispWidth;

    /** Records if the LSQ needs to be updated on the next cycle, so that
     * IEW knows if there will be activity on the next cycle.
     */
    bool updateLSQNextCycle;

  private:
    /** Records if there is a fetch redirect on this cycle for each thread. */
    bool fetchRedirect[MaxThreads];

    /** Per-thread work observed during the current IEW tick. */
    std::array<bool, MaxThreads> cycleThreadWork{};

    /** Per-thread squash observed during the current IEW tick. */
    std::array<bool, MaxThreads> cycleThreadSquash{};

    /** Records if the queues have been changed (inserted or issued insts),
     * so that IEW knows to broadcast the updated amount of free entries.
     */
    bool updatedQueues;

    /** Commit to IEW delay. */
    Cycles commitToIEWDelay;

    /** Rename to IEW delay. */
    Cycles renameToIEWDelay;

    bool enableDispatchStage;

    unsigned renameWidth;
    /** Distinct SMT threads allowed to dispatch in one cycle. */
    unsigned numPreDispatchThreads;
    /** Aggregate dispatch admission width across SMT threads. */
    unsigned aggregateDispatchWidth;

    /** Index into queue of instructions being written back. */
    unsigned wbNumInst;

    /** Cycle number within the queue of instructions being written back.
     * Used in case there are too many instructions writing back at the current
     * cycle and writesbacks need to be scheduled for the future. See comments
     * in instToCommit().
     */
    unsigned wbCycle;

    /** IEW to Commit delay. */
    const Cycles iewToCommitDelay;

    /** Writeback width. */
    unsigned wbWidth;

    /** Extra delay after vector memory completion before IEW writeback. */
    const Cycles vectorMemCompletionDelay;

    /** Cycles an LSQ borrowing donor marking is held after its trigger
     *  clears, tracked separately for LQ and SQ. */
    const unsigned smtLQBorrowDonorHoldCycles;
    const unsigned smtSQBorrowDonorHoldCycles;

    /** Evaluation knob: when true, has_buffered_rename is forced to false in
     *  the LSQ borrowing donor decision, disabling the rename-buffer gate. */
    const bool lsqBorrowDonorSkipRenameGate;

    /** Per-thread hysteresis counters for LSQ borrowing donor state. */
    unsigned lqBorrowingDonorCycles[MaxThreads];
    unsigned sqBorrowingDonorCycles[MaxThreads];

    struct DelayedVectorMemCompletion
    {
        Tick readyTick;
        Tick enqueueTick;
        DynInstPtr inst;
    };

    std::deque<DelayedVectorMemCompletion> delayedVectorMemCompletionQ;
    std::array<unsigned, MaxThreads> delayedVectorMemCompletionCount{};

    bool enableStoreSetTrain;

    /** Defer RAW MDP recovery/training until the violating load is at Commit. */
    const bool mdpViolationAtCommit;

    /** Number of active threads. */
    ThreadID numThreads;

    /** Pointer to list of active threads. */
    std::list<ThreadID> *activeThreads;

    /** Maximum size of the skid buffer. */
    unsigned skidBufferMax;

    struct IEWStats : public statistics::Group
    {
        IEWStats(CPU *cpu);

        /** Stat for number of idle cycles per thread. */
        statistics::Vector idleCycles;
        /** Stat for number of squashing cycles per thread. */
        statistics::Vector squashCycles;
        /** Stat for number of blocking cycles per thread. */
        statistics::Vector blockCycles;
        /** Stat for total number of unblocking cycles. */
        statistics::Scalar unblockCycles;
        /** Stat for total number of instructions dispatched. */
        statistics::Vector dispatchedInsts;
        /** Dispatched ops counted with the same filters as committedOps. */
        statistics::Vector dispatchedOps;
        /** Stat for total number of squashed instructions dispatch skips. */
        statistics::Scalar dispSquashedInsts;
        /** Stat for total number of dispatched load instructions. */
        statistics::Scalar dispLoadInsts;
        /** Stat for total number of dispatched store instructions. */
        statistics::Scalar dispStoreInsts;
        /** Stat for total number of dispatched non speculative insts. */
        statistics::Scalar dispNonSpecInsts;
        /** Stat for number of times the IQ becomes full. */
        statistics::Scalar iqFullEvents;
        /** Stat for number of times the LSQ becomes full. */
        statistics::Scalar lsqFullEvents;
        /** Stat for total number of memory ordering violation events. */
        statistics::Scalar memOrderViolationEvents;
        /** RAW MDP violations deferred from IEW until Commit. */
        statistics::Scalar mdpViolationDeferred;
        /** Stat for total number of incorrect predicted taken branches. */
        statistics::Scalar predictedTakenIncorrect;
        /** Stat for total number of incorrect predicted not taken branches. */
        statistics::Scalar predictedNotTakenIncorrect;
        /** Stat for total number of mispredicted branches detected at
         *  execute. */
        statistics::Formula branchMispredicts;

        statistics::Distribution dispDist;
        /** Distinct SMT threads dispatched in one cycle. */
        statistics::Distribution dispatchThreadsPerCycle;

        struct ExecutedInstStats : public statistics::Group
        {
            ExecutedInstStats(CPU *cpu);

            /** Stat for total number of executed instructions. */
            statistics::Scalar numInsts;
            /** Stat for total number of executed load instructions. */
            statistics::Vector numLoadInsts;
            /** Stat for total number of squashed instructions skipped at
             *  execute. */
            statistics::Scalar numSquashedInsts;
            /** Number of executed software prefetches. */
            statistics::Vector numSwp;
            /** Number of executed nops. */
            statistics::Vector numNop;
            /** Number of executed meomory references. */
            statistics::Vector numRefs;
            /** Number of executed branches. */
            statistics::Vector numBranches;
            /** Number of executed store instructions. */
            statistics::Formula numStoreInsts;
            /** Number of instructions executed per cycle. */
            statistics::Formula numRate;
        } executedInstStats;

        /** Number of instructions sent to commit. */
        statistics::Vector instsToCommit;
        /** Number of instructions that writeback. */
        statistics::Vector writebackCount;
        /** Number of vector memory instructions delayed before writeback. */
        statistics::Scalar vectorMemCompletionDelayedInsts;
        /** Number of vector memory loads delayed before writeback. */
        statistics::Scalar vectorMemCompletionDelayedLoads;
        /** Number of vector memory stores delayed before writeback. */
        statistics::Scalar vectorMemCompletionDelayedStores;
        /** Total cycles spent in vector memory completion delay. */
        statistics::Scalar vectorMemCompletionDelayCycles;
        /** Sum of delayed vector memory completion queue occupancy per cycle. */
        statistics::Scalar vectorMemCompletionDelayQueueOccupancy;
        /** Number of delayed vector memory completions dropped on squash. */
        statistics::Scalar vectorMemCompletionDelaySquashedInsts;
        /** Number of instructions that wake consumers. */
        statistics::Vector producerInst;
        /** Number of instructions that wake up from producers. */
        statistics::Vector consumerInst;
        /** Number of instructions per cycle written back. */
        statistics::Formula wbRate;
        /** Average number of woken instructions per writeback. */
        statistics::Formula wbFanout;

        statistics::Vector stallEvents;

        statistics::VectorDistribution smtStallEvents;

        /** Distribution of number of fetch stall reasons each tick. */
        statistics::Vector fetchStallReason;
        /** Distribution of number of decode stall reasons each tick. */
        statistics::Vector decodeStallReason;
        /** Distribution of number of fetrenamech stall reasons each tick. */
        statistics::Vector renameStallReason;
        /** Distribution of number of dispatch stall reasons each tick. */

        statistics::Vector dispatchStallReason;
        statistics::Distribution cacheAccessDepthDist;
    } iewStats;

    /** The width that can be dispatched to the scheduler per cycle. */
    std::vector<StallReason> dispatchStalls;

    StallReason blockReason{NoStall};

    ROB* rob;

    void setAllStalls(StallReason dispatchStall);

    StallReason checkLoadStoreInst(DynInstPtr inst);

    StallReason dqTypeToReason(DQType dq_type);

    DQType getInstDQType(const DynInstPtr &inst);

    StallReason checkDispatchStall(ThreadID tid, int dq_stall, const DynInstPtr &dispatch_inst, int disp_seq);

    StallReason checkLSQStall(ThreadID tid, bool isLoad);

  public:

    const IEWStats& getIEWStats() const { return iewStats; }

    void setRob(ROB *rob);

    StallReason checkLsqStall(ThreadID tid, bool isLoad) {
      return checkLSQStall(tid, isLoad);
    }

    StallReason checkingLoadStoreInst(DynInstPtr inst);

    /** Sends commit proper information for a squash due to a long-latency
     * load detected by the fetch stage's flush policy.
     */
    void squashDueToLongLatencyLoad(const DynInstPtr &loadInst,
                                    const DynInstPtr &squashFromInst,
                                    ThreadID tid,
                                    bool includeSquashInst);

    /** ROB access wrappers for Fetch's FlushFrom policy. */
    std::list<DynInstPtr>& getRobInstList(ThreadID tid);
    DynInstPtr readRobTailInst(ThreadID tid);
    DynInstPtr findRobInst(ThreadID tid, InstSeqNum seqNum);
};

} // namespace o3
} // namespace gem5

#endif // __CPU_O3_IEW_HH__
