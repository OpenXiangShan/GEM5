/*
 * Copyright (c) 2011-2013, 2016-2020 ARM Limited
 * Copyright (c) 2013 Advanced Micro Devices, Inc.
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
 * Copyright (c) 2004-2005 The Regents of The University of Michigan
 * Copyright (c) 2011 Regents of the University of California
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

#ifndef __CPU_O3_CPU_HH__
#define __CPU_O3_CPU_HH__

#include <iostream>
#include <list>
#include <memory>
#include <queue>
#include <set>
#include <string>
#include <vector>

#include "arch/generic/pcstate.hh"
#include "base/statistics.hh"
#include "config/gem5_enable_matrix.hh"

#if GEM5_ENABLE_MATRIX
#include "matrix/MatrixTypes.hh"

#endif
#include "config/the_isa.hh"
#include "cpu/activity.hh"
#include "cpu/base.hh"
#include "cpu/difftest.hh"

#if GEM5_ENABLE_MATRIX
#include "cpu/exec_context.hh"

#endif
#include "cpu/o3/comm.hh"
#include "cpu/o3/commit.hh"
#include "cpu/o3/cpu_def.hh"
#include "cpu/o3/decode.hh"
#include "cpu/o3/dip.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/fetch.hh"
#include "cpu/o3/free_list.hh"
#include "cpu/o3/iew.hh"
#include "cpu/o3/limits.hh"
#include "cpu/o3/mlp_predictor.hh"
#include "cpu/o3/perfCCT.hh"
#include "cpu/o3/rename.hh"
#include "cpu/o3/rob.hh"
#include "cpu/o3/scoreboard.hh"
#include "cpu/o3/tea.hh"
#include "cpu/o3/thread_state.hh"
#include "cpu/rtl_difftest_abi.h"
#include "cpu/simple_thread.hh"
#include "cpu/timebuf.hh"
#include "cpu/valuepred/valuepred_unit.hh"
#include "mem/cache/prefetch/base.hh"
#include "params/BaseO3CPU.hh"
#include "sim/process.hh"
#include "sim/rolling.hh"

namespace gem5
{

template <class>
class Checker;
class ThreadContext;

class Checkpoint;
class Process;

#if GEM5_ENABLE_MATRIX
namespace matrix
{
struct CuteRequest;
} // namespace matrix

#endif

namespace prefetch
{
class FDIPPrefetcher;
}

namespace o3
{

class ThreadContext;
class TraceInstruction;
#if GEM5_ENABLE_MATRIX
class MatrixMemPort;
struct MatrixCpuState;
#endif

/**
 * O3CPU class, has each of the stages (fetch through commit)
 * within it, as well as all of the time buffers between stages.  The
 * tick() function for the CPU is defined here.
 */
class CPU : public BaseCPU
{
  public:
    typedef std::list<DynInstPtr>::iterator ListIt;

    friend class ThreadContext;
#if GEM5_ENABLE_MATRIX
    friend class MatrixMemPort;
#endif

  public:
    gem5::prefetch::Base *hintDownStream{nullptr};
    void addHintDownStream(gem5::prefetch::Base* down_stream)
    {
        hintDownStream = down_stream;
    }
    bool hasHintDownStream() const
    {
        return hintDownStream != nullptr;
    }
    gem5::prefetch::FDIPPrefetcher *fdipPrefetcher{nullptr};
    void addFDIPPrefetcher(gem5::prefetch::Base *prefetcher);
    enum Status
    {
        Running,
        Idle,
        Halted,
        Blocked,
        SwitchedOut
    };

    BaseMMU *mmu;
    using LSQRequest = LSQ::LSQRequest;

    /** Overall CPU status. */
    Status _status;

  private:

    bool dump_done = false;
    bool warmup_done = false;


    /** The tick event used for scheduling CPU ticks. */
    EventFunctionWrapper tickEvent;

    /** The exit event used for terminating all ready-to-exit threads */
    EventFunctionWrapper threadExitEvent;

#if GEM5_ENABLE_MATRIX
    static const BaseISA::RegClasses &matrixRegClasses(
        const BaseO3CPUParams &params);
    void initMatrix(const BaseO3CPUParams &params);

#endif
    /** Schedule tick event, regardless of its current state. */
    void
    scheduleTickEvent(Cycles delay)
    {
        if (tickEvent.squashed())
            reschedule(tickEvent, clockEdge(delay));
        else if (!tickEvent.scheduled())
            schedule(tickEvent, clockEdge(delay));
    }

    /** Unschedule tick event, regardless of its current state. */
    void
    unscheduleTickEvent()
    {
        if (tickEvent.scheduled())
            tickEvent.squash();
    }

    /**
     * Check if the pipeline has drained and signal drain done.
     *
     * This method checks if a drain has been requested and if the CPU
     * has drained successfully (i.e., there are no instructions in
     * the pipeline). If the CPU has drained, it deschedules the tick
     * event and signals the drain manager.
     *
     * @return False if a drain hasn't been requested or the CPU
     * hasn't drained, true otherwise.
     */
    bool tryDrain();

    /**
     * Perform sanity checks after a drain.
     *
     * This method is called from drain() when it has determined that
     * the CPU is fully drained when gem5 is compiled with the NDEBUG
     * macro undefined. The intention of this method is to do more
     * extensive tests than the isDrained() method to weed out any
     * draining bugs.
     */
    void drainSanityCheck() const;

    /** Check if a system is in a drained state. */
    bool isCpuDrained() const;

    void setRenamedVL(ThreadID tid, RegVal vl);

  public:
    /** Constructs a CPU with the given parameters. */
    CPU(const BaseO3CPUParams &params);

    ProbePointArg<XsDynInstMetaPtr> *ppLldpDependenceTrain;
    ProbePointArg<PacketPtr> *ppInstAccessComplete;
    ProbePointArg<std::pair<DynInstPtr, PacketPtr> > *ppDataAccessComplete;

    /** Register probe points. */
    void regProbePoints() override;

    void
    demapPage(Addr vaddr, uint64_t asn)
    {
        mmu->demapPage(vaddr, asn);
    }

    /** Ticks CPU, calling tick() on each stage, and checking the overall
     *  activity to see if the CPU should deschedule itself.
     */
    void tick();

    /** Initialize the CPU */
    void init() override;

#if GEM5_ENABLE_MATRIX
    Port &getPort(const std::string &if_name,
                  PortID idx=InvalidPortID) override;

#endif
    void startup() override;

    /** Returns the Number of Active Threads in the CPU */
    int
    numActiveThreads()
    {
        return activeThreads.size();
    }

    /** Add Thread to Active Threads List */
    void activateThread(ThreadID tid);

    /** Remove Thread from Active Threads List */
    void deactivateThread(ThreadID tid);

    /** Setup CPU to insert a thread's context */
    void insertThread(ThreadID tid);

    /** Remove all of a thread's context from CPU */
    void removeThread(ThreadID tid);

    /** Count the Total Instructions Committed in the CPU. */
    Counter totalInsts() const override;

    /** Count the Total Ops (including micro ops) committed in the CPU. */
    Counter totalOps() const override;

    /** Add Thread to Active Threads List. */
    void activateContext(ThreadID tid) override;

    /** Remove Thread from Active Threads List */
    void suspendContext(ThreadID tid) override;

    /** Remove Thread from Active Threads List &&
     *  Remove Thread Context from CPU.
     */
    void haltContext(ThreadID tid) override;

    /** Update The Order In Which We Process Threads. */
    void updateThreadPriority();

    /** Is the CPU draining? */
    bool isDraining() const { return drainState() == DrainState::Draining; }

    void serializeThread(CheckpointOut &cp, ThreadID tid) const override;
    void unserializeThread(CheckpointIn &cp, ThreadID tid) override;

    /** Insert tid to the list of threads trying to exit */
    void addThreadToExitingList(ThreadID tid);

    /** Is the thread trying to exit? */
    bool isThreadExiting(ThreadID tid) const;

    /** Trace-driven simulation support */
    bool isTraceInstruction(InstSeqNum seqNum) const;
    const o3::TraceInstruction* getTraceInstMetadata(InstSeqNum seqNum) const;

    /** Cleanup trace metadata for a committed instruction (trace mode only). */
    void cleanupTraceMetadataOnCommit(InstSeqNum seqNum);
    uint64_t getTraceIndexForSeqNum(InstSeqNum seqNum) const;
    Addr getTracePCByIndex(uint64_t index);

    /**
     *  If a thread is trying to exit and its corresponding trap event
     *  has been completed, schedule an event to terminate the thread.
     */
    void scheduleThreadExitEvent(ThreadID tid);

    /** Terminate all threads that are ready to exit */
    void exitThreads();

  public:
    /** Starts draining the CPU's pipeline of all instructions in
     * order to stop all memory accesses. */
    DrainState drain() override;

    /** Resumes execution after a drain. */
    void drainResume() override;

    /**
     * Commit has reached a safe point to drain a thread.
     *
     * Commit calls this method to inform the pipeline that it has
     * reached a point where it is not executed microcode and is about
     * to squash uncommitted instructions to fully drain the pipeline.
     */
    void commitDrained(ThreadID tid);

    /** Switches out this CPU. */
    void switchOut() override;

    /** Takes over from another CPU. */
    void takeOverFrom(BaseCPU *oldCPU) override;

    void verifyMemoryMode() const override;

    /** Get the current instruction sequence number, and increment it. */
    InstSeqNum getAndIncrementInstSeq() { return globalSeqNum++; }

    /** Traps to handle given fault. */
    void trap(const Fault &fault, ThreadID tid, const StaticInstPtr &inst);

    /** Returns the Fault for any valid interrupt. */
    Fault getInterrupts();

    /** Returns the Interrupt NO for any valid interrupt. */
    int getInterruptsNO();

    /** Processes any an interrupt fault. */
    void processInterrupts(const Fault &interrupt);

    /** Halts the CPU. */
    void halt() { panic("Halt not implemented!\n"); }

    /** Register accessors.  Index refers to the physical register index. */

    /** Reads a miscellaneous register. */
    RegVal readMiscRegNoEffect(int misc_reg, ThreadID tid) const override;

    /** Reads a misc. register, including any side effects the read
     * might have as defined by the architecture.
     */
    RegVal readMiscReg(int misc_reg, ThreadID tid) override;

    /** Sets a miscellaneous register. */
    void setMiscRegNoEffect(int misc_reg, RegVal val, ThreadID tid) override;

    /** Sets a misc. register, including any side effects the write
     * might have as defined by the architecture.
     */
    void setMiscReg(int misc_reg, RegVal val, ThreadID tid);
#if GEM5_ENABLE_MATRIX
    bool isMatrixBackendEnabled() const { return enableMatrixBackend; }
    void commitMatrixResetToken(
        ThreadID tid, RegVal token_idx, InstSeqNum seq_num);
    bool matrixTokenReady(ThreadID tid, RegVal token, RegVal threshold) const;
    void commitMatrixReleaseToken(
        ThreadID tid, RegVal token_idx, InstSeqNum seq_num);
    bool tryIssueMatrixAmu(ThreadID tid, MatrixAmuBuffer &buffer);
    void serviceMatrixBackend();
    void checkMatrixResults();
    void checkMatrixCommit(ThreadID tid, const DynInstPtr &inst);
    void recordMatrixResponse(
        const matrix::MatrixTimingMemoryAdapter::Request &request);
    void finishMatrixDifftest();
    bool matrixHasLiveState() const;
    bool matrixHasPendingWork() const;
    void readMatrixRegs(ThreadID tid);
    void checkMatrixCheckpoint(ThreadID tid) const;
    void checkMatrixDrain() const;
    void checkMatrixSwitchOut() const;
    void commitMatrixResetToken(const DynInstPtr &inst);
#endif

    RegVal getReg(PhysRegIdPtr phys_reg);
    RegVal getReg(VirtRegId phys_reg);
    /** Read a physical register without charging the architectural RF-read statistic. */
    RegVal peekReg(PhysRegIdPtr phys_reg) const;
    RegVal peekReg(VirtRegId virt_reg) const;
    void getReg(PhysRegIdPtr phys_reg, void *val);
    void getReg(VirtRegId phys_reg, void *val);
    void *getWritableReg(PhysRegIdPtr phys_reg);

    void setReg(PhysRegIdPtr phys_reg, RegVal val);
    void setReg(PhysRegIdPtr phys_reg, const void *val);

    /** Architectural register accessors.  Looks up in the commit
     * rename table to obtain the true physical index of the
     * architected register first, then accesses that physical
     * register.
     */

    RegVal getArchReg(const RegId &reg, ThreadID tid);
    void getArchReg(const RegId &reg, void *val, ThreadID tid);
    void *getWritableArchReg(const RegId &reg, ThreadID tid);

    void setArchReg(const RegId &reg, RegVal val, ThreadID tid);
    void setArchReg(const RegId &reg, const void *val, ThreadID tid);

    /** Sets the commit PC state of a specific thread. */
    void pcState(const PCStateBase &new_pc_state, ThreadID tid);

    /** Reads the commit PC state of a specific thread. */
    const PCStateBase &pcState(ThreadID tid);

    /** Check if the CPU is in trace mode */
    bool isTraceMode() const { return fetch.isTraceMode(); }

    /** Check if the trace reader has reached EOF (trace mode only). */
    bool isTraceEOF() const
    {
        return fetch.isTraceEOF();
    }

    /** Current trace reader position (records consumed from the stream;
     *  replay from history does not advance it). Used by the EOF
     *  reconciliation invariant in Commit. */
    uint64_t getTraceReaderIndex() const { return fetch.getTraceReaderIndex(); }

    /**
     * Wrapper for internal drain check used by trace-mode helpers.
     * Keeps isCpuDrained() private while still allowing components
     * like Commit to query whether the entire O3 pipeline is empty.
     */
    bool isTracePipelineDrained() const { return isCpuDrained(); }

    /** Initiates a squash of all in-flight instructions for a given
     * thread.  The source of the squash is an external update of
     * state through the TC.
     */
    void squashFromTC(ThreadID tid);

    /** Function to add instruction onto the head of the list of the
     *  instructions.  Used when new instructions are fetched.
     */
    ListIt addInst(const DynInstPtr &inst);

    /** Function to tell the CPU that an instruction has completed. */
    void instDone(ThreadID tid, const DynInstPtr &inst);

    /** Remove an instruction from the front end of the list.  There's
     *  no restriction on location of the instruction.
     */
    void removeFrontInst(const DynInstPtr &inst);

    /** Remove all instructions that are not currently in the ROB.
     *  There's also an option to not squash delay slot instructions.*/
    void removeInstsNotInROB(ThreadID tid);

    /** Remove all instructions younger than the given sequence number. */
    void removeInstsUntil(const InstSeqNum &seq_num, ThreadID tid);

    /** Removes the instruction pointed to by the iterator. */
    ListIt squashInstIt(ListIt &instIt, ThreadID tid);

    // flush fetch buffer while flushing tlb
    void flushTLBs() override;

    /** Cleans up all instructions on the remove list. */
    void cleanUpRemovedInsts();

    /** Debug function to print all instructions on the list. */
    void dumpInsts();

    RegVal readArchIntReg(int reg_idx, ThreadID tid);

    RegVal readArchFloatReg(int reg_idx, ThreadID tid);

    void readArchVecReg(int reg_idx, uint64_t *val,ThreadID tid);

    uint32_t getIQInsts() { return iew.getIQInsts(); }

    Fetch *getFetch() { return &fetch; }
    Decode *getDecode() { return &decode; }
    Rename *getRename() { return &rename; }
    IEW *getIEW() { return &iew; }
    Commit *getCommit() { return &commit; }
    Tea *getTea() const { return tea.get(); }
    Dip *getDip() const { return dip.get(); }

    /**
     * Return the oldest in-flight instruction sequence number.
     * If there are no in-flight instructions, returns the maximum value
     * of InstSeqNum to indicate no lower bound (safe for cleanup).
     */
    InstSeqNum getOldestInFlightSeqNum() const;

  public:
#ifndef NDEBUG
    /** Count of total number of dynamic instructions in flight. */
    int instcount;
#endif

    /** List of all the instructions in flight. */
    std::list<DynInstPtr> instList;

    /** List of all the instructions that will be removed at the end of this
     *  cycle.
     */
    std::deque<ListIt> removeList;

#ifdef DEBUG
    /** Debug structure to keep track of the sequence numbers still in
     * flight.
     */
    std::set<InstSeqNum> snList;
#endif

    /** Records if instructions need to be removed this cycle due to
     *  being retired or squashed.
     */
    bool removeInstsThisCycle;

  protected:
    /** The fetch stage. */
    Fetch fetch;

    /** The decode stage. */
    Decode decode;

    /** The dispatch stage. */
    Rename rename;

    /** The issue/execute/writeback stages. */
    IEW iew;

    /** The commit stage. */
    Commit commit;

    /** The register file. */
    PhysRegFile regFile;

    /** The free list. */
    UnifiedFreeList freeList;

    /** The rename map. */
    UnifiedRenameMap renameMap[MaxThreads];

    /** The commit rename map. */
    UnifiedRenameMap commitRenameMap[MaxThreads];

    /** The re-order buffer. */
    ROB rob;

    /** Optional Timing Event Attribution companion to the ROB. */
    std::unique_ptr<Tea> tea;
    std::unique_ptr<Dip> dip;

    /** Active Threads List */
    std::list<ThreadID> activeThreads;

    /**
     *  This is a list of threads that are trying to exit. Each thread id
     *  is mapped to a boolean value denoting whether the thread is ready
     *  to exit.
     */
    std::unordered_map<ThreadID, bool> exitingThreads;

    /** Integer Register Scoreboard */
    Scoreboard scoreboard;

    std::vector<TheISA::ISA *> isa;

    /** The MLP predictor. */
    MLPredictor mlpPredictor;

  public:
    /** Enum to give each stage a specific index, so when calling
     *  activateStage() or deactivateStage(), they can specify which stage
     *  is being activated/deactivated.
     */
    enum StageIdx
    {
        FetchIdx,
        DecodeIdx,
        RenameIdx,
        IEWIdx,
        CommitIdx,
        NumStages
    };

    StallSignals stallSignals;

    /** The main time buffer to do backwards communication. */
    TimeBuffer<TimeStruct> timeBuffer;

    /** The fetch stage's instruction queue. */
    TimeBuffer<FetchStruct> fetchTimebuffer;

    /** The decode stage's instruction queue. */
    TimeBuffer<DecodeStruct> decodeTimebuffer;

    /** The rename stage's instruction queue. */
    TimeBuffer<RenameStruct> renameTimebuffer;

    /** The IEW stage's instruction queue. */
    TimeBuffer<IEWStruct> iewTimebuffer;

    StallSignals stallSig;

  private:
    /** The activity recorder; used to tell if the CPU has any
     * activity remaining or if it can go to idle and deschedule
     * itself.
     */
    ActivityRecorder activityRec;

  public:
    /** Records that there was time buffer activity this cycle. */
    void activityThisCycle() { activityRec.activity(); }

    /** Changes a stage's status to active within the activity recorder. */
    void
    activateStage(const StageIdx idx)
    {
        activityRec.activateStage(idx);
    }

    /** Changes a stage's status to inactive within the activity recorder. */
    void
    deactivateStage(const StageIdx idx)
    {
        activityRec.deactivateStage(idx);
    }

    /** Wakes the CPU, rescheduling the CPU if it's not already active. */
    void wakeCPU();

    virtual void wakeup(ThreadID tid) override;

    /** Gets a free thread id. Use if thread ids change across system. */
    ThreadID getFreeTid();

  public:
    /** Returns a pointer to a thread context. */
    gem5::ThreadContext *
    tcBase(ThreadID tid)
    {
        return thread[tid]->getTC();
    }

    /** The global sequence number counter. */
    InstSeqNum globalSeqNum;//[MaxThreads];

    /** Pointer to the checker, which can dynamically verify
     * instruction results at run time.  This can be set to NULL if it
     * is not being used.
     */
    gem5::Checker<DynInstPtr> *checker;

    /** Pointer to the system. */
    System *system;

    /** Pointers to all of the threads in the CPU. */
    std::vector<ThreadState *> thread;

    /** Threads Scheduled to Enter CPU */
    std::list<int> cpuWaitList;

    /** The cycle that the CPU was last running, used for statistics. */
    Cycles lastRunningCycle;

    /** The cycle that the CPU was last activated by a new thread*/
    Tick lastActivatedCycle;

    /** Mapping for system thread id to cpu id */
    std::map<ThreadID, unsigned> threadMap;

    /** Available thread ids in the cpu*/
    std::vector<ThreadID> tids;

#if GEM5_ENABLE_MATRIX

    bool enableMatrixBackend = false;
    bool enableMatrixMemPort = false;
    std::unique_ptr<MatrixCpuState> matrixState;

#endif
    /** CPU pushRequest function, forwards request to LSQ. */
    Fault
    pushRequest(const DynInstPtr& inst, bool isLoad, uint8_t *data,
                unsigned int size, Addr addr, Request::Flags flags,
                uint64_t *res, AtomicOpFunctorPtr amo_op = nullptr,
                const std::vector<bool>& byte_enable=std::vector<bool>())

    {
        return iew.ldstQueue.pushRequest(inst, isLoad, data, size, addr,
                flags, res, std::move(amo_op), byte_enable);
    }

    /** Used by the fetch unit to get a hold of the instruction port. */
    Port &
    getInstPort() override
    {
        return fetch.getInstPort();
    }

    /** Get the dcache port (used to find block size for translations). */
    Port &
    getDataPort() override
    {
        return iew.ldstQueue.getDataPort();
    }

    ArchDBer *archDBer;
    PerfCCT *perfCCT;
    /** Rolling Stat for the number of all-thread committed instructions */
    Rolling ipc_r;
    Rolling cpi_r;

    /** Issue Width, using for intel topdown stats */
    int issueWidth; // issueWidth = decodeWidth = renameWidth!!!

    bool enableMoveElimination; // Control flag of register move elimination
    bool enableConstantFolding; // Control flag of Constant Folding (add-immediate elimination)
    bool enableMovImmElimination;

    struct CPUStats : public statistics::Group
    {
        CPUStats(CPU *cpu);
        void preDumpStats() override;

        CPU &owner;

        /** Stat for total number of times the CPU is descheduled. */
        statistics::Scalar timesIdled;
        /** Stat for total number of cycles the CPU spends descheduled. */
        statistics::Scalar idleCycles;
        /** Stat for total number of cycles the CPU spends descheduled due to a
         * quiesce operation or waiting for an interrupt. */
        statistics::Scalar quiesceCycles;
        /** Stat for the number of committed instructions per thread. */
        statistics::Vector committedInsts;
        /** Stat for the number of committed ops (including micro ops) per
         *  thread. */
        statistics::Vector committedOps;
        /** Stat for the CPI per thread. */
        statistics::Formula cpi;
        /** Stat for the total CPI. */
        statistics::Formula totalCpi;
        /** Stat for the IPC per thread. */
        statistics::Formula ipc;
        /** Stat for the total IPC. */
        statistics::Formula totalIpc;

        // intel top down stats
        /** Base retiring */
        statistics::Formula baseRetiring;
        /** Frontend Bound */
        statistics::Formula frontendBound;
        /** Frontend Latency Bound */
        statistics::Formula frontendLatencyBound;
        /** Frontend Bandwidth Bound */
        statistics::Formula frontendBandwidthBound;
        /** BadSpec Bound */
        statistics::Vector badSpecBound;
        /** Branch Miss Prediction Bound */
        statistics::Vector branchMissPrediction;
        /** Machine clears */
        statistics::Formula machineClears;
        /** Backend Bound */
        statistics::Formula backendBound;
        /** Core Bound */
        statistics::Formula coreBound;
        /** Memory Bound */
        statistics::Formula memoryBound;
        /** L1 Bound */
        statistics::Formula l1Bound;
        /** L2 Bound */
        statistics::Formula l2Bound;
        /** L3 Bound */
        statistics::Formula l3Bound;
        /** Mem Bound */
        statistics::Formula memBound;
        /** store Bound */
        statistics::Formula storeBound;

        //number of integer register file accesses
        statistics::Scalar intRegfileReads;
        statistics::Scalar intRegfileWrites;
        //number of float register file accesses
        statistics::Scalar fpRegfileReads;
        statistics::Scalar fpRegfileWrites;
        //number of vector register file accesses
        mutable statistics::Scalar vecRegfileReads;
        statistics::Scalar vecRegfileWrites;
        //number of predicate register file accesses
        mutable statistics::Scalar vecPredRegfileReads;
        statistics::Scalar vecPredRegfileWrites;
        //number of CC register file accesses
        statistics::Scalar ccRegfileReads;
        statistics::Scalar ccRegfileWrites;
        //number of misc
        statistics::Scalar miscRegfileReads;
        statistics::Scalar miscRegfileWrites;
        statistics::Scalar lastCommitTick;
    } cpuStats;

  public:
    // hardware transactional memory
    void htmSendAbortSignal(ThreadID tid, uint64_t htm_uid,
                            HtmFailureFaultCause cause) override;

    // Legacy DiffTest register snapshot.
    void readGem5Regs(ThreadID tid) override;

    // RTL DiffTest hooks for commit, Sbuffer writes and traps.
    void rtlDifftestCommit(ThreadID tid, const DynInstPtr &inst);
    void rtlDifftestSbuffer(Addr address, const uint8_t *data,
                            const std::vector<bool> &enabled);
    // Only interrupts omit inst. Fetch faults supply a placeholder DynInst.
    void rtlDifftestTrap(ThreadID tid, Addr pc, uint64_t cause,
                         const DynInstPtr &inst = nullptr);

  private:
    void initRtlDifftest();
    rtl_difftest_state observeRtlDifftestState(ThreadID tid, Addr next_pc);

    // Preserve memory results across micro-ops until commit or a trap.
    struct
    {
        bool sc = false;
        bool scSuccess = false;
        bool mmio = false;
        uint32_t vecWrites = 0;
        std::vector<rtl_difftest_vec_store> vecStores;
    } pendingRtlDifftest;

    /** Value predictor */
    valuepred::VPUnit *valuePred;

  public:
    bool isValuePredictorEnabled() const { return valuePred != nullptr; }

    valuepred::VPUnit *getValuePredictor() const { return valuePred; }
};

} // namespace o3
} // namespace gem5

#endif // __CPU_O3_CPU_HH__
