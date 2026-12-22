/*
 * Copyright (c) 2010, 2016, 2021 ARM Limited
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

#ifndef __CPU_O3_DYN_INST_HH__
#define __CPU_O3_DYN_INST_HH__

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <deque>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "arch/riscv/zicfilp.hh"
#include "base/refcnt.hh"
#include "base/trace.hh"
#include "base/types.hh"
#include "config/gem5_enable_matrix.hh"
#include "config/the_isa.hh"
#include "cpu/checker/cpu.hh"
#include "cpu/exec_context.hh"
#include "cpu/exetrace.hh"
#include "cpu/inst_res.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/dyn_inst_xsmeta.hh"
#include "cpu/o3/lsq_unit.hh"

#if GEM5_ENABLE_MATRIX
#include "cpu/o3/matrix_pipeline.hh"

#endif
#include "cpu/o3/replay_events.hh"
#include "cpu/op_class.hh"
#include "cpu/reg_class.hh"
#include "cpu/static_inst.hh"
#include "cpu/translation.hh"
#include "cpu/valuepred/valuepred_metadata.hh"
#include "debug/CommitTrace.hh"
#include "debug/DecoupleBP.hh"
#include "debug/HtmCpu.hh"
#include "debug/LoadPipeline.hh"
#include "debug/RiscvMisc.hh"
#include "sim/cur_tick.hh"

namespace gem5
{

class Packet;

namespace o3
{

class IssueQue;
class InstructionQueue;

class DynInst : public ExecContext, public RefCounted
{
  private:
    DynInst(const StaticInstPtr &staticInst, const StaticInstPtr &macroop,
            InstSeqNum seq_num, CPU *cpu);

  public:
    // The list of instructions iterator type.
    typedef typename std::list<DynInstPtr>::iterator ListIt;

    struct Arrays
    {
        size_t numSrcs;
        size_t numDests;

        RegId *flatDestIdx;
        VirtRegId *destIdx;
        VirtRegId *prevDestIdx;
        VirtRegId *srcIdx;
        uint8_t *readySrcIdx;
    };

    static void *operator new(size_t count, Arrays &arrays);
    static void  operator delete(void* ptr);

    /** BaseDynInst constructor given a binary instruction. */
    DynInst(const Arrays &arrays, const StaticInstPtr &staticInst,
            const StaticInstPtr &macroop, InstSeqNum seq_num, CPU *cpu);

    DynInst(const Arrays &arrays, const StaticInstPtr &staticInst,
            const StaticInstPtr &macroop, const PCStateBase &pc,
            const PCStateBase &pred_pc, InstSeqNum seq_num, CPU *cpu);

    /** BaseDynInst constructor given a static inst pointer. */
    DynInst(const Arrays &arrays, const StaticInstPtr &_staticInst,
            const StaticInstPtr &_macroop);

    ~DynInst();

    /** Executes the instruction.*/
    Fault execute();

    /** Initiates the access.  Only valid for memory operations. */
    Fault initiateAcc();

    /** Completes the access.  Only valid for memory operations. */
    Fault completeAcc(PacketPtr pkt);

    // Turn a split store's original DynInst into the store-address uop.
    // RISC-V stores use src0 as the address base and src1 as the store data.
    // The address uop keeps src0 and drops the src1 dependency after the
    // store-data uop has copied it.
    void buildStoreAddrUop();

    // Create the store-data uop for a split store.  This must run before
    // buildStoreAddrUop(), while the original store still records src1's
    // renamed physical register and ready bit.
    DynInstPtr createStoreDataUop();

    /** The sequence number of the instruction. */
    InstSeqNum seqNum = 0;

    // Generation captured by FP scheduling, issue and completion records.
    uint64_t fpWakeAttempt = 0;

    /** Physical Hybrid ROB entry and slot; zero means not allocated. */
    uint64_t hybridEntryId = 0;
    bool hybridSlotIsFormer = true;

    /** The StaticInst used by this BaseDynInst. */
    const StaticInstPtr staticInst;

    /** the xs metadata for this instruction */
    const XsDynInstMetaPtr xsMeta;

    // One chain per source prevents an unrelated operand wake/cancel from
    // overwriting the address dependency. Populated only for IQ wakeups.
    std::vector<lldp::Chain> lldpInputs;
    lldp::Chain lldpChain;
    int lldpSource{-1};
    bool lldpIssued{false};
    bool lldpCounted{false};
    void selectLldpChain();


    /** Pointer to the Impl's CPU object. */
    CPU *cpu = nullptr;

    BaseCPU *getCpuPtr() { return cpu; }

    /** Pointer to the thread state. */
    ThreadState *thread = nullptr;

    /** The kind of fault this instruction has generated. */
    Fault fault = NoFault;

    /** First BadAddressError observed by this load, including prior attempts. */
    std::optional<Addr> badAddressPaddr;

    /** InstRecord that tracks this instructions. */
    Trace::InstRecord *traceData = nullptr;

    /** Whether this dynamic instruction is the last one in the trace stream. */
    bool lastTraceInstFlag = false;

  protected:
    enum Status
    {
        RobEntry,                /// Instruction is in the ROB
        LsqEntry,                /// Instruction is in the LSQ
        Completed,               /// Instruction has completed
        ResultReady,             /// Instruction has its result

        // scheduler state begin
        CanIssue,                /// Instruction can issue and execute
        MemDepSolved,            /// Memory dependencies are solved
        InReadyQue,              /// Instruction is in the ready queue
        Canceled,                /// Instruction is canceled
        Scheduled,               /// Instruction is scheduled
        ArbFailed,
        Issued,                  /// Instruction has issued
        // scheduler state end

        // load/store pipe state begin
        InPipe,
        CacheHit,
        WakeUpEarly,
        FullForward,
        LocalAccess,
        NeedReplay,
        SkipRawCheck,
        SkipFollowingPipe,

        // load/store pipe state end

        Executed,                /// Instruction has executed
        CanCommit,               /// Instruction can commit
        AtCommit,                /// Instruction has reached commit
        Committed,               /// Instruction has committed
        Squashed,                /// Instruction is squashed
        SquashedInIQ,            /// Instruction is squashed in the IQ
        SquashedInLSQ,           /// Instruction is squashed in the LSQ
        SquashedInROB,           /// Instruction is squashed in the ROB
        PinnedRegsRenamed,       /// Pinned registers are renamed
        PinnedRegsWritten,       /// Pinned registers are written back
        PinnedRegsSquashDone,    /// Regs pinning status updated after squash
        RecoverInst,             /// Is a recover instruction
        WfiPending,              /// Wait after architectural retirement
        BlockingInst,            /// Is a blocking instruction
        ThreadsyncWait,          /// Is a thread synchronization instruction
        SerializeBefore,         /// Needs to serialize on
                                 /// instructions ahead of it
        SerializeAfter,          /// Needs to serialize instructions behind it
        SerializeHandled,        /// Serialization has been handled
        RatSnapshotted,          /// Instruction owns a RAT checkpoint
        NumStatus
    };

    enum Flags
    {
        NotAnInst,
        TranslationStarted,
        TranslationCompleted,
        NormalLd,
        WaitingCacheRefill,
        HasPendingCacheReq,
        PossibleLoadViolation,
        HitExternalSnoop,
        EffAddrValid,
        RecordResult,
        LockedWriteSuccess,
        Predicate,
        MemAccPredicate,
        PredTaken,
        IsStrictlyOrdered,
        ReqMade,
        MemOpDone,
        VectorMemCrossCacheBlock,
        VectorMemCrossCacheBlockValid,
        HtmFromTransaction,
        IsEmptyMov,
        IsConstantFolded,
        ZicfilpLPADValid,
        ZicfilpHint,
        MaxFlags
    };

  public:
    enum class LoadPipeSource
    {
        IssueQueue,
        ReplayQueue,
        FastReplay
    };

  private:
    /* An amalgamation of a lot of boolean values into one */
    std::bitset<MaxFlags> instFlags;

    /** The status of this BaseDynInst.  Several bits can be set. */
    std::bitset<NumStatus> status;

#if GEM5_ENABLE_MATRIX
    MatrixDynInstState matrixState;

#endif
    /* replay type of this instruction */
    std::optional<LdStReplayType> replayType;
    std::bitset<LdStReplayTypeCount> replayFlags;

    LoadPipeSource loadPipeSource = LoadPipeSource::IssueQueue;

    bool _hasProducerStorePC = false;
    Addr _producerStorePC = 0;

#if GEM5_ENABLE_MATRIX
    void initMatrixInstInfo();

#endif
  protected:
    /** The result of the instruction; assumes an instruction can have many
     *  destination registers.
     */
    std::queue<InstResult> instResult;

    /** PC state for this instruction. */
    std::unique_ptr<PCStateBase> pc;

    /** Values to be written to the destination misc. registers. */
    std::vector<RegVal> _destMiscRegVal;

    /** Indexes of the destination misc. registers. They are needed to defer
     * the write accesses to the misc. registers until the commit stage, when
     * the instruction is out of its speculative state.
     */
    std::vector<short> _destMiscRegIdx;

    size_t _numSrcs;
    size_t _numDests;

    // Flattened register index of the destination registers of this
    // instruction.
    RegId *_flatDestIdx;

    // Physical register index of the destination registers of this
    // instruction.
    VirtRegId *_destIdx;

    // Physical register index of the previous producers of the
    // architected destinations.
    VirtRegId *_prevDestIdx;

    // Physical register index of the source registers of this instruction.
    VirtRegId *_srcIdx;

    // Whether or not the source register is ready, one bit per register.
    uint8_t *_readySrcIdx;

    uint8_t amoOldGoldenValue[16];

  public:
    size_t numSrcs() const { return _numSrcs; }
    size_t numDests() const { return _numDests; }

    // Returns the flattened register index of the idx'th destination
    // register.
    const RegId &
    flattenedDestIdx(int idx) const
    {
        return _flatDestIdx[idx];
    }

    // Flattens a destination architectural register index into a logical
    // index.
    void
    flattenedDestIdx(int idx, const RegId &reg_id)
    {
        _flatDestIdx[idx] = reg_id;
    }

    // Returns the physical register index of the idx'th destination
    // register.
    PhysRegIdPtr
    renamedDestIdx(int idx) const
    {
        return _destIdx[idx].PhyReg();
    }

    VirtRegId
    extRenamedDestIdx(int idx) const
    {
        return _destIdx[idx];
    }

    // Set the renamed dest register id.
    void
    renamedDestIdx(int idx, VirtRegId phys_reg_id)
    {
        _destIdx[idx] = phys_reg_id;
    }

    // Returns the physical register index of the previous physical
    // register that remapped to the same logical register index.
    VirtRegId
    prevDestIdx(int idx) const
    {
        return _prevDestIdx[idx];
    }

    // Set the previous renamed dest register id.
    void
    prevDestIdx(int idx, VirtRegId phys_reg_id)
    {
        _prevDestIdx[idx] = phys_reg_id;
    }

    // Returns the physical register index of the i'th source register.
    PhysRegIdPtr
    renamedSrcIdx(int idx) const
    {
        return _srcIdx[idx].PhyReg();
    }

    VirtRegId
    extRenamedSrcIdx(int idx) const
    {
        return _srcIdx[idx];
    }

    void
    renamedSrcIdx(int idx, VirtRegId phys_reg_id)
    {
        _srcIdx[idx] = phys_reg_id;
    }

    // after dispatch, it's status was speculative
    bool
    readySrcIdx(int idx) const
    {
        uint8_t &byte = _readySrcIdx[idx / 8];
        return bits(byte, idx % 8);
    }

    void
    readySrcIdx(int idx, bool ready)
    {
        uint8_t &byte = _readySrcIdx[idx / 8];
        replaceBits(byte, idx % 8, ready ? 1 : 0);
    }

    void
    setProducerStorePC(Addr pc)
    {
        _hasProducerStorePC = true;
        _producerStorePC = pc;
    }

    bool hasProducerStorePC() const { return _hasProducerStorePC; }
    Addr producerStorePC() const { return _producerStorePC; }

    void clearProducerStorePC()
    {
        _hasProducerStorePC = false;
        _producerStorePC = 0;
    }

    /** The thread this instruction is from. */
    ThreadID threadNumber = 0;

    /** Iterator pointing to this BaseDynInst in the list of all insts. */
    ListIt instListIt;

    ////////////////////// Branch Data ///////////////
    /** Predicted PC state after this instruction. */
    std::unique_ptr<PCStateBase> predPC;

    Addr fallThruPC;

    // Fetch-side RISC-V predecode has checked this instruction. Decode must
    // not re-run its frontend redirect checks for it.
    bool predecodeChecked = false;

    /** ftqId is used for squashing and committing */
    /** The fetch stream queue ID of the instruction. */
    unsigned ftqId;
    /** The number of loop iteration within an fsq entry of the instruction. */
    unsigned loopIteration;

    /** The Macroop if one exists */
    const StaticInstPtr macroop;

    /** How many source registers are ready. */
    uint8_t readyRegs = 0;

  public:
    /////////////////////// Load Store Data //////////////////////
    /** The effective virtual address (lds & stores only). */
    Addr effAddr = 0;

    /** The effective physical address. */
    Addr physEffAddr = 0;

    /** The memory request flags (from translation). */
    unsigned memReqFlags = 0;

    /** The size of the request */
    unsigned effSize = 0;

    /** Pointer to the data for the memory access. */
    uint8_t *memData = nullptr;

    /** Load queue index. */
    ssize_t lqIdx = -1;
    typename LSQUnit::LQIterator lqIt;

    /** Store queue index. */
    ssize_t sqIdx = -1;
    typename LSQUnit::SQIterator sqIt;

    /** PHAST metadata carried by each load. */
    struct MemDepInfo
    {
        /** Store this load received forwarded data from, if any. */
        InstSeqNum forwardedFrom = 0;

        /** Store-load violation training target. */
        InstSeqNum violatingStoreSeqNum = 0;
        Addr violatingStorePC = 0;

        /** Zero-based distance from the load to the violating older store. */
        std::ptrdiff_t storeQueueDistance = -1;

        /** Store addresses/sizes used to validate an MDP prediction. */
        std::pair<Addr, Addr> predStoreAddrs = {0, 0};
        std::pair<unsigned, unsigned> predStoreSizes = {0, 0};

        /** PHAST table metadata used for confidence updates. */
        unsigned predBranchHistLength = 0;
        uint64_t predictorHash = 0;

        /** True when this load received a valid concrete MDP prediction. */
        bool predicted = false;

        /** True after the RAW violation has been counted once. */
        bool violationCounted = false;

        /** True when a RAW violation is deferred until Commit. */
        bool violationPending = false;

        /** True after the RAW violation has trained PHAST once. */
        bool violationTrained = false;
    } memDepInfo;

    /** Predicted producing stores (for replay-based MDP). */
    std::vector<InstSeqNum> mdpProducingStores;

    /** Whether this load is predicted to strictly wait for prior store addrs. */
    bool mdpPredStrictWait = false;

    std::unique_ptr<ScalarLoadSnapshot> loadSnapshot;

    /** Performance signature accumulated for Timing Event Attribution. */
    uint16_t teaPsv = 0;

    int pf_source  = -1; // if load cache line is prefetched

    // MLP predictor: frontend prediction results
    bool mlpPredictionMade = false;
    bool mlpPredictedLongLatency = false;
    uint32_t mlpPredictedDistance = 0;
    bool mlpDistanceValid = false;
    bool mlpDistanceSnapshotLocked = false;
    Addr mlpLoadPC = 0;
    bool mlpLoadPCValid = false;

    // MLP predictor: actual outcome (set by IEW writebackInsts)
    bool longLatencyLoad = false;

    /// Cache access depth for MLP predictor
    /// Records the deepest cache level accessed by this load
    int cacheAccessDepth = 0;
    /////////////////////// TLB Miss //////////////////////
    /**
     * Saved memory request (needed when the DTB address translation is
     * delayed due to a hw page table walk).
     */
    LSQ::LSQRequest *savedRequest = nullptr;

    /**
     * Saved Cache miss memory request
     */
    LSQ::LSQRequest *pendingCacheReq = nullptr;

    /////////////////////// Checker //////////////////////
    // Need a copy of main request pointer to verify on writes.
    RequestPtr reqToVerify;

    IssueQue* issueQue = nullptr;
    InstructionQueue* instQueue = nullptr;
    int issueportid = -1;
    int iqtag = -1;

    // Cached semantic latency for a dynamic floating-point divide.  The
    // value is computed after the renamed source operands are available and
    // reused by issue-port arbitration, execution, and wakeup scheduling.
    mutable int fdivLatency = -1;

    int getFdivLatency() const { return fdivLatency; }
    void setFdivLatency(int latency) const { fdivLatency = latency; }

  public:
    /** Records changes to result? */
    void recordResult(bool f) { instFlags[RecordResult] = f; }

    /** Is the locked write success */
    bool lockedWriteSuccess() const { return instFlags[LockedWriteSuccess]; }
    void lockedWriteSuccess(bool b) { instFlags[LockedWriteSuccess] = b; }

    /** Is the effective virtual address valid. */
    bool effAddrValid() const { return instFlags[EffAddrValid]; }
    void effAddrValid(bool b) { instFlags[EffAddrValid] = b; }

    /** Whether or not the memory operation is done. */
    bool memOpDone() const { return instFlags[MemOpDone]; }
    void memOpDone(bool f) { instFlags[MemOpDone] = f; }

    bool vectorMemCrossCacheBlock() const
    {
        return instFlags[VectorMemCrossCacheBlock];
    }

    bool vectorMemCrossCacheBlockValid() const
    {
        return instFlags[VectorMemCrossCacheBlockValid];
    }

    bool notAnInst() const { return instFlags[NotAnInst]; }
    void setNotAnInst() { instFlags[NotAnInst] = true; }

    void setEmptyMov() { instFlags[IsEmptyMov] = true; }

    void setConstantFolded() { instFlags[IsConstantFolded] = true; }

    ////////////////////////////////////////////
    //
    // INSTRUCTION EXECUTION
    //
    ////////////////////////////////////////////

    void
    demapPage(Addr vaddr, uint64_t asn) override
    {
        cpu->demapPage(vaddr, asn);
    }

    void updateVectorMemCrossCacheBlock(
            Addr addr, unsigned size, const std::vector<bool> &byte_enable);

    Fault initiateMemRead(Addr addr, unsigned size, Request::Flags flags,
            const std::vector<bool> &byte_enable) override;

    Fault initiateMemMgmtCmd(Request::Flags flags) override;

    Fault writeMem(uint8_t *data, unsigned size, Addr addr,
                   Request::Flags flags, uint64_t *res,
                   const std::vector<bool> &byte_enable) override;

    Fault initiateMemAMO(Addr addr, unsigned size, Request::Flags flags,
                         AtomicOpFunctorPtr amo_op) override;

    /** True if the DTB address translation has started. */
    bool translationStarted() const { return instFlags[TranslationStarted]; }
    void translationStarted(bool f) { instFlags[TranslationStarted] = f; }

    /** True if the DTB address translation has completed. */
    bool
    translationCompleted() const
    {
        return instFlags[TranslationCompleted];
    }
    void translationCompleted(bool f) { instFlags[TranslationCompleted] = f; }


    void setNormalLd(bool t) { instFlags[NormalLd] = t; }

    bool isNormalLd() const
    {
        return instFlags[NormalLd];
    }

    /** True if this address was found to match a previous load and they issued
     * out of order. If that happend, then it's only a problem if an incoming
     * snoop invalidate modifies the line, in which case we need to squash.
     * If nothing modified the line the order doesn't matter.
     */
    bool
    possibleLoadViolation() const
    {
        return instFlags[PossibleLoadViolation];
    }
    void
    possibleLoadViolation(bool f)
    {
        instFlags[PossibleLoadViolation] = f;
    }

    /** True if the address hit a external snoop while sitting in the LSQ.
     * If this is true and a older instruction sees it, this instruction must
     * reexecute
     */
    bool hitExternalSnoop() const { return instFlags[HitExternalSnoop]; }
    void hitExternalSnoop(bool f) { instFlags[HitExternalSnoop] = f; }

    /**
     * Returns true if the DTB address translation is being delayed due to a hw
     * page table walk.
     */
    bool
    isTranslationDelayed() const
    {
        return (translationStarted() && !translationCompleted());
    }

  public:
#ifdef DEBUG
    void dumpSNList();
#endif


    int32_t operWid() const { return staticInst->operWid(); }

    /** Renames a destination register to a physical register.  Also records
     *  the previous physical register that the logical register mapped to.
     */
    void
    renameDestReg(int idx, VirtRegId renamed_dest,
                  VirtRegId previous_rename)
    {
        renamedDestIdx(idx, renamed_dest);
        prevDestIdx(idx, previous_rename);
        if (renamed_dest.PhyReg()->isPinned())
            setPinnedRegsRenamed();
    }

    /** Renames a source logical register to the physical register which
     *  has/will produce that logical register's result.
     *  @todo: add in whether or not the source register is ready.
     */
    void
    renameSrcReg(int idx, VirtRegId renamed_src)
    {
        renamedSrcIdx(idx, renamed_src);
    }

    bool isDependentOn(const DynInstPtr &other) const;

    /** Dumps out contents of this BaseDynInst. */
    void dump();

    /** Dumps out contents of this BaseDynInst into given string. */
    void dump(std::string &outstring);

    /** Read this CPU's ID. */
    int cpuId() const { return cpu->cpuId(); }

    /** Read this CPU's Socket ID. */
    uint32_t socketId() const { return cpu->socketId(); }

    /** Read this CPU's data requestor ID */
    RequestorID requestorId() const { return cpu->dataRequestorId(); }

    /** Read this context's system-wide ID **/
    ContextID contextId() const { return thread->contextId(); }

    /** Returns the fault type. */
    Fault getFault() const { return fault; }
    /** TODO: This I added for the LSQRequest side to be able to modify the
     * fault. There should be a better mechanism in place. */
    Fault& getFault() { return fault; }

    bool faulted() const { return fault != NoFault; }

    /** Checks whether or not this instruction has had its branch target
     *  calculated yet.  For now it is not utilized and is hacked to be
     *  always false.
     *  @todo: Actually use this instruction.
     */
    bool doneTargCalc() { return false; }

    /** Set the predicted target of this current instruction. */
    void setPredTarg(const PCStateBase &pred_pc) { set(predPC, pred_pc); }

    const PCStateBase &readPredTarg() { return *predPC; }

    /** Returns whether the instruction was predicted taken or not. */
    bool readPredTaken() { return instFlags[PredTaken]; }

    void setPredecodeChecked() { predecodeChecked = true; }
    bool isPredecodeChecked() const
    {
        return predecodeChecked;
    }

    void
    setPredTaken(bool predicted_taken)
    {
        instFlags[PredTaken] = predicted_taken;
    }

    // ---- Trace branch/control-flow ground-truth (used by Decode/EXE in trace mode)
    bool traceBranchInfoValid = false;
    bool traceBranchTakenValue = false;
    bool traceBranchHasTargetValue = false;
    Addr traceBranchTargetValue = 0;
    Addr traceBranchNextPCValue = 0;
    // trace 侧标记该指令是否触发非普通顺序的控制流改变（例如 trap/异常）。
    bool traceCtrlFlowChangeValue = false;
    bool traceIsCondValue = false;
    bool traceIsCallValue = false;
    bool traceIsReturnValue = false;
    bool traceIsIndirectValue = false;

    void clearTraceBranchInfo()
    {
        traceBranchInfoValid = false;
        traceBranchTakenValue = false;
        traceBranchHasTargetValue = false;
        traceBranchTargetValue = 0;
        traceBranchNextPCValue = 0;
        traceCtrlFlowChangeValue = false;
        traceIsCondValue = false;
        traceIsCallValue = false;
        traceIsReturnValue = false;
        traceIsIndirectValue = false;
    }

    void setTraceBranchInfo(bool taken, bool hasTarget, Addr branchTarget,
                            Addr fallthrough)
    {
        traceBranchInfoValid = true;
        traceBranchTakenValue = taken;
        traceBranchHasTargetValue = hasTarget;
        traceBranchTargetValue = hasTarget ? branchTarget : 0;
        traceBranchNextPCValue = taken ?
            (hasTarget ? branchTarget : fallthrough) :
            fallthrough;
    }

    void setTraceCtrlFlowChange(bool hasCtrlFlowChange)
    {
        traceCtrlFlowChangeValue = hasCtrlFlowChange;
    }
    void setTraceIsCond(bool v) { traceIsCondValue = v; }
    void setTraceIsCall(bool v) { traceIsCallValue = v; }
    void setTraceIsReturn(bool v) { traceIsReturnValue = v; }
    void setTraceIsIndirect(bool v) { traceIsIndirectValue = v; }

    bool hasTraceBranchInfo() const { return traceBranchInfoValid; }
    bool traceBranchTaken() const { return traceBranchInfoValid && traceBranchTakenValue; }
    bool traceBranchHasTarget() const { return traceBranchInfoValid && traceBranchHasTargetValue; }
    Addr traceBranchTarget() const { return traceBranchHasTargetValue ? traceBranchTargetValue : 0; }
    Addr traceBranchNextPC() const { return traceBranchInfoValid ? traceBranchNextPCValue : 0; }
    bool hasTraceCtrlFlowChange() const { return traceCtrlFlowChangeValue; }
    bool traceIsCond() const { return traceBranchInfoValid && traceIsCondValue; }
    bool traceIsCall() const { return traceIsCallValue; }
    bool traceIsReturn() const { return traceIsReturnValue; }
    bool traceIsIndirect() const { return traceIsIndirectValue; }

    // Cached hot trace metadata to avoid per-instruction metadata lookups
    // in Execute, LSQ, and Commit.
    uint64_t traceRecordIndexValue = 0;
    Addr traceMetaPCValue = 0;
    Addr traceCtrlFlowTargetValue = 0;
    Addr traceFirstLoadAddrValue = 0;
    Addr traceFirstStoreAddrValue = 0;
    uint64_t traceFirstLoadValueData = 0;
    bool traceMetaBoundFlag = false;
    bool traceMetaValidFlag = false;
    bool traceMetaCtrlFlowChangeFlag = false;
    bool traceFirstLoadValueValid = false;
    uint8_t traceInstTypeRawValue = 11; // TraceInstruction::InstType::UNDEFINED
    uint8_t traceInstSizeBytesValue = 4;

    void setTraceMetadataCache(uint64_t record_idx, Addr meta_pc,
                               bool meta_valid, uint8_t inst_type_raw,
                               uint8_t inst_size_bytes,
                               bool meta_ctrl_flow_change,
                               Addr ctrl_flow_target,
                               Addr first_load_addr, Addr first_store_addr,
                               bool has_load_val, uint64_t first_load_val)
    {
        traceRecordIndexValue = record_idx;
        traceMetaPCValue = meta_pc;
        traceCtrlFlowTargetValue = ctrl_flow_target;
        traceFirstLoadAddrValue = first_load_addr;
        traceFirstStoreAddrValue = first_store_addr;
        traceFirstLoadValueData = first_load_val;
        traceMetaBoundFlag = true;
        traceMetaValidFlag = meta_valid;
        traceMetaCtrlFlowChangeFlag = meta_ctrl_flow_change;
        traceFirstLoadValueValid = has_load_val;
        traceInstTypeRawValue = inst_type_raw;
        traceInstSizeBytesValue = inst_size_bytes;
    }

    void copyTraceMetadataCacheFrom(const DynInst &src)
    {
        traceRecordIndexValue = src.traceRecordIndexValue;
        traceMetaPCValue = src.traceMetaPCValue;
        traceCtrlFlowTargetValue = src.traceCtrlFlowTargetValue;
        traceFirstLoadAddrValue = src.traceFirstLoadAddrValue;
        traceFirstStoreAddrValue = src.traceFirstStoreAddrValue;
        traceFirstLoadValueData = src.traceFirstLoadValueData;
        traceMetaBoundFlag = src.traceMetaBoundFlag;
        traceMetaValidFlag = src.traceMetaValidFlag;
        traceMetaCtrlFlowChangeFlag = src.traceMetaCtrlFlowChangeFlag;
        traceFirstLoadValueValid = src.traceFirstLoadValueValid;
        traceInstTypeRawValue = src.traceInstTypeRawValue;
        traceInstSizeBytesValue = src.traceInstSizeBytesValue;
    }

    bool hasTraceMetadata() const { return traceMetaBoundFlag; }
    bool hasTraceMetaValid() const { return traceMetaValidFlag; }
    bool hasTraceMetaCtrlFlowChange() const { return traceMetaCtrlFlowChangeFlag; }
    uint64_t getTraceRecordIndex() const { return traceRecordIndexValue; }
    Addr getTraceMetaPC() const { return traceMetaPCValue; }
    uint8_t getTraceInstTypeRaw() const { return traceInstTypeRawValue; }
    uint8_t getTraceInstSizeBytes() const { return traceInstSizeBytesValue; }
    Addr getTraceCtrlFlowTarget() const { return traceCtrlFlowTargetValue; }
    Addr getTraceFirstLoadAddr() const { return traceFirstLoadAddrValue; }
    Addr getTraceFirstStoreAddr() const { return traceFirstStoreAddrValue; }
    bool hasTraceFirstLoadValue() const { return traceFirstLoadValueValid; }
    uint64_t getTraceFirstLoadValue() const { return traceFirstLoadValueData; }

    // 标记并查询该动态指令是否对应 trace 流中的最后一条，用于
    // 在 commit 阶段识别“最后一条 trace 指令已提交”，实现自然退出。
    void setLastTraceInst(bool v) { lastTraceInstFlag = v; }
    bool isLastTraceInst() const { return lastTraceInstFlag; }

    /** Returns whether the instruction mispredicted. */
    bool
    mispredicted()
    {
        std::unique_ptr<PCStateBase> next_pc(pc->clone());
        staticInst->advancePC(*next_pc);
        DPRINTF(DecoupleBP, "check misprediction next pc=%s and pred pc=%s\n",
                *next_pc, *predPC);
        return *next_pc != *predPC;
    }

    //
    //  Instruction types.  Forward checks to StaticInst object.
    //
    bool isSplitStoreAddr()   const { return staticInst->isSplitStoreAddr(); }
    bool isSplitStoreData() const { return opClass() == StoreDataOp; }
    bool isFusion()       const { return staticInst->isFusion(); }
    bool isNop()          const { return staticInst->isNop(); }
    bool isMemRef()       const { return staticInst->isMemRef(); }
    bool isLoad()         const { return staticInst->isLoad(); }
    bool isHInst()        const { return staticInst->isHInst(); }
    bool isStore()        const { return staticInst->isStore(); }
    bool isAtomic()       const { return staticInst->isAtomic(); }
    bool isLoadReserved() const { return staticInst->isLoadReserved(); }
    bool isStoreConditional() const
    { return staticInst->isStoreConditional(); }
    bool isInstPrefetch() const { return staticInst->isInstPrefetch(); }
    bool isDataPrefetch() const { return staticInst->isDataPrefetch(); }
    bool isInteger()      const { return staticInst->isInteger(); }
    bool isFloating()     const { return staticInst->isFloating(); }
    bool isVector()       const { return staticInst->isVector(); }
#if GEM5_ENABLE_MATRIX
    bool isMatrixInst()   const { return matrixState.matrixInst.valid; }
#endif

    /** TEA hooks are called only when CPU::getTea() is non-null. */
    void teaSetEvent(TeaEvent::Event event);
    uint16_t teaPSV() const { return teaPsv; }
    std::array<DynInst *, 2> teaFusionMembers() const;
    const DynInst *teaFirstMember() const;

    bool isControl()      const
    {
        return traceBranchInfoValid || staticInst->isControl();
    }
    bool isCall()         const
    {
        return traceBranchInfoValid ? traceIsCallValue : staticInst->isCall();
    }
    bool isReturn()       const
    {
        return traceBranchInfoValid ?
            traceIsReturnValue : staticInst->isReturn();
    }
    bool isDirectCtrl()   const
    {
        return traceBranchInfoValid ?
            !traceIsIndirectValue : staticInst->isDirectCtrl();
    }
    bool isIndirectCtrl() const
    {
        return traceBranchInfoValid ?
            traceIsIndirectValue : staticInst->isIndirectCtrl();
    }
    bool isCondCtrl()     const
    {
        return traceBranchInfoValid ?
            traceIsCondValue : staticInst->isCondCtrl();
    }
    bool isUncondCtrl()   const
    {
        return traceBranchInfoValid ?
            !traceIsCondValue : staticInst->isUncondCtrl();
    }
    bool isSerializing()  const { return staticInst->isSerializing(); }
    bool isMov()          const { return staticInst->isMov(); }
    bool isAddImm()       const { return staticInst->isAddImm(); }
    bool isEliminated() const
    {
        return instFlags[IsEmptyMov] || instFlags[IsConstantFolded];
    }
    bool
    isSerializeBefore() const
    {
        return staticInst->isSerializeBefore() || status[SerializeBefore];
    }
    bool
    isSerializeAfter() const
    {
        return staticInst->isSerializeAfter() || status[SerializeAfter];
    }
    bool isSquashAfter() const { return staticInst->isSquashAfter(); }
    bool isFullMemBarrier()   const { return staticInst->isFullMemBarrier(); }
    bool isReadBarrier() const { return staticInst->isReadBarrier(); }
    bool isWriteBarrier() const { return staticInst->isWriteBarrier(); }
    bool isNonSpeculative() const { return staticInst->isNonSpeculative(); }
    bool isUpdateVsstatusSd() const {return staticInst->isUpdateVsstatusSd(); }
    bool isUpdateMstatusSd() const {return staticInst->isUpdateMstatusSd(); }
    bool isQuiesce() const { return staticInst->isQuiesce(); }
    bool isUnverifiable() const { return staticInst->isUnverifiable(); }
    bool isSyscall() const { return staticInst->isSyscall(); }
    bool isMacroop() const { return staticInst->isMacroop(); }
    bool isMicroop() const { return staticInst->isMicroop(); }
    bool isDelayedCommit() const { return staticInst->isDelayedCommit(); }
    bool isLastMicroop() const { return staticInst->isLastMicroop(); }
    bool isFirstMicroop() const { return staticInst->isFirstMicroop(); }
    // hardware transactional memory
    bool isHtmStart() const { return staticInst->isHtmStart(); }
    bool isHtmStop() const { return staticInst->isHtmStop(); }
    bool isHtmCancel() const { return staticInst->isHtmCancel(); }
    bool isHtmCmd() const { return staticInst->isHtmCmd(); }
#if GEM5_ENABLE_MATRIX
    MatrixDynInstState &matrixData() { return matrixState; }
    const MatrixDynInstState &matrixData() const
    { return matrixState; }
#endif

    uint64_t
    getHtmTransactionUid() const override
    {
        assert(instFlags[HtmFromTransaction]);
        return htmUid;
    }

    uint64_t
    newHtmTransactionUid() const override
    {
        panic("Not yet implemented\n");
        return 0;
    }

    bool
    inHtmTransactionalState() const override
    {
        return instFlags[HtmFromTransaction];
    }

    uint64_t
    getHtmTransactionalDepth() const override
    {
        if (inHtmTransactionalState())
            return htmDepth;
        else
            return 0;
    }

    void
    setHtmTransactionalState(uint64_t htm_uid, uint64_t htm_depth)
    {
        instFlags.set(HtmFromTransaction);
        htmUid = htm_uid;
        htmDepth = htm_depth;
    }

    void
    clearHtmTransactionalState()
    {
        if (inHtmTransactionalState()) {
            DPRINTF(HtmCpu,
                "clearing instuction's transactional state htmUid=%u\n",
                getHtmTransactionUid());

            instFlags.reset(HtmFromTransaction);
            htmUid = -1;
            htmDepth = 0;
        }
    }

    /** Temporarily sets this instruction as a serialize before instruction. */
    void setSerializeBefore() { status.set(SerializeBefore); }

    /** Clears the serializeBefore part of this instruction. */
    void clearSerializeBefore() { status.reset(SerializeBefore); }

    /** Checks if this serializeBefore is only temporarily set. */
    bool isTempSerializeBefore() { return status[SerializeBefore]; }

    /** Temporarily sets this instruction as a serialize after instruction. */
    void setSerializeAfter() { status.set(SerializeAfter); }

    /** Clears the serializeAfter part of this instruction.*/
    void clearSerializeAfter() { status.reset(SerializeAfter); }

    /** Sets the serialization part of this instruction as handled. */
    void setSerializeHandled() { status.set(SerializeHandled); }

    /** Checks if the serialization part of this instruction has been
     *  handled.  This does not apply to the temporary serializing
     *  state; it only applies to this instruction's own permanent
     *  serializing state.
     */
    bool isSerializeHandled() { return status[SerializeHandled]; }

    /** Returns whether the instruction owns a RAT checkpoint. */
    bool isRatSnapshotted() const { return status[RatSnapshotted]; }
    /** Records that the instruction owns a RAT checkpoint. Does not capture
     *  any alias-table state; it only marks the instruction so the ROB can
     *  find the nearest checkpoint during a squash. */
    void setRatSnapshotted() { status.set(RatSnapshotted); }
    /** Clears the RAT-checkpoint mark. */
    void clearRatSnapshotted() { status.reset(RatSnapshotted); }

    /** Returns the opclass of this instruction. */
    OpClass opClass() const { return staticInst->opClass(); }

    /** Returns the branch target address. */
    std::unique_ptr<PCStateBase>
    branchTarget() const
    {
        if (traceBranchHasTarget()) {
            // The trace-recorded destination is authoritative, including for a
            // not-taken branch: BranchOutcome::target must stay the control-flow
            // destination, not the selected next PC.
            return std::make_unique<TheISA::PCState>(traceBranchTarget());
        }
        if (traceBranchInfoValid) {
            // No recorded target, so the encoding is the only other source --
            // and a synthetic trace encoding need not be a PC-relative branch
            // (a compressed CALL_DIRECT becomes c.nop on RV64, and several
            // uncompressible forms fall back to nops), where
            // StaticInst::branchTarget() panics. The trace next PC is the
            // ground truth for the fetch/decode consumers here.
            return std::make_unique<TheISA::PCState>(traceBranchNextPC());
        }
        return staticInst->branchTarget(*pc);
    }

    // Zicfilp: Decode decides whether this AUIPC x0 uses x7. The cached
    // StaticInst and the operand storage allocated at Fetch stay unchanged.
    void
    setZicfilpLPAD(bool valid)
    {
        instFlags[ZicfilpLPADValid] = valid;
        instFlags[ZicfilpHint] = !valid;
    }

    bool zicfilpLPADValid() const { return instFlags[ZicfilpLPADValid]; }

    /** Returns the number of source registers. */
    size_t numSrcRegs() const { return instFlags[ZicfilpHint] ? 0 : numSrcs(); }

    /** Returns the number of destination registers. */
    size_t numDestRegs() const { return numDests(); }

    // Destination mappings cached at Rename input, or counted during renaming
    // when the single-thread RAB has unlimited capacity.
    unsigned rabMappings = 0;

    size_t
    numDestRegs(RegClassType type) const
    {
        return staticInst->numDestRegs(type);
    }

    /** Returns the logical register index of the i'th destination register. */
    const RegId& destRegIdx(int i) const { return staticInst->destRegIdx(i); }

    /** Returns the logical register index of the i'th source register. */
    const RegId& srcRegIdx(int i) const { return staticInst->srcRegIdx(i); }

    uint64_t getAmoOldGoldenValue() const { return *(const uint64_t *)amoOldGoldenValue; }

    void *getAmoOldGoldenValuePtr() { return (void *) &amoOldGoldenValue; }

    /** Return the size of the instResult queue. */
    uint8_t resultSize() { return instResult.size(); }

    /** Pops a result off the instResult queue.
     * If the result stack is empty, return the default value.
     * */
    InstResult
    popResult(InstResult dflt=InstResult())
    {
        if (!instResult.empty()) {
            InstResult t = instResult.front();
            instResult.pop();
            return t;
        }
        return dflt;
    }

    InstResult getResult(InstResult dflt = InstResult())
    {
        if (!instResult.empty()) {
            InstResult t = instResult.front();
            return t;
        }
        return dflt;
    }

    /** Pushes a result onto the instResult queue. */
    /** @{ */
    template<typename T>
    void
    setResult(T &&t)
    {
        if (instFlags[RecordResult]) {
            instResult.emplace(std::forward<T>(t));
        }
    }
    /** @} */

    /** Records that one of the source registers is ready. */
    void markSrcRegReady();

    /** Marks a specific register as ready. */
    void markSrcRegReady(RegIndex src_idx);

    void clearSrcRegReady(RegIndex src_idx);

    uint8_t getNumSrcRegReady() { return readyRegs; }

    void resetNumSrcRegReady(uint8_t n);

    /** Sets this instruction as completed. */
    void setCompleted() { status.set(Completed); }

    /** Returns whether or not this instruction is completed. */
    bool isCompleted() const { return status[Completed]; }

    /** Marks the result as ready. */
    void setResultReady() { status.set(ResultReady); }

    /** Returns whether or not the result is ready. */
    bool isResultReady() const { return status[ResultReady]; }

    /** Sets this instruction as ready to issue. */
    void setCanIssue() { status.set(CanIssue); }

    /** Returns whether or not this instruction is ready to issue. */
    bool readyToIssue() const { return status[CanIssue]; }

    /** Clears this instruction being able to issue. */
    void clearCanIssue() { status.reset(CanIssue); }

    // mem only, dependencies was solved
    void setMemDepDone() { status.set(MemDepSolved); }

    bool memDepSolved() const { return status[MemDepSolved]; }

    void setWriteback() { issueQue = nullptr; issueportid = -1; }

    /** Scheduler state begin */

    void setInReadyQ() { status.set(InReadyQue); }

    // leave readyQ and already to schedule
    void clearInReadyQ() { status.reset(InReadyQue); }

    bool inReadyQ() const { return status[InReadyQue]; }

    // cancled
    void setCancel() { status.set(Canceled); }

    void clearCancel() { status.reset(Canceled); }

    bool canceled() const { return status[Canceled]; }

    void setScheduled() { status.set(Scheduled); }

    void clearScheduled() { status.reset(Scheduled); }

    bool isScheduled() const { return status[Scheduled]; }

    // schedule failed
    void setArbFailed() { status.set(ArbFailed); }

    void clearArbFailed() { status.reset(ArbFailed); }

    bool arbFailed() const { return status[ArbFailed]; }

    /** leave issueStage and goto FuncUnits */
    void setIssued() { status.set(Issued); }

    bool isIssued() const { return status[Issued]; }

    /** Scheduler state end */


    /** load/store pipe state begin */

    void beginPipelining() {
                status &= ~(
                    (1 << CacheHit) |
                    (1 << WakeUpEarly) |
                    (1 << FullForward) |
                    (1 << LocalAccess) |
                    (1 << NeedReplay) |
                    (1 << SkipFollowingPipe));
        status.set(InPipe);
        clearReplayType();
        clearReplayFlags();
    }

    void endPipelining() {
        status.reset(InPipe);
    }

    bool inPipe() const { return status[InPipe]; }

    void setCacheHit() { status.set(CacheHit); }
    bool cacheHit() const { return status[CacheHit]; }

    void setReplay(LdStReplayType type) {
        markReplayFlag(type);
        setNeedReplay();
        replayType = type;
    }
    std::optional<LdStReplayType> getReplayType() const {
        return replayType;
    }
    void clearReplayType() { replayType.reset(); }
    void clearReplayFlags() { replayFlags.reset(); }
    void markReplayFlag(LdStReplayType type) {
        replayFlags.set(static_cast<size_t>(type));
    }
    bool hasReplayFlag(LdStReplayType type) const {
        return replayFlags.test(static_cast<size_t>(type));
    }
    std::optional<LdStReplayType> selectReplayTypeFromFlags() const {
        auto rtlReplayPriority = [](LdStReplayType type) -> int {
            switch (type) {
              case LdStReplayType::MdpAddrReplay:
                return 2;  // C_MA
              case LdStReplayType::TLBMissReplay:
                return 3;  // C_TM
              case LdStReplayType::STLFReplay:
                return 4;  // C_FF
              case LdStReplayType::CacheBlockedReplay:
              case LdStReplayType::MshrAliasFailReplay:
              case LdStReplayType::HitInWriteBufferReplay:
              case LdStReplayType::MshrArbFailReplay:
                return 5;  // C_DR
              case LdStReplayType::CacheMissReplay:
                return 6;  // C_DM
              case LdStReplayType::BankConflictReplay:
                return 8;  // C_BC
              case LdStReplayType::RARReplay:
                return 9;  // C_RAR
              case LdStReplayType::RAWReplay:
                return 10; // C_RAW
              case LdStReplayType::NukeReplay:
                return 11; // C_NK
              default:
                return 100 + static_cast<int>(type);
            }
        };

        std::optional<LdStReplayType> selected;
        int bestPriority = 1000;
        for (int i = 0; i < LdStReplayTypeCount; ++i) {
            auto type = static_cast<LdStReplayType>(i);
            if (!replayFlags.test(i)) {
                continue;
            }

            const int priority = rtlReplayPriority(type);
            if (!selected || priority < bestPriority) {
                selected = type;
                bestPriority = priority;
            }
        }

        if (selected) {
            return selected;
        }

        return {};
    }

    bool finalizeReplayTypeFromFlags() {
        auto selected = selectReplayTypeFromFlags();
        if (!selected) {
            return false;
        }

        replayType = *selected;
        status.set(NeedReplay);
        return true;
    }

    void setLoadPipeSource(LoadPipeSource source) { loadPipeSource = source; }
    LoadPipeSource getLoadPipeSource() const { return loadPipeSource; }

    // only can be set once!!!
    void setNeedReplay() {
        assert(!status[NeedReplay]);
        status.set(NeedReplay);
    }
    bool needReplay() const { return status[NeedReplay]; }

    void setTLBMissReplay() { setReplay(LdStReplayType::TLBMissReplay); }
    bool needTLBMissReplay() const { return getReplayType() == LdStReplayType::TLBMissReplay; }

    void setCacheMissReplay() { setReplay(LdStReplayType::CacheMissReplay); }
    bool needCacheMissReplay() const { return getReplayType() == LdStReplayType::CacheMissReplay; }

    void setRescheduleReplay() { setReplay(LdStReplayType::RescheduleReplay); }
    bool needRescheduleReplay() const { return getReplayType() == LdStReplayType::RescheduleReplay; }

    void setPhysicalSQFullReplay() { setReplay(LdStReplayType::PhysicalSQFullReplay); }
    bool needPhysicalSQFullReplay() const {
        return getReplayType() == LdStReplayType::PhysicalSQFullReplay;
    }

    void setSTLFReplay() { setReplay(LdStReplayType::STLFReplay); }
    bool needSTLFReplay() const { return getReplayType() == LdStReplayType::STLFReplay; }

    void setMdpAddrReplay() { setReplay(LdStReplayType::MdpAddrReplay); }
    bool needMdpAddrReplay() const { return getReplayType() == LdStReplayType::MdpAddrReplay; }

    void setNukeReplay() { setReplay(LdStReplayType::NukeReplay); }
    bool needNukeReplay() const { return getReplayType() == LdStReplayType::NukeReplay; }

    void setCacheBlockedReplay() { setReplay(LdStReplayType::CacheBlockedReplay); }
    bool needCacheBlockedReplay() const { return getReplayType() == LdStReplayType::CacheBlockedReplay; }

    void setBankConflictReplay() { setReplay(LdStReplayType::BankConflictReplay); }
    bool needBankConflictReplay() const { return getReplayType() == LdStReplayType::BankConflictReplay; }

    // MSHR Replay
    void setMshrArbFailReplay() { setReplay(LdStReplayType::MshrArbFailReplay); }
    bool needMshrArbFailReplay() const { return getReplayType() == LdStReplayType::MshrArbFailReplay; }

    void setRARReplay() { setReplay(LdStReplayType::RARReplay); }
    bool needRARReplay() const { return getReplayType() == LdStReplayType::RARReplay; }

    void setRAWReplay() { setReplay(LdStReplayType::RAWReplay); }
    bool needRAWReplay() const { return getReplayType() == LdStReplayType::RAWReplay; }

    void clearNeedReplay() { status.reset(NeedReplay); }
    void setMshrAliasFailReplay() { setReplay(LdStReplayType::MshrAliasFailReplay); }
    bool needMshrAliasFailReplay() const { return getReplayType() == LdStReplayType::MshrAliasFailReplay; }

    void setHitInWriteBufferReplay() { setReplay(LdStReplayType::HitInWriteBufferReplay); }
    bool needHitInWriteBufferReplay() const { return getReplayType() == LdStReplayType::HitInWriteBufferReplay; }

    void setFullForward() { status.set(FullForward); }
    bool fullForward() const { return status[FullForward]; }

    void setWakeUpEarly() { status.set(WakeUpEarly); }
    bool wakeUpEarly() const { return status[WakeUpEarly]; }

    void setSkipFollowingPipe() { status.set(SkipFollowingPipe); }
    bool replayOrSkipFollowingPipe() const { return status[SkipFollowingPipe] || status[NeedReplay]; }

    void setSkipRawCheck() { status.set(SkipRawCheck); }
    void clearSkipRawCheck() { status.reset(SkipRawCheck); }
    bool skipRawCheck() const { return status[SkipRawCheck]; }

    /** True if inst is waiting for Dcache refill. */
    bool waitingCacheRefill() const { return instFlags[WaitingCacheRefill]; }
    void setWaitingCacheRefill() { instFlags.set(WaitingCacheRefill); }
    void clearWaitingCacheRefill() { instFlags.reset(WaitingCacheRefill); }

    void waitingCacheRefill(bool f) { instFlags[WaitingCacheRefill] = f; }

    /** True if inst is has pending cache request. */
    bool hasPendingCacheReq() const { return instFlags[HasPendingCacheReq]; }
    void hasPendingCacheReq(bool f) { instFlags[HasPendingCacheReq] = f; }

    /** load/store pipe state end */

    /** Sets this instruction as executed. */
    void setExecuted() { status.set(Executed); }

    /** Returns whether or not this instruction has executed. */
    bool isExecuted() const { return status[Executed]; }

    /** Sets this instruction as ready to commit. */
    void setCanCommit() { status.set(CanCommit); }

    /** Clears this instruction as being ready to commit. */
    void clearCanCommit() { status.reset(CanCommit); }

    /** Returns whether or not this instruction is ready to commit. */
    bool readyToCommit() const { return status[CanCommit]; }

    void setAtCommit() { status.set(AtCommit); }

    bool isAtCommit() { return status[AtCommit]; }

    /** Sets this instruction as committed. */
    void setCommitted() { status.set(Committed); }

    /** Returns whether or not this instruction is committed. */
    bool isCommitted() const { return status[Committed]; }

    /** Sets this instruction as squashed. */
    void setSquashed();

    /** Returns whether or not this instruction is squashed. */
    bool isSquashed() const { return status[Squashed]; }

    /** Sets this instruction as squashed in the IQ. */
    void setSquashedInIQ() { status.set(SquashedInIQ); status.set(Squashed);}

    /** Returns whether or not this instruction is squashed in the IQ. */
    bool isSquashedInIQ() const { return status[SquashedInIQ]; }


    //Load / Store Queue Functions
    //-----------------------
    /** Sets this instruction as a entry the LSQ. */
    void setInLSQ() { status.set(LsqEntry); }

    /** Sets this instruction as a entry the LSQ. */
    void removeInLSQ() { status.reset(LsqEntry); }

    /** Returns whether or not this instruction is in the LSQ. */
    bool isInLSQ() const { return status[LsqEntry]; }

    /** Sets this instruction as squashed in the LSQ. */
    void setSquashedInLSQ() { status.set(SquashedInLSQ); status.set(Squashed);}

    /** Returns whether or not this instruction is squashed in the LSQ. */
    bool isSquashedInLSQ() const { return status[SquashedInLSQ]; }


    //Reorder Buffer Functions
    //-----------------------
    /** Sets this instruction as a entry the ROB. */
    void setInROB() { status.set(RobEntry); }

    /** Sets this instruction as a entry the ROB. */
    void clearInROB() { status.reset(RobEntry); }

    /** Returns whether or not this instruction is in the ROB. */
    bool isInROB() const { return status[RobEntry]; }

    /** Sets this instruction as squashed in the ROB. */
    void setSquashedInROB() { status.set(SquashedInROB); }

    /** Returns whether or not this instruction is squashed in the ROB. */
    bool isSquashedInROB() const { return status[SquashedInROB]; }

    /** Returns whether pinned registers are renamed */
    bool isPinnedRegsRenamed() const { return status[PinnedRegsRenamed]; }

    /** Sets the destination registers as renamed */
    void
    setPinnedRegsRenamed()
    {
        assert(!status[PinnedRegsSquashDone]);
        assert(!status[PinnedRegsWritten]);
        status.set(PinnedRegsRenamed);
    }

    /** Returns whether destination registers are written */
    bool isPinnedRegsWritten() const { return status[PinnedRegsWritten]; }

    /** Sets destination registers as written */
    void
    setPinnedRegsWritten()
    {
        assert(!status[PinnedRegsSquashDone]);
        assert(status[PinnedRegsRenamed]);
        status.set(PinnedRegsWritten);
    }

    /** Return whether dest registers' pinning status updated after squash */
    bool
    isPinnedRegsSquashDone() const
    {
        return status[PinnedRegsSquashDone];
    }

    /** Sets dest registers' status updated after squash */
    void
    setPinnedRegsSquashDone()
    {
        assert(!status[PinnedRegsSquashDone]);
        status.set(PinnedRegsSquashDone);
    }

    /** Read the PC state of this instruction. */
    const PCStateBase &
    pcState() const override
    {
        return *pc;
    }

    /** Set the PC state of this instruction. */
    void pcState(const PCStateBase &val) override { set(pc, val); }

    bool readPredicate() const override { return instFlags[Predicate]; }

    void
    setPredicate(bool val) override
    {
        instFlags[Predicate] = val;

        if (traceData) {
            traceData->setPredicate(val);
        }
    }

    bool
    readMemAccPredicate() const override
    {
        return instFlags[MemAccPredicate];
    }

    void
    setMemAccPredicate(bool val) override
    {
        instFlags[MemAccPredicate] = val;
    }

    /** Sets the thread id. */
    void setTid(ThreadID tid) { threadNumber = tid; }

    /** Sets the pointer to the thread state. */
    void setThreadState(ThreadState *state) { thread = state; }

    /** Returns the thread context. */
    gem5::ThreadContext *tcBase() const override { return thread->getTC(); }

    void waitForInterrupt() override { status[WfiPending] = true; }
    bool wfiPending() const { return status[WfiPending]; }

  public:
    /** Is this instruction's memory access strictly ordered? */
    bool strictlyOrdered() const { return instFlags[IsStrictlyOrdered]; }
    void strictlyOrdered(bool so) { instFlags[IsStrictlyOrdered] = so; }

    /** Has this instruction generated a memory request. */
    bool hasRequest() const { return instFlags[ReqMade]; }
    /** Assert this instruction has generated a memory request. */
    void setRequest() { instFlags[ReqMade] = true; }

    /** Returns iterator to this instruction in the list of all insts. */
    ListIt &getInstListIt() { return instListIt; }

    /** Sets iterator for this instruction in the list of all insts. */
    void setInstListIt(ListIt _instListIt) { instListIt = _instListIt; }

  public:


    /** Returns the number of consecutive store conditional failures. */
    unsigned int
    readStCondFailures() const override
    {
        return thread->storeCondFailures;
    }

    /** Sets the number of consecutive store conditional failures. */
    void
    setStCondFailures(unsigned int sc_failures) override
    {
        thread->storeCondFailures = sc_failures;
    }

  public:
    // monitor/mwait funtions
    void
    armMonitor(Addr address) override
    {
        cpu->armMonitor(threadNumber, address);
    }
    bool
    mwait(PacketPtr pkt) override
    {
        return cpu->mwait(threadNumber, pkt);
    }
    void
    mwaitAtomic(gem5::ThreadContext *tc) override
    {
        return cpu->mwaitAtomic(threadNumber, tc, cpu->mmu);
    }
    AddressMonitor *
    getAddrMonitor() override
    {
        return cpu->getCpuAddrMonitor(threadNumber);
    }

  private:
    // hardware transactional memory
    uint64_t htmUid = -1;
    uint64_t htmDepth = 0;

  public:
    Tick fetchTick = -1;      // instruction fetch is completed.
#if TRACING_ON
    // Value -1 indicates that particular phase
    // hasn't happened (yet).
    /** Tick records used for the pipeline activity viewer. */
    int32_t decodeTick = -1;  // instruction enters decode phase
    int32_t renameTick = -1;  // instruction enters rename phase
    int32_t dispatchTick = -1;
    int32_t issueTick = -1;
    int32_t completeTick = -1;
    int32_t commitTick = -1;
    int32_t storeTick = -1;
#endif

    /* Values used by LoadToUse stat */
    Tick enterDQTick = -1;
    Tick exitDQTick = -1;
    Tick firstIssue = -1;
    Tick lastWakeDependents = -1;
    Tick translatedTick = -1;

    /** Dispatch age = dispatch cycle * 8 + dispatch position. */
    uint64_t ageCtr = static_cast<uint64_t>(-1);

    Tick readyTick = -1;
    Tick completionTick = -1;

    /** RAR/RAW replay queue entry timestamps for latency calculation */
    Tick RARQueueEntryTick = -1;
    Tick RAWQueueEntryTick = -1;

    /** Reads a misc. register, including any side-effects the read
     * might have as defined by the architecture.
     */
    RegVal
    readMiscReg(int misc_reg) override
    {
        return cpu->readMiscReg(misc_reg, threadNumber);
    }

    /** Sets a misc. register, including any side-effects the write
     * might have as defined by the architecture.
     */
    void
    setMiscReg(int misc_reg, RegVal val) override
    {
        /** Writes to misc. registers are recorded and deferred until the
         * commit stage, when updateMiscRegs() is called. First, check if
         * the misc reg has been written before and update its value to be
         * committed instead of making a new entry. If not, make a new
         * entry and record the write.
         */
        for (auto &idx: _destMiscRegIdx) {
            if (idx == misc_reg)
                return;
        }

        DPRINTF(RiscvMisc, "Push misc reg %i: %#lx\n", misc_reg, val);
        _destMiscRegIdx.push_back(misc_reg);
        _destMiscRegVal.push_back(val);
    }

#if GEM5_ENABLE_MATRIX
    RegVal readMatrixConfig(unsigned index) override;
    void freezeMatrixConfig();
    bool stageMatrixRequest(const matrix::CuteRequest &request) override;
    bool stageMatrixTokenReset(RegVal token_idx) override;
    bool readStagedMatrixTokenReady(RegVal token_idx, RegVal threshold,
                                   bool &ready) override;

#endif
    /** Reads a misc. register, including any side-effects the read
     * might have as defined by the architecture.
     */
    RegVal
    readMiscRegOperand(const StaticInst *si, int idx) override
    {
        const RegId& reg = si->srcRegIdx(idx);
        assert(reg.is(MiscRegClass));
        return cpu->readMiscReg(reg.index(), threadNumber);
    }

    /** Sets a misc. register, including any side-effects the write
     * might have as defined by the architecture.
     */
    void
    setMiscRegOperand(const StaticInst *si, int idx, RegVal val) override
    {
        const RegId& reg = si->destRegIdx(idx);
        assert(reg.is(MiscRegClass));
        setMiscReg(reg.index(), val);
    }

    /** Apply CSR writes at commit. Return true if Decode must restart. */
    bool
    updateMiscRegs()
    {
        // @todo: Pretty convoluted way to avoid squashing from happening when
        // using the TC during an instruction's execution (specifically for
        // instructions that have side-effects that use the TC).  Fix this.
        // See cpu/o3/dyn_inst_impl.hh.
        bool no_squash_from_TC = thread->noSquashFromTC;
        thread->noSquashFromTC = true;

        // Zicfilp: NewCSR flushes younger instructions only on an actual
        // LPE change. Other fields of the same CSR do not affect Decode.
        bool lpeChanged = false;
        for (int i = 0; i < _destMiscRegIdx.size(); i++) {
            const int reg = _destMiscRegIdx[i];
            const RegVal mask = RiscvISA::zicfilpLPEMask(reg);
            const RegVal old = mask ?
                cpu->readMiscRegNoEffect(reg, threadNumber) : 0;
            cpu->setMiscReg(reg, _destMiscRegVal[i], threadNumber);
            if (mask) {
                const RegVal value = cpu->readMiscRegNoEffect(reg, threadNumber);
                lpeChanged |= ((old ^ value) & mask) != 0;
            }
        }

        thread->noSquashFromTC = no_squash_from_TC;
        return lpeChanged;
    }

    void
    forwardOldRegs()
    {

        for (int idx = 0; idx < numDestRegs(); idx++) {
            VirtRegId prev_phys_reg = prevDestIdx(idx);
            const RegId& original_dest_reg = staticInst->destRegIdx(idx);
            switch (original_dest_reg.classValue()) {
              case IntRegClass:
              case FloatRegClass:
              case CCRegClass:
              case RMiscRegClass:
                setRegOperand(staticInst.get(), idx,
                        cpu->getReg(prev_phys_reg));
                break;
              case VecRegClass:
                {
                    TheISA::VecRegContainer val;
                    cpu->getReg(prev_phys_reg.PhyReg(), &val);
                    setRegOperand(staticInst.get(), idx, &val);
                }
                break;
              case VecElemClass:
                setRegOperand(staticInst.get(), idx,
                        cpu->getReg(prev_phys_reg));
                break;
              case VecPredRegClass:
                {
                    TheISA::VecPredRegContainer val;
                    cpu->getReg(prev_phys_reg.PhyReg(), &val);
                    setRegOperand(staticInst.get(), idx, &val);
                }
                break;
              case InvalidRegClass:
              case MiscRegClass:
                // no need to forward misc reg values
                break;
              default:
                panic("Unknown register class: %d",
                        (int)original_dest_reg.classValue());
            }
        }
    }
    /** Traps to handle specified fault. */
    void trap(const Fault &fault);

  public:

    // The register accessor methods provide the index of the
    // instruction's operand (e.g., 0 or 1), not the architectural
    // register index, to simplify the implementation of register
    // renaming.  We find the architectural register index by indexing
    // into the instruction's own operand index table.  Note that a
    // raw pointer to the StaticInst is provided instead of a
    // ref-counted StaticInstPtr to redice overhead.  This is fine as
    // long as these methods don't copy the pointer into any long-term
    // storage (which is pretty hard to imagine they would have reason
    // to do).

    RegVal
    getRegOperand(const StaticInst *si, int idx) override
    {
        const VirtRegId reg = extRenamedSrcIdx(idx);
        return cpu->getReg(reg);
    }

    void
    getRegOperand(const StaticInst *si, int idx, void *val) override
    {
        const VirtRegId reg = extRenamedSrcIdx(idx);
        if (reg.PhyReg()->is(InvalidRegClass))
            return;
        cpu->getReg(reg.PhyReg(), val);
    }

    void *
    getWritableRegOperand(const StaticInst *si, int idx) override
    {
        return cpu->getWritableReg(extRenamedDestIdx(idx).PhyReg());
    }

    /** @todo: Make results into arrays so they can handle multiple dest
     *  registers.
     */
    void
    setRegOperand(const StaticInst *si, int idx, RegVal val) override
    {
        const PhysRegIdPtr reg = extRenamedDestIdx(idx).PhyReg();
        if (reg->is(InvalidRegClass))
            return;
        cpu->setReg(reg, val);
        setResult(val);
    }

    void
    setRegOperand(const StaticInst *si, int idx, const void *val) override
    {
        const PhysRegIdPtr reg = extRenamedDestIdx(idx).PhyReg();
        if (reg->is(InvalidRegClass))
            return;
        cpu->setReg(reg, val);
        //TODO setResult
    }

    void printDisassemblyAndResult(const std::string &site) const;

    std::string genDisassembly() const
    {
        std::string str = "";
        str += csprintf("[sn:%lu pc:%#lx] %s",
                seqNum, pcState().instAddr(),
                staticInst->disassemble(pcState().instAddr()));
        if (instResult.size() > 0) {
            str += csprintf(", res: %#lx", instResult.front().as<uint64_t>());
        }
        else if (numDestRegs() > 0 && isVector()) {
            uint64_t val[RiscvISA::NumVecElemPerVecReg];
            cpu->getArchReg(destRegIdx(0), val, threadNumber);
            std::string s_val;
            for (int j=RiscvISA::NumVecElemPerVecReg-1; j>=0; j--) {
                s_val += csprintf("%016lx", val[j]);
                if (j != 0) {
                    s_val+="_";
                }
            }
            str += csprintf(", res: %s", s_val);
        }
        if (isMemRef()) {
            str += csprintf(", paddr: %#lx", physEffAddr);
        }
        return str;
    }


    void
    setFtqId(unsigned id)
    {
        ftqId = id;
    }

    unsigned
    getFtqId()
    {
        return ftqId;
    }

    void
    setLoopIteration(unsigned iter)
    {
        loopIteration = iter;
    }

    unsigned
    getLoopIteration()
    {
        return loopIteration;
    }

    unsigned getInstBytes()
    {
        const auto &rpc = pc->as<RiscvISA::PCState>();
        return rpc.sizeBytes();
    }

  protected:
    SquashVersion squashVer;

  public:
    void setVersion(const SquashVersion &ver)
    {
        squashVer.update(ver.getVersion());
    }
    uint8_t getVersion()
    {
        return squashVer.getVersion();
    }

    ssize_t getLqIdx()
    {
        return lqIdx;
    }

    Addr getPC()
    {
        return pc->instAddr();
    }

    Addr getNPC()
    {
        return pc->as<RiscvISA::PCState>().npc();
    }

    bool branching()
    {
        return pc->as<RiscvISA::PCState>().branching();
    }


    /** value prediction */
    valuepred::VPResult vpResult = {false, 0xdeadbeefULL};
    std::unique_ptr<valuepred::VPPredictionRecord> vpRecord = nullptr;
    bool vpApplied = false;

    RegVal actualValue = 0xdeadbeefULL;
    bool vpMisprediction = false;
    bool vpSupported = false;

    bool canLVP() const {
        if (!isLoad() || isVector() || isLoadReserved()) {
            return false;
        }
        // Native fusion retains the first load's predictor update. Trace
        // metadata loads can have arbitrary register dependencies.
        if (!cpu->isTraceMode()) {
            return true;
        }
        if (numDestRegs() != 1) {
            return false;
        }
        const RegId &dst = staticInst->destRegIdx(0);
        return dst.is(IntRegClass) || dst.is(FloatRegClass);
    }
};

} // namespace o3
} // namespace gem5

#endif // __CPU_O3_DYN_INST_HH__
