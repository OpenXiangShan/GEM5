/*
 * Copyright (c) 2010-2012, 2014, 2019 ARM Limited
 * All rights reserved.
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

#ifndef __CPU_O3_COMMIT_HH__
#define __CPU_O3_COMMIT_HH__

#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <queue>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/statistics.hh"
#include "cpu/exetrace.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/comm.hh"
#include "cpu/o3/decode.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/iew.hh"
#include "cpu/o3/limits.hh"
#include "cpu/o3/rename_map.hh"
#include "cpu/o3/rob.hh"
#include "cpu/pred/bpred_unit.hh"
#include "cpu/pred/ftb/decoupled_bpred.hh"
#include "cpu/pred/general_arch_db.hh"
#include "cpu/pred/stream/decoupled_bpred.hh"
#include "cpu/timebuf.hh"
#include "cpu/valuepred/valuepred_unit.hh"
#include "enums/CommitPolicy.hh"
#include "sim/arch_db.hh"
#include "sim/probe/probe.hh"

namespace gem5
{

struct BaseO3CPUParams;

namespace o3
{

class ThreadState;

/**
 * Commit handles single threaded and SMT commit. Its width is
 * specified by the parameters; each cycle it tries to commit that
 * many instructions. The SMT policy decides which thread it tries to
 * commit instructions from. Non- speculative instructions must reach
 * the head of the ROB before they are ready to execute; once they
 * reach the head, commit will broadcast the instruction's sequence
 * number to the previous stages so that they can issue/ execute the
 * instruction. Only one non-speculative instruction is handled per
 * cycle. Commit is responsible for handling all back-end initiated
 * redirects.  It receives the redirect, and then broadcasts it to all
 * stages, indicating the sequence number they should squash until,
 * and any necessary branch misprediction information as well. It
 * priortizes redirects by instruction's age, only broadcasting a
 * redirect if it corresponds to an instruction that should currently
 * be in the ROB. This is done by tracking the sequence number of the
 * youngest instruction in the ROB, which gets updated to any
 * squashing instruction's sequence number, and only broadcasting a
 * redirect if it corresponds to an older instruction. Commit also
 * supports multiple cycle squashing, to model a ROB that can only
 * remove a certain number of instructions per cycle.
 */
struct LoadKey
{
    Addr pc;
    Addr addr;
    uint64_t value;
    bool operator==(const LoadKey& o) const {
        return pc == o.pc && addr == o.addr && value == o.value;
    }
};

struct LoadKeyHash
{
    std::size_t operator()(const LoadKey& k) const {
        std::size_t h1 = std::hash<Addr>{}(k.pc);
        std::size_t h2 = std::hash<Addr>{}(k.addr);
        std::size_t h3 = std::hash<uint64_t>{}(k.value);
        return h1 ^ (h2 << 1) ^ (h3 << 2);
    }
};

class LoadTripleCounter
{
public:
    bool update(Addr pc, Addr addr, uint64_t value) {
        LoadKey key{pc, addr, value};
        auto it = table.find(key);
        if (it != table.end()) {
            it->second++;
            totalCount++;
            return true;
        } else {
            table.emplace(key, 1);
            totalCount++;
            return false;
        }
    }
    uint64_t size() const { return table.size(); }
    uint64_t total() const { return totalCount; }

private:
    std::unordered_map<LoadKey, uint64_t, LoadKeyHash> table;
    uint64_t totalCount = 0;
};

class Commit
{
  public:
    /** Overall commit status. Used to determine if the CPU can deschedule
     * itself due to a lack of activity.
     */
    enum CommitStatus
    {
        Active,
        Inactive
    };

    /** Individual thread status. */
    enum ThreadStatus
    {
        Running,
        Idle,
        ROBSquashing,
        TrapPending,
        FetchTrapPending,
        SquashAfterPending, //< Committing instructions before a squash.
    };

  private:
    /** Overall commit status. */
    CommitStatus _status;
    /** Next commit status, to be set at the end of the cycle. */
    CommitStatus _nextStatus;
    std::set<uint64_t> faultNum;
    /** Per-thread status. */
    ThreadStatus commitStatus[MaxThreads];

    struct RenameInput
    {
        DynInstPtr inst;
        InstSeqNum group; // First sequence number in this Rename output batch.
    };
    boost::circular_buffer<RenameInput> fixedbuffer[MaxThreads];

    StallSignals* stallSig;

    bool robSquashHolding{false};
    /** Commit policy used in SMT mode. */
    CommitPolicy commitPolicy;

    /** Probe Points. */
    ProbePointArg<DynInstPtr> *ppCommit;
    ProbePointArg<DynInstPtr> *ppCommitStall;
    /** To probe when an instruction is squashed */
    ProbePointArg<DynInstPtr> *ppSquash;
    struct BranchInfo {
      Addr pc=0;
      Addr target=0;
    };
    std::list<BranchInfo> branchLog;

    uint64_t lastCommitCycle[MaxThreads] = {0};

    EventFunctionWrapper stuckCheckEvent;

    /** Mark the thread as processing a trap. */
    void processTrapEvent(ThreadID tid);
    std::unique_ptr<LoadTripleCounter> loadTripleCounter;
    BranchHistory committedBranchHistory[MaxThreads];

    // --- Maps for "last time" tracking, keyed by static load PC ---
    std::unordered_map<Addr, Addr> lastLoadEA;
    std::unordered_map<Addr, Addr> lastLoadProducerStorePC;

  public:
    /** Construct a Commit with the given parameters. */
    Commit(CPU *_cpu, branch_prediction::BPredUnit *_bp, const BaseO3CPUParams &params);

    /** Returns the name of the Commit. */
    std::string name() const;

    /** Registers probes. */
    void regProbePoints();

    /** Sets the list of threads. */
    void setThreads(std::vector<ThreadState *> &threads);

    /** Sets the main time buffer pointer, used for backwards communication. */
    void setTimeBuffer(TimeBuffer<TimeStruct> *tb_ptr);

    void setFetchQueue(TimeBuffer<FetchStruct> *fq_ptr);

    /** Sets the pointer to the queue coming from rename. */
    void setRenameQueue(TimeBuffer<RenameStruct> *rq_ptr);

    /** Sets the pointer to the queue coming from IEW. */
    void setIEWQueue(TimeBuffer<IEWStruct> *iq_ptr);

    /** Sets ptr to MLP predictor. */
    void setMlpPredictor(MLPredictor *mlp_predictor) { mlpPredictor = mlp_predictor; }

    /** Sets the pointer to the IEW stage. */
    void setIEWStage(IEW *iew_stage);

    void setDecodeStage(Decode *decode_stage);

    void setStallSignals(StallSignals* stall_signals) { stallSig = stall_signals; }

    /** The pointer to the IEW stage. Used solely to ensure that
     * various events (traps, interrupts, syscalls) do not occur until
     * all stores have written back.
     */
    IEW *iewStage;
    Decode *decodeStage;

    /** Trace ctrl-flow fault bookkeeping: seqNum to notify fetch rollback. */
    InstSeqNum traceCtrlFaultSeqNum[MaxThreads]{};
    bool traceCtrlFaultPending[MaxThreads]{};

    /** Sets pointer to list of active threads. */
    void setActiveThreads(std::list<ThreadID> *at_ptr);

    /** Sets pointer to the commited state rename map. */
    void setRenameMap(UnifiedRenameMap rm_ptr[MaxThreads]);

    /** Sets pointer to the ROB. */
    void setROB(ROB *rob_ptr);

    /** Initializes stage by sending back the number of free entries. */
    void startupStage();

    /** Clear all thread-specific states */
    void clearStates(ThreadID tid);

    /** Initializes the draining of commit. */
    void drain();

    /** Resumes execution after draining. */
    void drainResume();

    /** Perform sanity checks after a drain. */
    void drainSanityCheck() const;

    /** Has the stage drained? */
    bool isDrained() const;

    /** Takes over from another CPU's thread. */
    void takeOverFrom();

    /** Deschedules a thread from scheduling */
    void deactivateThread(ThreadID tid);
    void activateThread(ThreadID tid);
    bool readyToWait(ThreadID tid) const;

    /** Is the CPU currently processing a HTM transaction? */
    bool executingHtmTransaction(ThreadID) const;

    /* Reset HTM tracking, e.g. after an abort */
    void resetHtmStartsStops(ThreadID);

    /** Ticks the commit stage, which tries to commit instructions. */
    void tick();

    /** Handles any squashes that are sent from IEW, and adds instructions
     * to the ROB and tries to commit instructions.
     */
    void commit();

    /** Returns the number of free ROB entries for a specific thread. */
    size_t numROBFreeEntries(ThreadID tid);

    /** Generates an event to schedule a squash due to a trap. */
    void generateTrapEvent(ThreadID tid, Fault inst_fault);

    /** Records that commit needs to initiate a squash due to an
     * external state update through the TC.
     */
    void generateTCEvent(ThreadID tid);

  private:
    /** Updates the overall status of commit with the nextStatus, and
     * tell the CPU if commit is active/inactive.
     */
    void updateStatus();

    /** Returns if any of the threads have the number of ROB entries changed
     * on this cycle. Used to determine if the number of free ROB entries needs
     * to be sent back to previous stages.
     */
    bool changedROBEntries();

    /** Squashes all in flight instructions. */
    void squashAll(ThreadID tid);

    /** Handles squashing due to a trap. */
    void squashFromTrap(ThreadID tid);

    /** Handles squashing due to an TC write. */
    void squashFromTC(ThreadID tid);

    /** Handles a squash from a squashAfter() request. */
    void squashFromSquashAfter(ThreadID tid);

    /**
     * Handle squashing from instruction with SquashAfter set.
     *
     * This differs from the other squashes as it squashes following
     * instructions instead of the current instruction and doesn't
     * clean up various status bits about traps/tc writes
     * pending. Since there might have been instructions committed by
     * the commit stage before the squashing instruction was reached
     * and we can't commit and squash in the same cycle, we have to
     * squash in two steps:
     *
     * <ol>
     *   <li>Immediately set the commit status of the thread of
     *       SquashAfterPending. This forces the thread to stop
     *       committing instructions in this cycle. The last
     *       instruction to be committed in this cycle will be the
     *       SquashAfter instruction.
     *   <li>In the next cycle, commit() checks for the
     *       SquashAfterPending state and squashes <i>all</i>
     *       in-flight instructions. Since the SquashAfter instruction
     *       was the last instruction to be committed in the previous
     *       cycle, this causes all subsequent instructions to be
     *       squashed.
     * </ol>
     *
     * @param tid ID of the thread to squash.
     * @param head_inst Instruction that requested the squash.
     */
    void squashAfter(ThreadID tid, const DynInstPtr &head_inst);

    /** Handles processing an interrupt. */
    void handleInterrupt(ThreadID tid);

    /** Get fetch redirecting so we can handle an interrupt */
    void propagateInterrupt(ThreadID tid);

    /** Commits as many instructions as possible. */
    void commitInsts();

    /** Handle a deferred RAW MDP violation at the ROB head. */
    bool handleMdpViolation(const DynInstPtr &head_inst, ThreadID tid);

    /** Append a resolved control-flow outcome to committed history. */
    void updateCommittedBranchHistory(ThreadID tid,
                                      const DynInstPtr &inst);

    /** Tries to commit the head ROB instruction passed in.
     * @param head_inst The instruction to be committed.
     */
    bool commitHead(const DynInstPtr &head_inst, unsigned inst_num,
                    bool &logical_trace_record_retired);

    /** Gets instructions from rename and inserts them into the ROB. */
    void moveInstsToBuffer();

    /** Squash instructions in the rename to ROB TimeBuffer. */
    void squashInflightAndUpdateVersion(ThreadID tid);

    /** Marks completed instructions using information sent from IEW. */
    void markCompletedInsts();

    /** Gets the thread to commit, based on the SMT policy. */
    ThreadID getCommittingThread();

    /** Returns the thread ID to use based on a round robin policy. */
    ThreadID roundRobin();

    /** Returns the thread ID to use based on an oldest instruction policy. */
    ThreadID oldestReady();

  public:
    /** Reads the PC of a specific thread. */
    const PCStateBase &pcState(ThreadID tid) { return *pc[tid]; }

    /** Sets the PC of a specific thread. */
    void pcState(const PCStateBase &val, ThreadID tid) { set(pc[tid], val); }

    BranchHistory &getBranchHistory(ThreadID tid)
    {
        return committedBranchHistory[tid];
    }

  private:
    /** Time buffer interface. */
    TimeBuffer<TimeStruct> *timeBuffer;

    /** Wire to write information heading to previous stages. */
    TimeBuffer<TimeStruct>::wire toIEW;

    /** Wire to read information from IEW (for ROB). */
    TimeBuffer<TimeStruct>::wire robInfoFromIEW;

    TimeBuffer<FetchStruct> *fetchQueue;

    TimeBuffer<FetchStruct>::wire fromFetch;

    /** IEW instruction queue interface. */
    TimeBuffer<IEWStruct> *iewQueue;

    /** Wire to read information from IEW queue. */
    TimeBuffer<IEWStruct>::wire fromIEW;

    /** Rename instruction queue interface, for ROB. */
    TimeBuffer<RenameStruct> *renameQueue;

    /** Wire to read information from rename queue. */
    TimeBuffer<RenameStruct>::wire fromRename;

    SquashVersion localSquashVer[MaxThreads];

  public:
    /** ROB interface. */
    ROB *rob;

  private:
    /** Pointer to O3CPU. */
    CPU *cpu;

    branch_prediction::BPredUnit *bp;

    /** Value predictor */
    valuepred::VPUnit *valuePred;

    /** Vector of all of the threads. */
    std::vector<ThreadState *> thread;

    /** Records that commit has written to the time buffer this cycle. Used for
     * the CPU to determine if it can deschedule itself if there is no activity.
     */
    bool wroteToTimeBuffer;

    /** Records if the number of ROB entries has changed this cycle. If it has,
     * then the number of free entries must be re-broadcast.
     */
    bool changedROBNumEntries[MaxThreads];

    /** Donor hysteresis for dynamic ROB borrowing. */
    unsigned borrowingDonorCycles[MaxThreads];

    /** Records if a thread has to squash this cycle due to a trap. */
    bool trapSquash[MaxThreads];

    /** Records if a thread has to squash this cycle due to an XC write. */
    bool tcSquash[MaxThreads];

    /**
     * Instruction passed to squashAfter().
     *
     * The squash after implementation needs to buffer the instruction
     * that caused a squash since this needs to be passed to the fetch
     * stage once squashing starts.
     */
    DynInstPtr squashAfterInst[MaxThreads];

    /**
     * Cause of the in-progress squash. Latched because the ROB walk spans
     * several cycles and TrapPending precedes the squash by one.
     */
    SquashCause curSquashCause[MaxThreads];

    /** Priority List used for Commit Policy */
    std::list<ThreadID> priority_list;

    /** IEW to Commit delay. */
    const Cycles iewToCommitDelay;

    /** Commit to IEW delay. */
    const Cycles commitToIEWDelay;

    /** Rename to ROB delay. */
    const Cycles renameToROBDelay;

    const Cycles fetchToCommitDelay;

    /** Defer RAW MDP recovery/training until the violating load is at Commit. */
    const bool mdpViolationAtCommit;

    /** Whether StoreSet training is enabled for non-PHAST configurations. */
    const bool enableStoreSetTrain;

    /** Rename width, in instructions.  Used so ROB knows how many
     *  instructions to get from the rename instruction queue.
     */
    const unsigned renameWidth;
    /** Distinct SMT threads allowed to insert into the ROB in one cycle. */
    const unsigned numPreDispatchThreads;
    /** Aggregate Rename->ROB admission width across SMT threads. */
    const unsigned aggregateRenameWidth;

    /** Physical entry width for Hybrid; expanded group window otherwise. */
    const unsigned commitWidth;

    /** Number of Active Threads */
    const ThreadID numThreads;

    /** Cycles to keep a stalled thread marked as a ROB borrowing donor. */
    const unsigned smtBorrowDonorHoldCycles;

    /** cache depth to be consider as long latency for MLP Policy */
    unsigned mlpLongLatencyCacheDepth;

    /** Is a drain pending? Commit is looking for an instruction boundary while
     * there are no pending interrupts
     */
    bool drainPending;

    /** Is a drain imminent? Commit has found an instruction boundary while no
     * interrupts were present or in flight.  This was the last architecturally
     * committed instruction.  Interrupts disabled and pipeline flushed.
     * Waiting for structures to finish draining.
     */
    bool drainImminent;

    /** The latency to handle a trap.  Used when scheduling trap
     * squash event.
     */
    const Cycles trapLatency;

    /** The interrupt fault. */
    std::array<Fault, MaxThreads> interrupt = {};

    /** The commit PC state of each thread.  Refers to the instruction that
     * is currently being processed/committed.
     */
    std::unique_ptr<PCStateBase> pc[MaxThreads];

    Addr committedPC[MaxThreads];

    /** The sequence number of the youngest valid instruction in the ROB. */
    InstSeqNum youngestSeqNum[MaxThreads];

    /** The sequence number of the last commited instruction. */
    InstSeqNum lastCommitedSeqNum[MaxThreads];

    /** Records if there is a trap currently in flight. */
    bool trapInFlight[MaxThreads];

    /** Records if there were any stores committed this cycle. */
    bool committedStores[MaxThreads];

    /** Records if commit should check if the ROB is truly empty (see
        commit_impl.hh). */
    bool checkEmptyROB[MaxThreads];

    /** Pointer to the list of active threads. */
    std::list<ThreadID> *activeThreads;

    /** Rename map interface. */
    UnifiedRenameMap *renameMap[MaxThreads];

    /** True if last committed microop can be followed by an interrupt */
    std::array<bool, MaxThreads> canHandleInterrupts;

    /** Have we had an interrupt pending and then seen it de-asserted because
        of a masking change? In this case the variable is set and the next time
        interrupts are enabled and pending the pipeline will squash to avoid
        a possible livelock senario.  */
    std::array<bool, MaxThreads> avoidQuiesceLiveLock = {};

    /** Updates commit stats based on this instruction. */
    void updateComInstStats(const DynInstPtr &inst);

    /** Accumulate actual facts and emit a block at an FTQ-ID boundary. */
    void recordCommittedInst(const DynInstPtr &inst);

    void recordRetirementCycle(ThreadID tid, bool mispredicted);

    /** Drop thread-local protocol state during context replacement. */
    void clearCommittedFetchBlock(ThreadID tid);

    // Difftest
    void diffInst(ThreadID tid, const DynInstPtr &inst);

    // HTM
    int htmStarts[MaxThreads];
    int htmStops[MaxThreads];

    // committed Stream and Target

    uint64_t committedTargetId[MaxThreads];
    uint64_t committedLoopIter[MaxThreads];

    bool committedFetchBlockValid[MaxThreads] = {};
    branch_prediction::btb_pred::CommittedFetchBlock
        committedFetchBlocks[MaxThreads];

    struct CommitStats : public statistics::Group
    {
        CommitStats(CPU *cpu, Commit *commit);
        /** Stat for the total number of squashed instructions discarded by
         * commit.
         */
        statistics::Scalar commitSquashedInsts;
        /** Stat for the total number of times commit has had to stall due
         * to a non-speculative instruction reaching the head of the ROB.
         */
        statistics::Scalar commitNonSpecStalls;

        statistics::Vector recovery_bubble;
        /** Stat for the total number of branch mispredicts that caused a
         * squash.
         */
        statistics::Vector branchMispredicts;
        /** Distribution of the number of committed instructions each cycle. */
        statistics::Distribution numCommittedDist;

        /** Total number of instructions committed. */
        statistics::Vector instsCommitted;
        /** Total number of pagefault.*/
        statistics::Vector pagefaulttimes;
        /** Total number of ops (including micro ops) committed. */
        statistics::Vector opsCommitted;
        /** Successfully retired DynInsts with NonSpeculative set. */
        statistics::Vector nonSpecOpsCommitted;
        /** Successfully retired DynInsts with static or dynamic Before set. */
        statistics::Vector serializeBeforeOpsCommitted;
        /** Successfully retired DynInsts with static or dynamic After set. */
        statistics::Vector serializeAfterOpsCommitted;
        /** Union of Before/After, counting each retired DynInst only once. */
        statistics::Vector serializingOpsCommitted;
        /** Intersection of NonSpeculative and the Before/After union. */
        statistics::Vector nonSpecSerializingOpsCommitted;
        /** Stat for the total number of committed memory references. */
        statistics::Vector memRefs;
        /** Stat for the total number of committed loads. */
        statistics::Vector loads;
        /** Stat for the total number of committed stores. */
        statistics::Vector stores;
        /** Stat for the total number of committed atomics. */
        statistics::Vector amos;
        /** Total number of committed memory barriers. */
        statistics::Vector membars;
        /** Total number of committed branches. */
        statistics::Vector branches;
        /** Total number of vector instructions */
        statistics::Vector vectorInstructions;
        /** Total number of floating point instructions */
        statistics::Vector floating;
        /** Total number of integer instructions */
        statistics::Vector integer;
        /** Total number of function calls */
        statistics::Vector functionCalls;
        /** Committed instructions by instruction type (OpClass) */
        statistics::Vector2d committedInstType;

        /** Number of cycles where the commit bandwidth limit is reached. */
        statistics::Scalar commitEligibleSamples;
        /** Physical Hybrid entries released by commit or squash draining. */
        statistics::Scalar hybridCommittedEntries;
        statistics::Scalar hybridDrainedEntries;
        /** Number of load get the same pc && addr && value*/
        statistics::Scalar loadTriple;
        statistics::Scalar loadEAReused;
        statistics::Scalar loadsWithProducer;
        statistics::Scalar producerStable;

        statistics::Distribution segUnitStrideNF;
        statistics::Distribution segStrideNF;
        statistics::Distribution segIndexedNF;

        statistics::Scalar vectorVma;
        statistics::Scalar vectorVmu;
        statistics::Scalar vectorVta;
        statistics::Scalar vectorVtu;

        statistics::Vector squashDueToBranch;
        statistics::Vector squashDueToOrderViolation;
        statistics::Vector squashDueToValuePrediction;
        /** Number of Commit-triggered RAW MDP recoveries. */
        statistics::Scalar mdpViolationSquashes;
        statistics::Vector squashDueToTrap;
        statistics::Vector squashDueToTC;
        statistics::Vector squashDueToSquashAfter;
        statistics::Vector squashDueToLongLatencyFlush;
        statistics::Formula totalSquash;

        statistics::Vector ROBFull;
        statistics::Distribution smtRestEntryWhileROBFull;
        statistics::Distribution commitCacheAccessDepthDist;
        statistics::Vector ROBBorrowingStateChange;
        statistics::VectorDistribution smtStateHoldCycle;
        statistics::VectorDistribution smtROBEntriesWhileStateChange;
    } stats;

    bool ismispred[MaxThreads] = {false};

    Tick lastCommitTick;

    std::map<Addr, unsigned> misPredIndirect;

    ArchDBer *archDBer;

    MLPredictor *mlpPredictor;
    // Trace-mode commit stream index per thread: expected next trace instruction index
    uint64_t traceCommitIndex[MaxThreads] = {0};
    uint64_t traceLastHeartbeatIndex[MaxThreads] = {0};

    // Trace-mode helpers (implementation in src/cpu/o3/trace/CommitTrace.cc)
    bool traceMaybeExitOnPipelineDrainFromStuckCheck();
    bool traceMaybeExitOnEofDrainFromTick();
    void traceUpdateSquashInfo(ThreadID tid, InstSeqNum squashed_inst);
    void traceMaybeInjectCtrlFlowChangeFault(
        ThreadID tid, const DynInstPtr &head_inst);
    bool traceAccountInjectedCtrlFlowRecord(
        ThreadID tid, const DynInstPtr &head_inst);
    bool traceMaybeExitOnLastTraceInst(const DynInstPtr &head_inst);
    void traceOnCommit(ThreadID tid, const DynInstPtr &head_inst);
    void traceOnMacroCommit(ThreadID tid);
    void traceLogHandleInterrupt(const Fault &interrupt);
    void traceLogInstFault(const DynInstPtr &head_inst, const Fault &inst_fault);
    void traceLogPrivReturn(const DynInstPtr &head_inst, ThreadID tid);
    void traceLogCommitBlockedCycles(
        const DynInstPtr &head_inst, uint64_t delta);

    void dumpTicks(const DynInstPtr &inst);

    // Trace-mode: perform commit-time difftest against trace metadata
    void traceCommitDifftest(ThreadID tid, const DynInstPtr &head_inst);

public:
    void recordROBBorrowingStateChangeStats(
        ThreadID tid, bool old_donor,
        unsigned state_hold_cycle,
        unsigned rob_entries_used,
        unsigned rob_entries_free);

    const CommitStats& getCommitStats() const { return stats; }
    uint64_t getTraceCommitIndex(ThreadID tid) const { return traceCommitIndex[tid]; }
};

} // namespace o3
} // namespace gem5

#endif // __CPU_O3_COMMIT_HH__
