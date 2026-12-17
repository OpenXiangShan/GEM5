/*
 * Copyright 2014 Google, Inc.
 * Copyright (c) 2010-2014, 2017, 2020 ARM Limited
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

#include "cpu/o3/commit.hh"

#include <algorithm>
#include <array>
#include <cstring>
#include <set>
#include <string>

#include "arch/riscv/decoder.hh"
#include "arch/riscv/faults.hh"
#include "arch/riscv/insts/static_inst.hh"
#include "arch/riscv/pcstate.hh"
#include "arch/riscv/regs/misc.hh"
#include "base/compiler.hh"
#include "base/loader/symtab.hh"
#include "base/logging.hh"
#include "base/output.hh"
#include "config/gem5_enable_matrix.hh"
#include "config/the_isa.hh"
#include "cpu/base.hh"
#include "cpu/checker/cpu.hh"
#include "cpu/exetrace.hh"
#include "cpu/o3/bpu_update.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/limits.hh"
#include "cpu/o3/thread_state.hh"
#include "cpu/thread_context.hh"
#include "cpu/timebuf.hh"
#include "cpu/valuepred/es_metadata.hh"
#include "cpu/valuepred/example_value_predictor_metadata.hh"
#include "debug/Activity.hh"
#include "debug/Commit.hh"
#include "debug/CommitRate.hh"
#include "debug/Counters.hh"
#include "debug/Diff.hh"
#include "debug/Drain.hh"
#include "debug/ExecFaulting.hh"
#include "debug/FTBStats.hh"
#include "debug/Faults.hh"
#include "debug/HtmCpu.hh"
#include "debug/InstCommited.hh"
#include "debug/O3PipeView.hh"
#include "params/BaseO3CPU.hh"
#include "sim/core.hh"
#include "sim/cur_tick.hh"
#include "sim/faults.hh"
#include "sim/full_system.hh"
#include "sim/sim_exit.hh"

namespace gem5
{

namespace o3
{

void
Commit::processTrapEvent(ThreadID tid)
{
    // This will get reset by commit if it was switched out at the
    // time of this event processing.
    trapSquash[tid] = true;
    // update priv mode
    toIEW->commitInfo[0].clearInterrupt = true;
}

Commit::Commit(CPU *_cpu, branch_prediction::BPredUnit *_bp, const BaseO3CPUParams &params)
    : commitPolicy(params.smtCommitPolicy),
      stuckCheckEvent([this]() {
        static std::vector<DynInstPtr> debug_insts;

        for (ThreadID tid = 0; tid < numThreads; tid++) {
            // Keep checking threads that are running or cleaning up.
            if (cpu->isWfiWaiting(tid)) {
                continue;
            }
            if (cpu->curCycle() - this->lastCommitCycle[tid] > 40000) {
                if (traceMaybeExitOnPipelineDrainFromStuckCheck()) {
                    return;
                }

                if (auto inst = rob->readHeadInst(0)) {
                    warn("can't commit inst %s\n", inst->genDisassembly());
                    debug_insts.insert(
                        debug_insts.begin(), rob->getInstList(tid).begin(),
                        rob->getInstList(tid).end());
                    warn("dump rob front 10 insts\n");
                    int i = 0;
                    for (auto inst = debug_insts.begin();
                        inst != debug_insts.end() && i < 10; inst++, i++) {
                        warn("%s\n", (*inst)->genDisassembly());
                    }
                } else {
                    warn("rob was empty, may be fetch or rename stuck\n");
                }
                panic(
                    "Commit stage is stucked for more than 40,000 cycles!\n"
                    "Thread: %d Last commit cycle: %lu, current cycle: %lu, suggested "
                    "--debug-start=%llu --debug-end=%llu\n", tid,
                    lastCommitCycle[tid], cpu->curCycle(),
                    cpu->cyclesToTicks(Cycles(lastCommitCycle[tid] - 200)),
                    cpu->cyclesToTicks(Cycles(lastCommitCycle[tid] + 200)));
            }
        }
        cpu->schedule(this->stuckCheckEvent, cpu->clockEdge(Cycles(40010)));
      }, "CommitStuckCheckEvent"),
      loadTripleCounter(params.enableLoadTriple
                            ? std::make_unique<LoadTripleCounter>()
                            : nullptr),
      cpu(_cpu),
      bp(_bp),
      valuePred(params.valuePred),
      iewToCommitDelay(params.iewToCommitDelay),
      commitToIEWDelay(params.commitToIEWDelay),
      renameToROBDelay(params.renameToROBDelay),
      fetchToCommitDelay(params.commitToFetchDelay),
      mdpViolationAtCommit(params.mdp_violation_timing == "atCommit"),
      enableStoreSetTrain(params.enable_storeSet_train),
      renameWidth(params.renameWidth),
      numPreDispatchThreads(params.smtNumPreDispatchThreads),
      aggregateRenameWidth(renameWidth * numPreDispatchThreads),
      commitWidth(params.commitWidth),
      numThreads(params.numThreads),
      smtBorrowDonorHoldCycles(params.smtBorrowDonorHoldCycles),
      mlpLongLatencyCacheDepth(params.mlpLongLatencyCacheDepth),
      drainPending(false),
      drainImminent(false),
      trapLatency(params.trapLatency),
      canHandleInterrupts(true),
      avoidQuiesceLiveLock(false),
      stats(_cpu, this),
      archDBer(params.arch_db),
      mlpPredictor(nullptr)
{
    if (commitWidth > MaxWidth)
        fatal("commitWidth (%d) is larger than compiled limit (%d),\n"
             "\tincrease MaxWidth in src/cpu/o3/limits.hh\n",
             commitWidth, static_cast<int>(MaxWidth));
    panic_if(aggregateRenameWidth > MaxWidth,
             "aggregate SMT ROB insert width (%u * %u) exceeds MaxWidth (%u)",
             renameWidth, numPreDispatchThreads, MaxWidth);

    if (params.mdp_violation_timing != "atResolve" &&
        params.mdp_violation_timing != "atCommit") {
        fatal("mdp_violation_timing must be atResolve or atCommit, got %s\n",
              params.mdp_violation_timing.c_str());
    }

    _status = Active;
    _nextStatus = Inactive;

    if (commitPolicy == CommitPolicy::RoundRobin) {
        //Set-Up Priority List
        for (ThreadID tid = 0; tid < numThreads; tid++) {
            priority_list.push_back(tid);
        }
    }

    assert(renameToROBDelay == 1);

    for (ThreadID tid = 0; tid < numThreads; tid++) {
        commitStatus[tid] = Idle;
        changedROBNumEntries[tid] = false;
        borrowingDonorCycles[tid] = 0;
        trapSquash[tid] = false;
        tcSquash[tid] = false;
        curSquashCause[tid] = SquashCause::None;
        squashAfterInst[tid] = nullptr;
        pc[tid].reset(params.isa[0]->newPCState());
        youngestSeqNum[tid] = 0;
        lastCommitedSeqNum[tid] = 0;
        trapInFlight[tid] = false;
        committedStores[tid] = false;
        checkEmptyROB[tid] = false;
        renameMap[tid] = nullptr;
        htmStarts[tid] = 0;
        htmStops[tid] = 0;
        traceCommitIndex[tid] = 0;
        committedTargetId[tid] = 1;
        committedLoopIter[tid] = 0;
        traceLastHeartbeatIndex[tid] = 0;
        const unsigned capacity = renameWidth *
            (numPreDispatchThreads > 1 ? 2 : 1);
        fixedbuffer[tid] = boost::circular_buffer<RenameInput>(capacity);
    }
    interrupt = NoFault;

    registerExitCallback([this]() {
        auto out_handle = simout.create("misPredIndirect.txt", false, true);
        std::vector<std::pair<Addr, unsigned>> tempVec;
        for (auto &it : misPredIndirect) {
            tempVec.push_back(std::make_pair(it.first, it.second));
        }
        std::sort(tempVec.begin(), tempVec.end(),
            [](const std::pair<Addr, unsigned> &a,
               const std::pair<Addr, unsigned> &b) {
                return a.second > b.second;
            });
        for (auto it : tempVec) {
            *out_handle->stream() << std::oct << it.second << " " << std::hex << it.first << std::endl;
        }
        simout.close(out_handle);
    });

    faultNum.insert(RiscvISA::ExceptionCode::LOAD_PAGE);
    faultNum.insert(RiscvISA::ExceptionCode::STORE_PAGE);
    faultNum.insert(RiscvISA::ExceptionCode::INST_PAGE);
    faultNum.insert(RiscvISA::ExceptionCode::AMO_PAGE);
    faultNum.insert(RiscvISA::ExceptionCode::INST_G_PAGE);
    faultNum.insert(RiscvISA::ExceptionCode::LOAD_G_PAGE);
    faultNum.insert(RiscvISA::ExceptionCode::STORE_G_PAGE);

    cpu->schedule(stuckCheckEvent,
                   cpu->clockEdge(Cycles(40000)));
}

std::string Commit::name() const { return cpu->name() + ".commit"; }

void
Commit::regProbePoints()
{
    ppCommit = new ProbePointArg<DynInstPtr>(
            cpu->getProbeManager(), "Commit");
    ppCommitStall = new ProbePointArg<DynInstPtr>(
            cpu->getProbeManager(), "CommitStall");
    ppSquash = new ProbePointArg<DynInstPtr>(
            cpu->getProbeManager(), "Squash");
}

Commit::CommitStats::CommitStats(CPU *cpu, Commit *commit)
    : statistics::Group(cpu, "commit"),
      ADD_STAT(commitSquashedInsts, statistics::units::Count::get(),
               "The number of squashed insts skipped by commit"),
      ADD_STAT(commitNonSpecStalls, statistics::units::Count::get(),
               "The number of times commit has been forced to stall to "
               "communicate backwards"),
      ADD_STAT(recovery_bubble, "Unutilized issue-pipeline slots due to recovery from earlier miss-speculation"),
      ADD_STAT(branchMispredicts, statistics::units::Count::get(),
               "The number of times a branch was mispredicted"),
      ADD_STAT(numCommittedDist, statistics::units::Count::get(),
               "Number of insts commited each cycle"),
      ADD_STAT(instsCommitted, statistics::units::Count::get(),
               "Number of instructions committed"),
      ADD_STAT(pagefaulttimes, statistics::units::Count::get(),
               "Number of pagefaulttimes"),
      ADD_STAT(opsCommitted, statistics::units::Count::get(),
               "Number of ops (including micro ops) committed"),
      ADD_STAT(memRefs, statistics::units::Count::get(),
               "Number of memory references committed"),
      ADD_STAT(loads, statistics::units::Count::get(), "Number of loads committed"),
      ADD_STAT(stores, statistics::units::Count::get(),
               "Number of stores committed"),
      ADD_STAT(amos, statistics::units::Count::get(),
               "Number of atomic instructions committed"),
      ADD_STAT(membars, statistics::units::Count::get(),
               "Number of memory barriers committed"),
      ADD_STAT(branches, statistics::units::Count::get(),
               "Number of branches committed"),
      ADD_STAT(vectorInstructions, statistics::units::Count::get(),
               "Number of committed Vector instructions."),
      ADD_STAT(floating, statistics::units::Count::get(),
               "Number of committed floating point instructions."),
      ADD_STAT(integer, statistics::units::Count::get(),
               "Number of committed integer instructions."),
      ADD_STAT(functionCalls, statistics::units::Count::get(),
               "Number of function calls committed."),
      ADD_STAT(committedInstType, statistics::units::Count::get(),
               "Class of committed instruction"),
      ADD_STAT(commitEligibleSamples, statistics::units::Cycle::get(),
               "number cycles where commit BW limit reached"),
      ADD_STAT(hybridCommittedEntries, statistics::units::Count::get(),
               "Hybrid physical entries released by successful retirement"),
      ADD_STAT(hybridDrainedEntries, statistics::units::Count::get(),
               "Hybrid physical entries released by squashed-head draining"),
      ADD_STAT(loadTriple, statistics::units::Cycle::get(),
               "load trip number"),
      ADD_STAT(loadEAReused, statistics::units::Cycle::get(),
               "Committed loads whose EA equals last committed instance of same static load (PC)"),
      ADD_STAT(loadsWithProducer, statistics::units::Cycle::get(),
               "store-load related"),
      ADD_STAT(producerStable, statistics::units::Cycle::get(),
               "Loads whose producer store PC equals last time for same static load (PC)"),
      ADD_STAT(segUnitStrideNF, statistics::units::Count::get(),
               "Distribution of segment unit stride NF"),
      ADD_STAT(segStrideNF, statistics::units::Count::get(),
               "Distribution of segment stride NF"),
      ADD_STAT(segIndexedNF, statistics::units::Count::get(),
               "Distribution of segment indexed NF"),
      ADD_STAT(vectorVma, statistics::units::Count::get(),
               "Number of vector vma enable"),
      ADD_STAT(vectorVmu, statistics::units::Count::get(),
               "Number of vector vmu enable"),
      ADD_STAT(vectorVta, statistics::units::Count::get(),
               "Number of vector vta enable"),
      ADD_STAT(vectorVtu, statistics::units::Count::get(),
               "Number of vector vtu enable"),
      ADD_STAT(squashDueToBranch, statistics::units::Count::get(),
               "Number of squash due to branch"),
      ADD_STAT(squashDueToOrderViolation, statistics::units::Count::get(),
               "Number of squash due to order violation"),
      ADD_STAT(squashDueToValuePrediction, statistics::units::Count::get(),
               "Number of squash due to value prediction"),
      ADD_STAT(mdpViolationSquashes, statistics::units::Count::get(),
               "Number of RAW MDP recoveries triggered at Commit"),
      ADD_STAT(squashDueToTrap, statistics::units::Count::get(),
               "Number of squash due to trap"),
      ADD_STAT(squashDueToTC, statistics::units::Count::get(),
               "Number of squash due to TC"),
      ADD_STAT(squashDueToSquashAfter, statistics::units::Count::get(),
               "Number of squash due to squash after"),
      ADD_STAT(squashDueToLongLatencyFlush, statistics::units::Count::get(),
               "Number of squash due to long-latency flush policy"),
      ADD_STAT(totalSquash, statistics::units::Count::get(),
               "Total number of squash"),
      ADD_STAT(ROBFull, statistics::units::Count::get(),
               "Total number of ROBFull"),
      ADD_STAT(smtRestEntryWhileROBFull, statistics::units::Count::get(),
               "Distribution of total rest entries while ROBFull in SMT mode"),
      ADD_STAT(commitCacheAccessDepthDist, statistics::units::Count::get(),
               "Distribution of cache access depth at commit (0=L1, 1=L2, 2+=L3/Mem)"),
      ADD_STAT(ROBBorrowingStateChange, statistics::units::Count::get(),
               "changing times of borrowing state"),
      ADD_STAT(smtStateHoldCycle, statistics::units::Count::get(),
               "SMT base/donor state holding cycle distribution"),
      ADD_STAT(smtROBEntriesWhileStateChange, statistics::units::Count::get(),
               "SMT ROB thread used/rest entries distribution while state change")
{
    using namespace statistics;

    commitSquashedInsts.prereq(commitSquashedInsts);
    commitNonSpecStalls.prereq(commitNonSpecStalls);

    branchMispredicts
        .init(cpu->numThreads)
        .flags(total);

    const auto &params = static_cast<const BaseO3CPUParams &>(cpu->params());
    numCommittedDist
        .init(0, commit->commitWidth *
              (params.RobCompressPolicy == ROBCompressPolicy::hybrid ?
               params.CROB_instPerGroup : 8), 1)
        .flags(statistics::pdf).flags(statistics::nozero);

    segUnitStrideNF
        .init(0, 8, 1)
        .flags(statistics::pdf);

    segStrideNF
        .init(0, 8, 1)
        .flags(statistics::pdf);

    segIndexedNF
        .init(0, 8, 1)
        .flags(statistics::pdf);

    instsCommitted
        .init(cpu->numThreads)
        .flags(total);

    pagefaulttimes
        .init(cpu->numThreads)
        .flags(total);

    opsCommitted
        .init(cpu->numThreads)
        .flags(total);

    memRefs
        .init(cpu->numThreads)
        .flags(total);

    loads
        .init(cpu->numThreads)
        .flags(total);

    stores
        .init(cpu->numThreads)
        .flags(total);

    amos
        .init(cpu->numThreads)
        .flags(total);

    membars
        .init(cpu->numThreads)
        .flags(total);

    branches
        .init(cpu->numThreads)
        .flags(total);

    vectorInstructions
        .init(cpu->numThreads)
        .flags(total);

    floating
        .init(cpu->numThreads)
        .flags(total);

    integer
        .init(cpu->numThreads)
        .flags(total);

    functionCalls
        .init(commit->numThreads)
        .flags(total);

    committedInstType
        .init(commit->numThreads,enums::Num_OpClass)
        .flags(total | pdf | dist);

    committedInstType.ysubnames(enums::OpClassStrings);

    recovery_bubble
        .init(cpu->numThreads)
        .flags(total);

    squashDueToBranch
        .init(cpu->numThreads)
        .flags(total);

    squashDueToOrderViolation
        .init(cpu->numThreads)
        .flags(total);

    squashDueToValuePrediction
        .init(cpu->numThreads)
        .flags(total);

    squashDueToTrap
        .init(cpu->numThreads)
        .flags(total);

    squashDueToTC
        .init(cpu->numThreads)
        .flags(total);

    squashDueToSquashAfter
        .init(cpu->numThreads)
        .flags(total);

    squashDueToLongLatencyFlush
        .init(cpu->numThreads)
        .flags(total);

    totalSquash = squashDueToBranch + squashDueToOrderViolation + \
        squashDueToValuePrediction + squashDueToTrap + squashDueToTC + \
        squashDueToSquashAfter + squashDueToLongLatencyFlush;

    ROBFull
        .init(cpu->numThreads)
        .flags(statistics::total);

    smtRestEntryWhileROBFull
        .init(0, 160, 5)
        .flags(statistics::pdf);

    commitCacheAccessDepthDist
        .init(0, 4, 1)
        .flags(statistics::pdf);

    ROBBorrowingStateChange
        .init(cpu->numThreads)
        .flags(statistics::total);

    smtStateHoldCycle
        .init(2, 0, 100, 10)
        .flags(statistics::pdf);
    
    smtStateHoldCycle.subname(0, "Base");
    smtStateHoldCycle.subname(1, "Donor");

    smtROBEntriesWhileStateChange
        .init(4, 0, 160, 8)
        .flags(statistics::pdf);

    smtROBEntriesWhileStateChange.subname(0, "BaseToDonor_used");
    smtROBEntriesWhileStateChange.subname(1, "BaseToDonor_rest");
    smtROBEntriesWhileStateChange.subname(2, "DonorToBase_used");
    smtROBEntriesWhileStateChange.subname(3, "DonorToBase_rest");
}

void
Commit::setThreads(std::vector<ThreadState *> &threads)
{
    thread = threads;
}

void
Commit::setTimeBuffer(TimeBuffer<TimeStruct> *tb_ptr)
{
    timeBuffer = tb_ptr;

    // Setup wire to send information back to IEW.
    toIEW = timeBuffer->getWire(0);

    // Setup wire to read data from IEW (for the ROB).
    robInfoFromIEW = timeBuffer->getWire(-iewToCommitDelay);
}

void
Commit::setFetchQueue(TimeBuffer<FetchStruct> *fq_ptr)
{
    fetchQueue = fq_ptr;

    // Setup wire to get instructions from rename (for the ROB).
    fromFetch = fetchQueue->getWire(-fetchToCommitDelay);
}

void
Commit::setRenameQueue(TimeBuffer<RenameStruct> *rq_ptr)
{
    renameQueue = rq_ptr;

    // Setup wire to get instructions from rename (for the ROB).
    fromRename = renameQueue->getWire(-renameToROBDelay);
}

void
Commit::setIEWQueue(TimeBuffer<IEWStruct> *iq_ptr)
{
    iewQueue = iq_ptr;

    // Setup wire to get instructions from IEW.
    fromIEW = iewQueue->getWire(-iewToCommitDelay);
}

void
Commit::setIEWStage(IEW *iew_stage)
{
    iewStage = iew_stage;
}

void
Commit::setDecodeStage(Decode *decode_stage)
{
    decodeStage = decode_stage;
}

void
Commit::setActiveThreads(std::list<ThreadID> *at_ptr)
{
    activeThreads = at_ptr;
}

void
Commit::setRenameMap(UnifiedRenameMap rm_ptr[MaxThreads])
{
    for (ThreadID tid = 0; tid < numThreads; tid++)
        renameMap[tid] = &rm_ptr[tid];
}

void Commit::setROB(ROB *rob_ptr) { rob = rob_ptr; }

void
Commit::startupStage()
{
    rob->setActiveThreads(activeThreads);
    rob->resetEntries();

    // Broadcast the number of free entries.
    for (ThreadID tid = 0; tid < numThreads; tid++) {
        toIEW->commitInfo[tid].usedROB = true;
        toIEW->commitInfo[tid].emptyROB = true;
    }

    // Commit must broadcast the number of free entries it has at the
    // start of the simulation, so it starts as active.
    cpu->activateStage(CPU::CommitIdx);

    cpu->activityThisCycle();
}

void
Commit::clearStates(ThreadID tid)
{
    commitStatus[tid] = Idle;
    changedROBNumEntries[tid] = false;
    checkEmptyROB[tid] = false;
    trapInFlight[tid] = false;
    committedStores[tid] = false;
    trapSquash[tid] = false;
    tcSquash[tid] = false;
    curSquashCause[tid] = SquashCause::None;
    pc[tid].reset(cpu->tcBase(tid)->getIsaPtr()->newPCState());
    lastCommitedSeqNum[tid] = 0;
    squashAfterInst[tid] = NULL;
    clearCommittedFetchBlock(tid);
    committedBranchHistory[tid].clear();
}

void Commit::drain() { drainPending = true; }

void
Commit::drainResume()
{
    drainPending = false;
    drainImminent = false;
}

void
Commit::drainSanityCheck() const
{
    assert(isDrained());
    rob->drainSanityCheck();

    // hardware transactional memory
    // cannot drain partially through a transaction
    for (ThreadID tid = 0; tid < numThreads; tid++) {
        if (executingHtmTransaction(tid)) {
            panic("cannot drain partially through a HTM transaction");
        }
    }
}

bool
Commit::hasPendingTrap(ThreadID tid) const
{
    if (trapInFlight[tid] || trapSquash[tid] ||
        (tid == 0 && interrupt != NoFault)) {
        return true;
    }

    // Commit clears trapInFlight before Fetch consumes the redirect.
    // After advance(), slots -delay through -1 are still in transit.
    for (int delay = fetchToCommitDelay; delay > 0; --delay) {
        const auto &info = (*timeBuffer)[-delay].commitInfo[tid];
        if (info.isTrapSquash || info.interruptPending || info.clearInterrupt) {
            return true;
        }
    }
    return false;
}

bool
Commit::isDrained() const
{
    /* Make sure no one is executing microcode. There are two reasons
     * for this:
     * - Hardware virtualized CPUs can't switch into the middle of a
     *   microcode sequence.
     * - The current fetch implementation will most likely get very
     *   confused if it tries to start fetching an instruction that
     *   is executing in the middle of a ucode sequence that changes
     *   address mappings. This can happen on for example x86.
     */
    for (ThreadID tid = 0; tid < numThreads; tid++) {
        if (pc[tid]->microPC() != 0 || hasPendingTrap(tid))
            return false;
    }

    /* Make sure that all instructions have finished committing before
     * declaring the system as drained. We want the pipeline to be
     * completely empty when we declare the CPU to be drained. This
     * makes debugging easier since CPU handover and restoring from a
     * checkpoint with a different CPU should have the same timing.
     */
    return rob->isEmpty();
}

void
Commit::takeOverFrom()
{
    _status = Active;
    _nextStatus = Inactive;
    for (ThreadID tid = 0; tid < numThreads; tid++) {
        commitStatus[tid] = Idle;
        changedROBNumEntries[tid] = false;
        borrowingDonorCycles[tid] = 0;
        trapSquash[tid] = false;
        tcSquash[tid] = false;
        curSquashCause[tid] = SquashCause::None;
        squashAfterInst[tid] = NULL;
        clearCommittedFetchBlock(tid);
        committedBranchHistory[tid].clear();
    }
    rob->takeOverFrom();
}

void
Commit::deactivateThread(ThreadID tid)
{
    std::list<ThreadID>::iterator thread_it = std::find(priority_list.begin(),
            priority_list.end(), tid);

    if (thread_it != priority_list.end()) {
        priority_list.erase(thread_it);
    }
}

bool
Commit::executingHtmTransaction(ThreadID tid) const
{
    if (tid == InvalidThreadID)
        return false;
    else
        return (htmStarts[tid] > htmStops[tid]);
}

void
Commit::resetHtmStartsStops(ThreadID tid)
{
    if (tid != InvalidThreadID)
    {
        htmStarts[tid] = 0;
        htmStops[tid] = 0;
    }
}


void
Commit::updateStatus()
{
    // reset ROB changed variable
    std::list<ThreadID>::iterator threads = activeThreads->begin();
    std::list<ThreadID>::iterator end = activeThreads->end();

    while (threads != end) {
        ThreadID tid = *threads++;

        changedROBNumEntries[tid] = false;

        // Also check if any of the threads has a trap pending
        if (commitStatus[tid] == TrapPending ||
            commitStatus[tid] == FetchTrapPending) {
            _nextStatus = Active;
        }
    }

    if (_nextStatus == Inactive && _status == Active) {
        DPRINTF(Activity, "Deactivating stage.\n");
        cpu->deactivateStage(CPU::CommitIdx);
    } else if (_nextStatus == Active && _status == Inactive) {
        DPRINTF(Activity, "Activating stage.\n");
        cpu->activateStage(CPU::CommitIdx);
    }

    _status = _nextStatus;
}

bool
Commit::changedROBEntries()
{
    std::list<ThreadID>::iterator threads = activeThreads->begin();
    std::list<ThreadID>::iterator end = activeThreads->end();

    while (threads != end) {
        ThreadID tid = *threads++;

        if (changedROBNumEntries[tid]) {
            return true;
        }
    }

    return false;
}

size_t
Commit::numROBFreeEntries(ThreadID tid)
{
    return rob->numFreeEntries(tid);
}

void
Commit::generateTrapEvent(ThreadID tid, Fault inst_fault)
{
    DPRINTF(Commit, "Generating trap event for [tid:%i]\n", tid);

    // TrapPending already blocks dispatch; latch Trap here so both the
    // instruction-fault and interrupt paths attribute those slots correctly
    // before squashFromTrap() runs.
    curSquashCause[tid] = SquashCause::Trap;

    EventFunctionWrapper *trap = new EventFunctionWrapper(
        [this, tid]{ processTrapEvent(tid); },
        "Trap", true, Event::CPU_Tick_Pri);

    Cycles latency = std::dynamic_pointer_cast<SyscallRetryFault>(inst_fault) ?
                     cpu->syscallRetryLatency : trapLatency;

    // hardware transactional memory
    if (inst_fault != nullptr &&
        std::dynamic_pointer_cast<GenericHtmFailureFault>(inst_fault)) {
        // TODO
        // latency = default abort/restore latency
        // could also do some kind of exponential back off if desired
    }

    cpu->schedule(trap, cpu->clockEdge(latency));
    trapInFlight[tid] = true;
    thread[tid]->trapPending = true;
}

void
Commit::generateTCEvent(ThreadID tid)
{
    assert(!trapInFlight[tid]);
    DPRINTF(Commit, "Generating TC squash event for [tid:%i]\n", tid);

    tcSquash[tid] = true;
}

void
Commit::squashAll(ThreadID tid)
{
    if (auto *dip = cpu->getDip();
        dip && curSquashCause[tid] != SquashCause::Trap) {
        dip->setFlushCause(squashAfterInst[tid],
            squashAfterInst[tid] ? Dip::Flush : Dip::UnknownFlush,
            curSquashCause[tid]);
    }
    if (auto *tea = cpu->getTea();
        tea && curSquashCause[tid] != SquashCause::Trap) {
        tea->setFlush(tid, 0, 0, false);
    }

    // If we want to include the squashing instruction in the squash,
    // then use one older sequence number.
    // Hopefully this doesn't mess things up.  Basically I want to squash
    // all instructions of this thread.
    InstSeqNum squashed_inst = rob->isEmpty(tid) ?
        lastCommitedSeqNum[tid] : rob->readHeadInst(tid)->seqNum - 1;

    // All younger instructions will be squashed. Set the sequence
    // number as the youngest instruction in the ROB (0 in this case.
    // Hopefully nothing breaks.)
    youngestSeqNum[tid] = lastCommitedSeqNum[tid];

    rob->squash(squashed_inst, tid);
    changedROBNumEntries[tid] = true;

    if (valuePred)
        valuePred->squash(tid, squashed_inst);

    // Send back the sequence number of the squashed instruction.
    toIEW->commitInfo[tid].doneSeqNum = squashed_inst;
    toIEW->commitInfo[tid].doneMemSeqNum = squashed_inst;
    traceUpdateSquashInfo(tid, squashed_inst);

    // Send back the squash signal to tell stages that they should
    // squash.
    toIEW->commitInfo[tid].squash = true;

    // Send back the rob squashing signal so other stages know that
    // the ROB is in the process of squashing.
    toIEW->commitInfo[tid].robSquashing = true;

    toIEW->commitInfo[tid].squashCause = curSquashCause[tid];

    toIEW->commitInfo[tid].mispredictInst = NULL;
    toIEW->commitInfo[tid].squashInst = NULL;

    set(toIEW->commitInfo[tid].pc, pc[tid]);

    toIEW->commitInfo[tid].squashedTargetId = committedTargetId[tid];
    toIEW->commitInfo[tid].squashedLoopIter = committedLoopIter[tid];

    cpu->mmu->useNewPriv(cpu->getContext(tid));

    squashInflightAndUpdateVersion(tid);
}

void
Commit::squashFromTrap(ThreadID tid)
{
    DPRINTF(Commit,
            "[tid:%i] [squash-source=trap] tick=%llu committedPC=%#lx newPC=%s\n",
            tid,
            (unsigned long long)curTick(),
            (unsigned long)committedPC[tid],
            *pc[tid]);
    curSquashCause[tid] = SquashCause::Trap;
    squashAll(tid);

    toIEW->commitInfo[tid].isTrapSquash = true;
    toIEW->commitInfo[tid].committedPC = committedPC[tid];

    DPRINTF(Commit, "Squashing from trap, restarting at PC %s\n", *pc[tid]);

    thread[tid]->trapPending = false;
    thread[tid]->noSquashFromTC = false;
    trapInFlight[tid] = false;

    trapSquash[tid] = false;

    commitStatus[tid] = ROBSquashing;
    stats.squashDueToTrap[tid]++;
    cpu->activityThisCycle();
}

void
Commit::squashFromTC(ThreadID tid)
{
    DPRINTF(Commit,
            "[tid:%i] [squash-source=tc] tick=%llu newPC=%s\n",
            tid,
            (unsigned long long)curTick(),
            *pc[tid]);
    curSquashCause[tid] = SquashCause::ThreadContext;
    squashAll(tid);

    DPRINTF(Commit, "Squashing from TC, restarting at PC %s\n", *pc[tid]);

    thread[tid]->noSquashFromTC = false;
    assert(!thread[tid]->trapPending);

    commitStatus[tid] = ROBSquashing;
    stats.squashDueToTC[tid]++;
    cpu->activityThisCycle();

    tcSquash[tid] = false;
}

void
Commit::squashFromSquashAfter(ThreadID tid)
{
    if (squashAfterInst[tid]) {
        DPRINTF(Commit,
                "[tid:%i] [squash-source=squashAfter] tick=%llu newPC=%s inst=[sn:%llu]\n",
                tid,
                (unsigned long long)curTick(),
                *pc[tid],
                (unsigned long long)squashAfterInst[tid]->seqNum);
    } else {
        DPRINTF(Commit,
                "[tid:%i] [squash-source=squashAfter] tick=%llu newPC=%s inst=[null]\n",
                tid,
                (unsigned long long)curTick(),
                *pc[tid]);
    }

    curSquashCause[tid] = SquashCause::SquashAfter;
    squashAll(tid);
    if (cpu->isWfiCleaning(tid) && committedFetchBlockValid[tid]) {
        // WFI ends this block. Send it with the squash so Fetch can recover
        // history from its FTQ entry before retiring the entry.
        toIEW->commitInfo[tid].committedFetchBlocks.push_back(
            std::move(committedFetchBlocks[tid]));
        clearCommittedFetchBlock(tid);
    }
    // Make sure to inform the fetch stage of which instruction caused
    // the squash. It'll try to re-fetch an instruction executing in
    // microcode unless this is set.
    toIEW->commitInfo[tid].squashInst = squashAfterInst[tid];
    squashAfterInst[tid] = NULL;

    commitStatus[tid] = ROBSquashing;
    stats.squashDueToSquashAfter[tid]++;
    cpu->activityThisCycle();
}

void
Commit::squashAfter(ThreadID tid, const DynInstPtr &head_inst)
{
    DPRINTF(Commit, "Executing squash after for [tid:%i] inst [sn:%llu]\n",
            tid, head_inst->seqNum);

    assert(!squashAfterInst[tid] || squashAfterInst[tid] == head_inst);
    commitStatus[tid] = SquashAfterPending;
    curSquashCause[tid] = SquashCause::SquashAfter;
    squashAfterInst[tid] = head_inst;
}

bool
Commit::hasExecutedYoungerInst(ThreadID tid, InstSeqNum seq_num) const
{
    for (const auto &inst : rob->getInstList(tid)) {
        if (!inst || inst->isSquashed()) {
            continue;
        }
        if (inst->seqNum > seq_num && inst->isExecuted()) {
            return true;
        }
    }
    return false;
}

void
Commit::resumeWfi(ThreadID tid)
{
    // Waiting is excluded from the progress watchdog; start a fresh interval
    // on wake rather than immediately blaming the intentional sleep time.
    lastCommitCycle[tid] = cpu->curCycle();
}

void
Commit::tick()
{
    wroteToTimeBuffer = false;
    _nextStatus = Inactive;

    if (activeThreads->empty())
        return;

    std::list<ThreadID>::iterator threads = activeThreads->begin();
    std::list<ThreadID>::iterator end = activeThreads->end();

    // Check if any of the threads are done squashing.  Change the
    // status if they are done.
    while (threads != end) {
        ThreadID tid = *threads++;

        // Clear the bit saying if the thread has committed stores
        // this cycle.
        committedStores[tid] = false;

        if (commitStatus[tid] == ROBSquashing) {

            if (rob->isDoneSquashing(tid)) {
                commitStatus[tid] = Running;
                DPRINTF(Commit,"[tid:%i] Switch from ROB squashing to Running.\n", tid);
            } else {
                DPRINTF(Commit,"[tid:%i] Still Squashing, cannot commit any"
                        " insts this cycle.\n", tid);
                if (auto *tea = cpu->getTea()) {
                    tea->markRecovery(tid);
                }
                rob->doSquash(tid);
                changedROBNumEntries[tid] = true;
                toIEW->commitInfo[tid].robSquashing = true;
                toIEW->commitInfo[tid].squashCause = curSquashCause[tid];
                wroteToTimeBuffer = true;
            }
        } else if (commitStatus[tid] == TrapPending) {
            if (auto *tea = cpu->getTea()) {
                tea->markRecovery(tid);
            }
        }
    }
    
    rob->addBorrowingStateHoldCycle();

    commit();

    markCompletedInsts();

    threads = activeThreads->begin();

    while (threads != end) {
        ThreadID tid = *threads++;

        if (!rob->isEmpty(tid) && rob->readHeadInst(tid)->readyToCommit()) {
            // The ROB has more instructions it can commit. Its next status
            // will be active.
            _nextStatus = Active;

            [[maybe_unused]] const DynInstPtr &inst = rob->readHeadInst(tid);

            DPRINTF(Commit,"[tid:%i] Instruction [sn:%llu] PC %s is head of"
                    " ROB and ready to commit\n",
                    tid, inst->seqNum, inst->pcState());

        } else if (!rob->isEmpty(tid)) {
            const DynInstPtr &inst = rob->readHeadInst(tid);

            ppCommitStall->notify(inst);

            DPRINTF(Commit,"[tid:%i] Can't commit, Instruction [sn:%llu] PC "
                    "%s is head of ROB and not ready\n",
                    tid, inst->seqNum, inst->pcState());
            DPRINTF(Counters, "instruction ready tick:%lu\n", inst->readyTick);
            DPRINTF(Commit, "%s\n", inst->staticInst->disassemble(inst->pcState().instAddr()).c_str());
        }

        DPRINTF(Commit, "[tid:%i] ROB has %d insts & %d free entries.\n",
                tid, rob->countInsts(tid), rob->numFreeEntries(tid));
    }


    if (wroteToTimeBuffer) {
        DPRINTF(Activity, "Activity This Cycle.\n");
        cpu->activityThisCycle();
    }

    updateStatus();
    if (traceMaybeExitOnEofDrainFromTick()) {
        return;
    }
}

void
Commit::handleInterrupt()
{
    // Verify that we still have an interrupt to handle
    if (!cpu->checkInterrupts(0)) {
        DPRINTF(Commit, "Pending interrupt is cleared by requestor before "
                "it got handled. Restart fetching from the orig path.\n");
        toIEW->commitInfo[0].clearInterrupt = true;
        interrupt = NoFault;
        avoidQuiesceLiveLock = true;
        return;
    }

    // Wait until all in flight instructions are finished before enterring
    // the interrupt.
    if (canHandleInterrupts && cpu->instList.empty()) {
        // Squash or record that I need to squash this cycle if
        // an interrupt needed to be handled.
        DPRINTF(Commit, "Interrupt detected.\n");

        // Clear the interrupt now that it's going to be handled
        // toIEW->commitInfo[0].clearInterrupt = true;

        assert(!thread[0]->noSquashFromTC);
        thread[0]->noSquashFromTC = true;

        if (cpu->checker) {
            cpu->checker->handlePendingInt();
        }

        // CPU will handle interrupt. Note that we ignore the local copy of
        // interrupt. This is because the local copy may no longer be the
        // interrupt that the interrupt controller thinks is being handled.
        const Fault pending_interrupt = cpu->getInterrupts();
        if (cpu->difftestEnabled()) {
            cpu->difftestRaiseIntr(pending_interrupt);
        }
        traceLogHandleInterrupt(pending_interrupt);
        cpu->mmu->setOldPriv(cpu->getContext(0));
        cpu->processInterrupts(pending_interrupt);

        thread[0]->noSquashFromTC = false;

        commitStatus[0] = TrapPending;

        interrupt = NoFault;

        // Generate trap squash event.
        if (auto *tea = cpu->getTea()) {
            tea->setFlush(0, 0, 0, false);
        }
        if (auto *dip = cpu->getDip()) {
            dip->setFlushCause(nullptr, Dip::UnknownFlush, SquashCause::Trap);
        }
        generateTrapEvent(0, interrupt);

        avoidQuiesceLiveLock = false;
    } else {
        DPRINTF(Commit, "Interrupt pending: instruction is %sin "
                "flight, ROB is %sempty\n",
                canHandleInterrupts ? "not " : "",
                cpu->instList.empty() ? "" : "not " );
    }
}

void
Commit::propagateInterrupt()
{
    // Don't propagate intterupts if we are currently handling a trap or
    // in draining and the last observable instruction has been committed.
    if (commitStatus[0] == TrapPending || interrupt || trapSquash[0] ||
            tcSquash[0] || drainImminent)
        return;

    // Process interrupts if interrupts are enabled, not in PAL
    // mode, and no other traps or external squashes are currently
    // pending.
    // @todo: Allow other threads to handle interrupts.

    // Get any interrupt that happened
    interrupt = cpu->getInterrupts();

    // Tell fetch that there is an interrupt pending.  This
    // will make fetch wait until it sees a non PAL-mode PC,
    // at which point it stops fetching instructions.
    if (interrupt != NoFault)
        toIEW->commitInfo[0].interruptPending = true;
}

void
Commit::commit()
{
    if (FullSystem) {
        // Check if we have a interrupt and get read to handle it
        if (cpu->checkInterrupts(0))
            propagateInterrupt();
    }

    ////////////////////////////////////
    // Check for any possible squashes, handle them first
    ////////////////////////////////////
    std::list<ThreadID>::iterator threads = activeThreads->begin();
    std::list<ThreadID>::iterator end = activeThreads->end();

    int num_squashing_threads = 0;

    while (threads != end) {
        ThreadID tid = *threads++;

        // Not sure which one takes priority.  I think if we have
        // both, that's a bad sign.
        if (trapSquash[tid]) {
            assert(!tcSquash[tid]);
            squashFromTrap(tid);

            // If the thread is trying to exit (i.e., an exit syscall was
            // executed), this trapSquash was originated by the exit
            // syscall earlier. In this case, schedule an exit event in
            // the next cycle to fully terminate this thread
            if (cpu->isThreadExiting(tid))
                cpu->scheduleThreadExitEvent(tid);
        } else if (tcSquash[tid]) {
            assert(commitStatus[tid] != TrapPending);
            squashFromTC(tid);
        } else if (commitStatus[tid] == SquashAfterPending) {
            // A squash from the previous cycle of the commit stage (i.e.,
            // commitInsts() called squashAfter) is pending. Squash the
            // thread now.
            squashFromSquashAfter(tid);
        }

        // Squashed sequence number must be older than youngest valid
        // instruction in the ROB. This prevents squashes from younger
        // instructions overriding squashes from older instructions.
        DPRINTF(Commit, "fromIEW->squash %d, commitStatus %d, fromIEW->squashedSeqNum %d, "
                "includeSquashInst %d, youngestSeqNum %d\n",
                fromIEW->squash[tid], commitStatus[tid], fromIEW->squashedSeqNum[tid],
                fromIEW->includeSquashInst[tid], youngestSeqNum[tid]);
        if (fromIEW->squash[tid] &&
            commitStatus[tid] != TrapPending &&
            fromIEW->squashedSeqNum[tid] <= youngestSeqNum[tid]) {

            if (fromIEW->mispredictInst[tid]) {
                DPRINTF(Commit,
                    "[tid:%i] Squashing due to branch mispred "
                    "PC:%#x [sn:%llu]\n",
                    tid,
                    fromIEW->mispredictInst[tid]->pcState().instAddr(),
                    fromIEW->squashedSeqNum[tid]);
                stats.squashDueToBranch[tid]++;
                curSquashCause[tid] = SquashCause::BranchMispredict;
            } else if (fromIEW->valuePredictionError[tid]) {
                DPRINTF(Commit,
                    "[tid:%i] Squashing due to value prediction error [sn:%llu]\n",
                    tid, fromIEW->squashedSeqNum[tid]);
                stats.squashDueToValuePrediction[tid]++;
                curSquashCause[tid] = SquashCause::ValuePrediction;
            } else if (fromIEW->longLatencyFlush[tid]) {
                DPRINTF(Commit,
                    "[tid:%i] Squashing due to long-latency flush [sn:%llu]\n",
                    tid, fromIEW->squashedSeqNum[tid]);
                stats.squashDueToLongLatencyFlush[tid]++;
                curSquashCause[tid] = SquashCause::LongLatencyFlush;
            } else {
                DPRINTF(Commit,
                    "[tid:%i] Squashing due to order violation [sn:%llu]\n",
                    tid, fromIEW->squashedSeqNum[tid]);
                stats.squashDueToOrderViolation[tid]++;
                curSquashCause[tid] = SquashCause::MemOrderViolation;
            }

            if (auto *tea = cpu->getTea()) {
                if (curSquashCause[tid] == SquashCause::BranchMispredict ||
                    curSquashCause[tid] == SquashCause::MemOrderViolation) {
                    auto cause_inst = fromIEW->mispredictInst[tid];
                    if (!cause_inst) {
                        cause_inst = rob->findInst(
                            tid, fromIEW->squashedSeqNum[tid]);
                    }
                    const auto event =
                        curSquashCause[tid] == SquashCause::BranchMispredict ?
                        TeaEvent::FL_MB : TeaEvent::FL_MO;
                    if (cause_inst) {
                        cause_inst->teaSetEvent(event);
                        if (event == TeaEvent::FL_MO &&
                            cause_inst->isFusion()) {
                            // Match Stalled attribution to the memory member.
                            for (auto *member : cause_inst->teaFusionMembers()) {
                                if (member->isMemRef()) {
                                    cause_inst = member;
                                    break;
                                }
                            }
                        }
                    }
                    const Addr cause_pc = cause_inst ?
                        cause_inst->pcState().instAddr() :
                        fromIEW->pc[tid]->instAddr();
                    const uint16_t cause_psv =
                        (cause_inst ? cause_inst->teaPSV() : 0) |
                        TeaEvent::bit(event);
                    tea->setFlush(tid, cause_pc, cause_psv);
                } else {
                    tea->setFlush(tid, 0, 0, false);
                }
            }

            if (auto *dip = cpu->getDip()) {
                auto cause = fromIEW->mispredictInst[tid];
                if (!cause) {
                    cause = rob->findInst(tid, fromIEW->squashedSeqNum[tid]);
                }
                dip->setFlushCause(cause, Dip::Flush, curSquashCause[tid]);
            }

            DPRINTF(Commit, "[tid:%i] Redirecting to PC %#x\n",
                    tid, *fromIEW->pc[tid]);

            commitStatus[tid] = ROBSquashing;

            // If we want to include the squashing instruction in the squash,
            // then use one older sequence number.
            InstSeqNum squashed_inst = fromIEW->squashedSeqNum[tid];

            const auto redirect = rob->isHybrid() ?
                rob->findInst(tid, squashed_inst) : nullptr;
            if (redirect) {
                squashed_inst = rob->squashHybrid(
                    redirect, fromIEW->includeSquashInst[tid], tid);
            } else {
                if (fromIEW->includeSquashInst[tid]) {
                    --squashed_inst;
                }
                rob->squash(squashed_inst, tid);
            }

            // All stages recover to the same retained prefix.
            youngestSeqNum[tid] = squashed_inst;
            changedROBNumEntries[tid] = true;

            if (valuePred)
                valuePred->squash(tid, squashed_inst);

            toIEW->commitInfo[tid].doneSeqNum = squashed_inst;
            toIEW->commitInfo[tid].doneMemSeqNum = squashed_inst;

            toIEW->commitInfo[tid].squash = true;

            // Send back the rob squashing signal so other stages know that
            // the ROB is in the process of squashing.
            toIEW->commitInfo[tid].robSquashing = true;

            toIEW->commitInfo[tid].squashCause = curSquashCause[tid];

            toIEW->commitInfo[tid].mispredictInst =
                fromIEW->mispredictInst[tid];
            toIEW->commitInfo[tid].branchTaken =
                fromIEW->branchTaken[tid];

            auto squashed_inst_ptr = rob->findInst(tid, squashed_inst);
            toIEW->commitInfo[tid].squashInst = squashed_inst_ptr;
            if (!squashed_inst_ptr) {
                DPRINTF(Commit,
                        "Unable to find squashed instruction in ROB\n");
            }
            toIEW->commitInfo[tid].squashedTargetId = fromIEW->squashedTargetId[tid];
            toIEW->commitInfo[tid].squashedLoopIter = fromIEW->squashedLoopIter[tid];

            if (toIEW->commitInfo[tid].mispredictInst) {
                auto mispredictInst = toIEW->commitInfo[tid].mispredictInst;
                if (cpu->isTraceMode() && mispredictInst->hasTraceBranchInfo()) {
                    toIEW->commitInfo[tid].branchTaken =
                        mispredictInst->traceBranchTaken();
                } else if (mispredictInst->isUncondCtrl()) {
                     toIEW->commitInfo[tid].branchTaken = true;
                }
                ++stats.branchMispredicts[tid];
            }

            set(toIEW->commitInfo[tid].pc, fromIEW->pc[tid]);
            squashInflightAndUpdateVersion(tid);
        }

        if (commitStatus[tid] == ROBSquashing) {
            num_squashing_threads++;
        }
    }

    // If commit is currently squashing, then it will have activity for the
    // next cycle. Set its next status as active.
    if (num_squashing_threads) {
        _nextStatus = Active;
    }

    // If we're not currently squashing, then get instructions.
    moveInstsToBuffer();

    if (num_squashing_threads != numThreads) {
        // Try to commit any instructions.
        commitInsts();
    }

    //Check for any activity
    threads = activeThreads->begin();

    while (threads != end) {
        ThreadID tid = *threads++;

        if (changedROBNumEntries[tid]) {
            toIEW->commitInfo[tid].usedROB = true;

            wroteToTimeBuffer = true;
            changedROBNumEntries[tid] = false;
            if (rob->isEmpty(tid))
                checkEmptyROB[tid] = true;
        }

        // ROB is only considered "empty" for previous stages if: a)
        // ROB is empty, b) there are no outstanding stores, c) IEW
        // stage has received any information regarding stores that
        // committed.
        // c) is checked by making sure to not consider the ROB empty
        // on the same cycle as when stores have been committed.
        // d) no squashAfter is pending
        // @todo: Make this handle multi-cycle communication between
        // commit and IEW.
        if (checkEmptyROB[tid] && rob->isEmpty(tid) &&
            !iewStage->hasStoresToWB(tid) && !committedStores[tid] && commitStatus[tid] != SquashAfterPending) {
            checkEmptyROB[tid] = false;
            toIEW->commitInfo[tid].usedROB = true;
            toIEW->commitInfo[tid].emptyROB = true;
            wroteToTimeBuffer = true;
        }

    }
}

void
Commit::clearCommittedFetchBlock(ThreadID tid)
{
    committedFetchBlockValid[tid] = false;
    committedFetchBlocks[tid] = {};
}

void
Commit::recordCommittedInst(const DynInstPtr &inst)
{
    if (!bp->isBTB()) {
        return;
    }

    const ThreadID tid = inst->threadNumber;
    const auto ftq_id = inst->getFtqId();
    auto &block = committedFetchBlocks[tid];

    if (!committedFetchBlockValid[tid]) {
        committedFetchBlockValid[tid] = true;
        block.tid = tid;
        block.ftqId = ftq_id;
    } else if (block.ftqId != ftq_id) {
        panic_if(
            ftq_id < block.ftqId,
            "Committed FTQ ID moved backwards for tid %u: %llu -> %llu",
            tid, static_cast<unsigned long long>(block.ftqId),
            static_cast<unsigned long long>(ftq_id));

        DPRINTF(Commit,
                "Emit committed FetchBlock tid %u FTQ %llu: %zu branches\n",
                tid, static_cast<unsigned long long>(block.ftqId),
                block.branches.size());
        toIEW->commitInfo[tid].committedFetchBlocks.push_back(
            std::move(block));

        block = {};
        block.tid = tid;
        block.ftqId = ftq_id;
    }

    if (inst->isControl() && !inst->isNonSpeculative()) {
        block.branches.push_back(makeBranchOutcome(inst));
    }
}

void
Commit::updateMstatusSd(ThreadID tid){
    RiscvISA::STATUS mstatus = cpu->readMiscRegNoEffect(RiscvISA::MiscRegIndex::MISCREG_STATUS, tid);
    mstatus.sd = (mstatus.fs == 3) || (mstatus.vs == 3);
    cpu->setMiscRegNoEffect(RiscvISA::MiscRegIndex::MISCREG_STATUS, (RegVal)mstatus, tid);
}

void
Commit::updateCommittedBranchHistory(ThreadID tid, const DynInstPtr &inst)
{
    if (!inst->isControl() ||
        (inst->isDirectCtrl() && inst->isUncondCtrl())) {
        return;
    }

    const auto &resolved_pc = inst->pcState().as<RiscvISA::PCState>();
    branchInfo branch_info = {
        inst->isIndirectCtrl(),
        resolved_pc.branching(),
        resolved_pc.npc(),
        inst->seqNum,
        resolved_pc.instAddr(),
    };
    committedBranchHistory[tid].push_front(branch_info);
    if (committedBranchHistory[tid].size() > MAX_BRANCH_HISTORY) {
        committedBranchHistory[tid].pop_back();
    }
}

bool
Commit::handleMdpViolation(const DynInstPtr &head_inst, ThreadID tid)
{
    if (!mdpViolationAtCommit || !head_inst->isLoad() ||
        !head_inst->memDepInfo.violationPending) {
        return false;
    }

    const auto &mdp_info = head_inst->memDepInfo;
    if (mdp_info.violatingStoreSeqNum == 0) {
        // A malformed pending marker must not block the ROB forever.
        head_inst->memDepInfo.violationPending = false;
        return false;
    }

    DPRINTF(Commit,
            "[tid:%i] [sn:%llu] Handling deferred RAW MDP violation at "
            "Commit, store [sn:%llu] load PC %s\n",
            tid, head_inst->seqNum, mdp_info.violatingStoreSeqNum,
            head_inst->pcState());

    // Commit-time PHAST training intentionally uses only resolved, committed
    // branch outcomes. StoreSet training uses the same violation entry point.
    if (iewStage->instQueue.usesPHAST(tid) || enableStoreSetTrain) {
        iewStage->instQueue.violation(
            mdp_info.violatingStoreSeqNum, mdp_info.violatingStorePC,
            head_inst, committedBranchHistory[tid]);
    }
    head_inst->memDepInfo.violationPending = false;

    // Do not retire the violating load. Keep the last older instruction in
    // the ROB and refetch from the violating load's resolved PC.
    InstSeqNum squashed_inst = head_inst->seqNum - 1;
    if (auto *tea = cpu->getTea()) {
        head_inst->teaSetEvent(TeaEvent::FL_MO);
        const DynInst *cause_inst = head_inst.get();
        if (head_inst->isFusion()) {
            for (auto *member : head_inst->teaFusionMembers()) {
                if (member->isMemRef()) {
                    cause_inst = member;
                    break;
                }
            }
        }
        tea->setFlush(tid, cause_inst->pcState().instAddr(),
                      cause_inst->teaPSV());
    }
    if (auto *dip = cpu->getDip()) {
        dip->setFlushCause(head_inst, Dip::Flush,
                           SquashCause::MemOrderViolation);
    }
    if (rob->isHybrid()) {
        squashed_inst = rob->squashHybrid(head_inst, true, tid);
    } else {
        rob->squash(squashed_inst, tid);
    }
    youngestSeqNum[tid] = squashed_inst;
    changedROBNumEntries[tid] = true;

    if (valuePred) {
        valuePred->squash(tid, squashed_inst);
    }

    toIEW->commitInfo[tid].doneSeqNum = squashed_inst;
    toIEW->commitInfo[tid].doneMemSeqNum = squashed_inst;

    traceUpdateSquashInfo(tid, squashed_inst);
    toIEW->commitInfo[tid].isDeferedMDPSquash = true;
    toIEW->commitInfo[tid].squash = true;
    toIEW->commitInfo[tid].robSquashing = true;
    toIEW->commitInfo[tid].mispredictInst = nullptr;
    // Match the ordinary IEW order-violation path: squashInst identifies the
    // last instruction retained in the ROB, while pc points at the load that
    // must be refetched.  Passing the load itself would make Fetch treat the
    // discarded instruction as the recovery anchor.
    toIEW->commitInfo[tid].squashInst = rob->findInst(tid, squashed_inst);
    toIEW->commitInfo[tid].squashedTargetId = head_inst->getFtqId();
    toIEW->commitInfo[tid].squashedLoopIter = head_inst->getLoopIteration();
    set(pc[tid], head_inst->pcState());
    set(toIEW->commitInfo[tid].pc, pc[tid]);
    squashInflightAndUpdateVersion(tid);

    commitStatus[tid] = ROBSquashing;
    ++stats.mdpViolationSquashes;
    ++stats.squashDueToOrderViolation[tid];
    wroteToTimeBuffer = true;
    cpu->activityThisCycle();
    return true;
}

void
Commit::commitInsts()
{
    ////////////////////////////////////
    // Handle commit
    // Note that commit will be handled prior to putting new
    // instructions in the ROB so that the ROB only tries to commit
    // instructions it has in this current cycle, and not instructions
    // it is writing in during this cycle.  Can't commit and squash
    // things at the same time...
    ////////////////////////////////////

    DPRINTF(Commit, "Trying to commit instructions in the ROB.\n");

    // Interrupt delivery must also run after the pipeline drains, when no
    // commit group remains to enter the retirement loop. Interrupts currently
    // target thread 0, so use its transaction state even in SMT mode.
    if (interrupt != NoFault) {
        if (executingHtmTransaction(0)) {
            cpu->clearInterrupts(0);
            toIEW->commitInfo[0].clearInterrupt = true;
            interrupt = NoFault;
            avoidQuiesceLiveLock = true;
        } else {
            handleInterrupt();
        }
    }

    unsigned num_committed = 0;
    unsigned completed_entries = 0;
    uint64_t checked_entry = 0;
    std::array<unsigned, MaxThreads> num_committed_per_thread = {};
    std::array<unsigned, MaxThreads> commit_width_per_thread = {};

    DynInstPtr head_inst;

    int commit_width = 0;
    for (ThreadID tid : *activeThreads) {
        commit_width_per_thread[tid] = rob->isHybrid() ? 0 :
            rob->countInstsOfGroups(tid, commitWidth);
        commit_width += commit_width_per_thread[tid];
    }

    if (commit_width >= 0) {
        cpu->activityThisCycle();
    }

    // Commit each thread independently for up to its local commit window.
    for (ThreadID commit_thread : *activeThreads) {
        if (commitStatus[commit_thread] != Running &&
            commitStatus[commit_thread] != Idle &&
            commitStatus[commit_thread] != FetchTrapPending) {
            continue;
        }

        while ((rob->isHybrid() ?
                (completed_entries < commitWidth &&
                 !rob->isEmpty(commit_thread)) :
                (num_committed < commit_width &&
                 num_committed_per_thread[commit_thread] <
                     commit_width_per_thread[commit_thread])) &&
               (commitStatus[commit_thread] == Running ||
                commitStatus[commit_thread] == Idle ||
                commitStatus[commit_thread] == FetchTrapPending)) {
            head_inst = rob->readHeadInst(commit_thread);

            if (!head_inst) {
                break;
            }
            DynInstPtr group_blocker = head_inst;
            // Scan at most one bounded entry per selection. Fault/non-spec
            // escape paths still require every following head to be ready.
            const bool entry_ready = rob->isHybrid() &&
                checked_entry == head_inst->hybridEntryId ?
                head_inst->readyToCommit() :
                rob->isHeadGroupReady(commit_thread, &group_blocker);
            if (!entry_ready) {
                if (auto *tea = cpu->getTea()) {
                    tea->stall(commit_thread, group_blocker);
                }
                if (debug::Commit && head_inst->readyToCommit()) {
                    InstSeqNum seqnum =
                        rob->getHeadGroupLastDoneSeq(commit_thread);
                    DPRINTF(
                        Commit,
                        "[sn:%llu] Head is ready to commit, but the group "
                        "is not all ready, last done inst [sn:%llu]\n",
                        head_inst->seqNum, seqnum);
                }
                break;
            }

            ThreadID tid = head_inst->threadNumber;
            checked_entry = head_inst->hybridEntryId;
            const bool finishes_entry = rob->isHybrid() &&
                rob->headGroupSize(tid) == 1;

            assert(tid == commit_thread);

            DPRINTF(Commit,
                    "Trying to commit head instruction, [tid:%i] [sn:%llu]\n",
                    tid, head_inst->seqNum);

            if (!head_inst->isSquashed() &&
                handleMdpViolation(head_inst, tid)) {
                break;
            }

            // If the head instruction is squashed, it is ready to retire
            // (be removed from the ROB) at any time.
            if (head_inst->isSquashed()) {

                DPRINTF(Commit, "Retiring squashed instruction from "
                        "ROB.\n");

                rob->drainSquashedHead(commit_thread);
                if (finishes_entry) {
                    ++completed_entries;
                    stats.hybridDrainedEntries++;
                }

                if (!mdpViolationAtCommit && head_inst->isLoad() &&
                    head_inst->memDepInfo.violatingStoreSeqNum &&
                    !head_inst->memDepInfo.violationTrained &&
                    iewStage->instQueue.usesPHAST(tid)) {
                    iewStage->instQueue.violation(
                        head_inst->memDepInfo.violatingStoreSeqNum,
                        head_inst->memDepInfo.violatingStorePC,
                        head_inst, committedBranchHistory[tid]);
                }
                if (mdpViolationAtCommit) {
                    head_inst->memDepInfo.violationPending = false;
                }

                ++stats.commitSquashedInsts;
                // Notify potential listeners that this instruction is squashed
                ppSquash->notify(head_inst);

                // Record that the number of ROB entries has changed.
                changedROBNumEntries[tid] = true;
            } else {
                set(pc[tid], head_inst->pcState());
                traceMaybeInjectCtrlFlowChangeFault(tid, head_inst);

                // Try to commit the head instruction.
                bool logical_trace_record_retired = false;
                bool commit_success = commitHead(
                    head_inst, num_committed_per_thread[tid],
                    logical_trace_record_retired);

                if (commit_success) {
                    if (finishes_entry) {
                        ++completed_entries;
                        stats.hybridCommittedEntries++;
                    }
                    recordCommittedInst(head_inst);
                    if (cpu->perfCCT->enabled()) {
                        cpu->perfCCT->updateInstPos(head_inst->seqNum,
                                                    PerfRecord::AtCommit);
                        auto res = head_inst->getResult();
                        if (res.is<RegVal>()) {
                            cpu->perfCCT->updateInstMeta(
                                head_inst->seqNum, InstDetail::Result,
                                res.as<RegVal>());
                        }
                        cpu->perfCCT->commitMeta(head_inst->seqNum);
                    }

                    DPRINTF(CommitTrace, "CT [tid:%d]: %s\n",
                            head_inst->threadNumber,
                            head_inst->genDisassembly());

                    recordRetirementCycle(tid, head_inst->mispredicted());
                    const auto &head_rv_pc =
                        head_inst->pcState().as<RiscvISA::PCState>();
                    if (bp->isBTB()) {
                        auto dbbtb = dynamic_cast<
                            branch_prediction::btb_pred::
                                DecoupledBPUWithBTB *>(bp);
                        bool miss = head_inst->mispredicted();
                        if (head_inst->isReturn()) {
                            DPRINTF(RAS, "commit inst PC %x miss %d real target %x pred target %x\n",
                                    head_inst->pcState().instAddr(), miss,
                                    head_rv_pc.npc(), *(head_inst->predPC));
                        }

                        // FIXME: ignore mret/sret/uret in correspond with RTL
                        if (!head_inst->isNonSpeculative() && head_inst->isControl()) {
                            dbbtb->commitBranch(head_inst, miss);
                            if (!head_inst->isReturn() &&
                                head_inst->isIndirectCtrl() && miss) {
                                misPredIndirect[head_inst->pcState().instAddr()]++;
                            }
                        }
                        dbbtb->notifyInstCommit(head_inst);
                    }
                        if (traceMaybeExitOnLastTraceInst(head_inst)) {
                            return;
                        }

                      // Vector loads write architectural vector registers.
                      // Mark mstatus.VS dirty when the instruction commits.
                      if (head_inst->isVector() && head_inst->isLoad()) {
                          RiscvISA::STATUS status =
                              cpu->readMiscRegNoEffect(
                                  RiscvISA::MiscRegIndex::MISCREG_STATUS,
                                  tid);
                          status.sd = 1;
                          status.vs = 3;
                          cpu->setMiscRegNoEffect(
                              RiscvISA::MiscRegIndex::MISCREG_STATUS,
                              (RegVal)status, tid);
                      }

                    if (head_inst->isUpdateVsstatusSd()) {
                        auto v = cpu->readMiscRegNoEffect(
                            RiscvISA::MiscRegIndex::MISCREG_VIRMODE, tid);
                        RiscvISA::HSTATUS hstatus =
                            cpu->readMiscRegNoEffect(
                                RiscvISA::MiscRegIndex::MISCREG_HSTATUS, tid);
                        RiscvISA::VSSTATUS vsstatus =
                            cpu->readMiscRegNoEffect(RiscvISA::MiscRegIndex::MISCREG_VSSTATUS, tid);
                        RiscvISA::VSSTATUS32 vsstatus32 =
                            cpu->readMiscRegNoEffect(RiscvISA::MiscRegIndex::MISCREG_VSSTATUS, tid);

                        if (v) {
                            if (hstatus.vsxl ==1) {
                                vsstatus32.sd = (vsstatus32.fs == 3) || (vsstatus32.vs == 3);
                                cpu->setMiscRegNoEffect(
                                    RiscvISA::MiscRegIndex::MISCREG_VSSTATUS,
                                    (RegVal)vsstatus32, tid);
                            } else {
                                vsstatus.sd = (vsstatus.fs == 3) || (vsstatus.vs == 3);
                                cpu->setMiscRegNoEffect(
                                    RiscvISA::MiscRegIndex::MISCREG_VSSTATUS,
                                    (RegVal)vsstatus, tid);
                            }
                        }

                    }
                    if (head_inst->isUpdateMstatusSd()) {
                        updateMstatusSd(tid);
                    }

                    ++num_committed;
                    ++num_committed_per_thread[tid];
                    stats.committedInstType[tid][head_inst->opClass()]++;
                    ppCommit->notify(head_inst);

                    // hardware transactional memory

                    // update nesting depth
                    if (head_inst->isHtmStart())
                        htmStarts[tid]++;

                    // sanity check
                    if (head_inst->inHtmTransactionalState()) {
                        assert(executingHtmTransaction(tid));
                    } else {
                        assert(!executingHtmTransaction(tid));
                    }

                    // update nesting depth
                    if (head_inst->isHtmStop())
                        htmStops[tid]++;

                    changedROBNumEntries[tid] = true;

                    // Set the doneSeqNum to the youngest committed instruction.
                    toIEW->commitInfo[tid].doneSeqNum = head_inst->seqNum;
                    toIEW->commitInfo[tid].retiredSeqNum = head_inst->seqNum;

                    if (head_inst->getFtqId() > 1) {
                        toIEW->commitInfo[tid].doneFtqId = head_inst->getFtqId() - 1;
                    }
                    committedTargetId[tid] = head_inst->getFtqId();
                    committedLoopIter[tid] = head_inst->getLoopIteration();

                    if (tid == 0)
                        canHandleInterrupts = !head_inst->isDelayedCommit();

                    // at this point store conditionals should either have
                    // been completed or predicated false
                    assert(!head_inst->isStoreConditional() ||
                        head_inst->isCompleted() ||
                        !head_inst->readPredicate());

                    // Updates misc. registers.
                    head_inst->updateMiscRegs();
                    if (head_inst->staticInst->isVectorConfig()) {
                        auto vset = static_cast<RiscvISA::VConfOp *>(
                            head_inst->staticInst.get());
                        if (!(vset->vtypeIsImm)) {
                            auto tc = head_inst->tcBase();
                            RiscvISA::VTYPE new_vtype =
                                head_inst->readMiscReg(
                                    RiscvISA::MISCREG_VTYPE);
                            tc->getDecoderPtr()->as<RiscvISA::Decoder>().setVtype(new_vtype);
                        }
                        if (hasExecutedYoungerInst(tid, head_inst->seqNum)) {
                            DPRINTF(Commit,
                                    "[tid:%i] [sn:%llu] Vector config "
                                    "committed with executed younger "
                                    "instructions in ROB, squash younger "
                                    "instructions.\n",
                                    tid, head_inst->seqNum);
                            squashAfter(tid, head_inst);
                        }
                    }
                    if (head_inst->isFloating() && head_inst->isLoad()) {
                        RiscvISA::STATUS status = cpu->readMiscRegNoEffect(
                            RiscvISA::MiscRegIndex::MISCREG_STATUS, tid);
                        status.sd = 1;
                        status.fs = 3;
                        cpu->setMiscRegNoEffect(
                            RiscvISA::MiscRegIndex::MISCREG_STATUS,
                            (RegVal)status, tid);
                    }
                    if (head_inst->isUpdateVsstatusSd()) {
                        auto v = cpu->readMiscRegNoEffect(
                            RiscvISA::MiscRegIndex::MISCREG_VIRMODE, tid);
                        RiscvISA::HSTATUS hstatus =
                            cpu->readMiscRegNoEffect(
                                RiscvISA::MiscRegIndex::MISCREG_HSTATUS, tid);
                        RiscvISA::VSSTATUS vsstatus =
                            cpu->readMiscRegNoEffect(RiscvISA::MiscRegIndex::MISCREG_VSSTATUS, tid);
                        RiscvISA::VSSTATUS32 vsstatus32 =
                            cpu->readMiscRegNoEffect(RiscvISA::MiscRegIndex::MISCREG_VSSTATUS, tid);

                        if (v) {
                            if (hstatus.vsxl ==1) {
                                vsstatus32.sd = (vsstatus32.fs == 3) || (vsstatus.vs == 3);
                                cpu->setMiscRegNoEffect(
                                    RiscvISA::MiscRegIndex::MISCREG_VSSTATUS,
                                    (RegVal)vsstatus32, tid);
                            } else {
                                vsstatus.sd = (vsstatus.fs == 3) || (vsstatus.vs == 3);
                                cpu->setMiscRegNoEffect(
                                    RiscvISA::MiscRegIndex::MISCREG_VSSTATUS,
                                    (RegVal)vsstatus, tid);
                            }
                        }

                    }

                    if (cpu->difftestEnabled()) {
                        diffInst(tid, head_inst);
                    }

                    if (head_inst->isLoad()) {
                        Addr load_pc = head_inst->pcState().instAddr();
                        Addr load_addr = head_inst->physEffAddr;
                        if (loadTripleCounter) {
                            char buffer[8] = {0};
                            if (head_inst->memData) {
                                std::memcpy(buffer, head_inst->memData,
                                            std::min<size_t>(head_inst->effSize,
                                                            sizeof(buffer)));
                            }
                            Addr load_value = *((uint64_t *)buffer);
                            bool hit = loadTripleCounter->update(
                                load_pc, load_addr, load_value);
                            if (hit) {
                                // same PC && same addr && same value
                                stats.loadTriple++;
                            }
                        }
                        // EA reuse: compare to last committed EA of same static load
                        auto itEA = lastLoadEA.find(load_pc);
                        if (itEA != lastLoadEA.end() && itEA->second == load_addr) {
                            stats.loadEAReused++;
                        }
                        lastLoadEA[load_pc] = load_addr;
                        // Producer stability: only if this load had a forwarding producer
                        if (head_inst->hasProducerStorePC()) {
                            stats.loadsWithProducer++;
                            const Addr prodPC = head_inst->producerStorePC();
                            auto itP = lastLoadProducerStorePC.find(load_pc);
                            if (itP != lastLoadProducerStorePC.end() && itP->second == prodPC) {
                                stats.producerStable++;
                            }
                            lastLoadProducerStorePC[load_pc] = prodPC;

                        // optional: clear after use to avoid confusing later stages
                        head_inst->clearProducerStorePC();
                        }
                    }


                    // Check instruction execution if it successfully commits and
                    // is not carrying a fault.
                    if (cpu->checker) {
                        cpu->checker->verify(head_inst);
                    }

                    cpu->traceFunctions(pc[tid]->instAddr());
                    traceOnCommit(tid, head_inst);

                    head_inst->staticInst->advancePC(*pc[tid]);

                    // Keep track of the last sequence number commited
                    lastCommitedSeqNum[tid] = head_inst->seqNum;

                    // If this is an instruction that doesn't play nicely with
                    // others squash everything and restart fetch
                    if (head_inst->isSquashAfter())
                        squashAfter(tid, head_inst);

                    if (drainPending) {
                        if (pc[tid]->microPC() == 0 && interrupt == NoFault &&
                            !thread[tid]->trapPending) {
                            // Last architectually committed instruction.
                            // Squash the pipeline, stall fetch, and use
                            // drainImminent to disable interrupts
                            DPRINTF(Drain, "Draining: %i:%s\n", tid, *pc[tid]);
                            squashAfter(tid, head_inst);
                            cpu->commitDrained(tid);
                            drainImminent = true;
                        }
                    }

                    bool onInstBoundary = !head_inst->isMicroop() ||
                                        head_inst->isLastMicroop() ||
                                        !head_inst->isDelayedCommit();

                    if (onInstBoundary) {
                        int count = 0;
                        Addr oldpc;
                        // Make sure we're not currently updating state while
                        // handling PC events.
                        assert(!thread[tid]->noSquashFromTC &&
                            !thread[tid]->trapPending);
                        do {
                            oldpc = pc[tid]->instAddr();
                            thread[tid]->pcEventQueue.service(
                                    oldpc, thread[tid]->getTC());
                            count++;
                        } while (oldpc != pc[tid]->instAddr());
                        if (count > 1) {
                            DPRINTF(Commit,
                                    "PC skip function event, stopping commit\n");
                            break;
                        }
                            traceOnMacroCommit(tid);
                        }

                    if (head_inst->isQuiesce() && head_inst->isSquashAfter() &&
                        head_inst->staticInst->getName() == "wfi") {
                        // Privilege checks, architectural retirement and
                        // difftest have completed before entering this state.
                        cpu->beginWfi(tid, head_inst->pcState().instAddr());
                    }

                    // Check if an instruction just enabled interrupts and we've
                    // previously had an interrupt pending that was not handled
                    // because interrupts were subsequently disabled before the
                    // pipeline reached a place to handle the interrupt. In that
                    // case squash now to make sure the interrupt is handled.
                    //
                    // If we don't do this, we might end up in a live lock
                    // situation.
                    if (!interrupt && avoidQuiesceLiveLock &&
                        onInstBoundary && cpu->checkInterrupts(0))
                        squashAfter(tid, head_inst);
                } else {
                    if (auto *tea = cpu->getTea()) {
                        tea->stall(tid, head_inst);
                    }
                    if (logical_trace_record_retired) {
                        recordRetirementCycle(tid, false);
                        ++num_committed;
                        ++num_committed_per_thread[tid];
                    }
                    DPRINTF(Commit, "Unable to commit head instruction PC:%s "
                            "[tid:%i] [sn:%llu].\n",
                            head_inst->pcState(), tid ,head_inst->seqNum);
                    break;
                }
            }
        }
    }

    // if store was at head group and fronts were all readytocommit
    // then the store can be written to storebuffer
    for (int tid = 0; tid < MaxThreads; tid++) {
        if (!rob->isHybrid() || !toIEW->commitInfo[tid].squash) {
            toIEW->commitInfo[tid].doneMemSeqNum = std::max(
                toIEW->commitInfo[tid].doneSeqNum,
                rob->getHeadGroupLastDoneSeq(tid));
        }

        InstSeqNum robheadSeqNum = 0;
        if (auto& it = rob->readHeadInst(tid)) {
            robheadSeqNum = it->seqNum;
        }
        toIEW->commitInfo[tid].robheadSeqNum = robheadSeqNum;
    }

#if GEM5_ENABLE_MATRIX
    rob->issueMatrixAmu();

#endif
    DPRINTF(CommitRate, "%i\n", num_committed);
    stats.numCommittedDist.sample(num_committed);

    assert(!rob->isHybrid() || completed_entries <= commitWidth);
    if ((rob->isHybrid() ? completed_entries : num_committed) == commitWidth) {
        stats.commitEligibleSamples++;
    }
}



void
Commit::diffInst(ThreadID tid, const DynInstPtr &inst) {
    cpu->diffInfo.lastCommittedMsg.push(inst);
    if (cpu->diffInfo.lastCommittedMsg.size() > 20) {
        cpu->diffInfo.lastCommittedMsg.pop();
    }
    cpu->diffInfo.inst = inst->staticInst;
    cpu->diffInfo.pc = &inst->pcState();
    cpu->diffInfo.instFault = inst->getFault();
    for (int i = 0; i < inst->numDestRegs(); i++) {
        const auto &dest = inst->destRegIdx(i);
        if ((dest.isFloatReg() || dest.isIntReg()) && !dest.isZeroReg()) {
            cpu->diffInfo.scalarResults.at(i) = cpu->getArchReg(dest, tid);
        } else if (dest.isVecReg() && dest.index() < 32) {
            cpu->getArchReg(dest, &(cpu->diffInfo.vecResult), tid);
        }
    }
    cpu->diffInfo.curInstStrictOrdered =
        inst->strictlyOrdered();
    cpu->diffInfo.physEffAddr = inst->physEffAddr;
    cpu->diffInfo.effSize = inst->effSize;
    cpu->diffInfo.loadSnapshot = inst->loadSnapshot.get();
    cpu->diffInfo.legacyLoadData = cpu->system->params().golden_mem_at_write ?
        nullptr : inst->memData;
    cpu->diffInfo.amo = inst->xsMeta->difftestAmo.get();
    if (inst->isAtomic() && cpu->system->multiContextDifftest() &&
        !cpu->system->params().golden_mem_at_write) {
        const size_t size = std::min<size_t>(
            inst->effSize, sizeof(cpu->diffInfo.amoOldGoldenValue));
        std::memcpy(cpu->diffInfo.amoOldGoldenValue,
                    inst->getAmoOldGoldenValuePtr(), size);
    }
    cpu->difftestStep(tid, inst->seqNum);
#if GEM5_ENABLE_MATRIX
    cpu->checkMatrixCommit(tid, inst);
#endif
}


/**
 * Try to commit the ROB head, handling execution constraints and faults.
 * Return true on successful retirement and notify the value predictor.
 */
bool
Commit::commitHead(const DynInstPtr &head_inst, unsigned inst_num,
                   bool &logical_trace_record_retired)
{
    assert(head_inst);
    logical_trace_record_retired = false;

    ThreadID tid = head_inst->threadNumber;

    // If the instruction is not executed yet, then it will need extra
    // handling.  Signal backwards that it should be executed.
    if (!head_inst->isExecuted()) {
        // Make sure we are only trying to commit un-executed instructions we
        // think are possible.
        assert(head_inst->isNonSpeculative() || head_inst->isStoreConditional()
               || head_inst->isReadBarrier() || head_inst->isWriteBarrier()
               || head_inst->isAtomic()
               || (head_inst->isLoad() && head_inst->strictlyOrdered()));

        DPRINTF(Commit,
                "Encountered a barrier or non-speculative "
                "instruction [tid:%i] [sn:%llu] "
                "at the head of the ROB, PC %s.\n",
                tid, head_inst->seqNum, head_inst->pcState());

        // Memory-ordering instructions such as sfence.vma and architectural
        // fence must not execute until older stores are visible. RISC-V AMO
        // fence micro-ops are already ordered by the normal barrier path and
        // should not force a full store-buffer drain.
        const bool is_ordering_barrier =
            head_inst->isReadBarrier() || head_inst->isWriteBarrier();
        const bool is_amo_fence_microop =
            is_ordering_barrier && head_inst->isMicroop() &&
            !head_inst->isNonSpeculative();
        const bool needs_store_drain =
            head_inst->isMemRef() || head_inst->isReturn() ||
            (is_ordering_barrier && !is_amo_fence_microop);
        const bool stores_drained =
            !needs_store_drain || iewStage->flushStores(tid, head_inst->seqNum);
        if (needs_store_drain && (inst_num > 0 || !stores_drained)) {
            DPRINTF(Commit,
                    "[tid:%i] [sn:%llu] "
                    "Waiting for all stores to writeback.\n",
                    tid, head_inst->seqNum);
            return false;
        }

        toIEW->commitInfo[tid].nonSpecSeqNum = head_inst->seqNum;

        // Change the instruction so it won't try to commit again until
        // it is executed.
        head_inst->clearCanCommit();

        if (head_inst->isLoad() && head_inst->strictlyOrdered()) {
            DPRINTF(Commit, "[tid:%i] [sn:%llu] "
                    "Strictly ordered load, PC %s.\n",
                    tid, head_inst->seqNum, head_inst->pcState());
            toIEW->commitInfo[tid].strictlyOrdered = true;
            toIEW->commitInfo[tid].strictlyOrderedLoad = head_inst;
        } else {
            ++stats.commitNonSpecStalls;
        }

        return false;
    }

    // Check if the instruction caused a fault.  If so, trap.
    Fault inst_fault = head_inst->getFault();

    // hardware transactional memory
    // if a fault occurred within a HTM transaction
    // ensure that the transaction aborts
    if (inst_fault != NoFault && head_inst->inHtmTransactionalState()) {
        // There exists a generic HTM fault common to all ISAs
        if (!std::dynamic_pointer_cast<GenericHtmFailureFault>(inst_fault)) {
            DPRINTF(HtmCpu, "%s - fault (%s) encountered within transaction"
                            " - converting to GenericHtmFailureFault\n",
            head_inst->staticInst->getName(), inst_fault->name());
            inst_fault = std::make_shared<GenericHtmFailureFault>(
                head_inst->getHtmTransactionUid(),
                HtmFailureFaultCause::EXCEPTION);
        }
        // If this point is reached and the fault inherits from the HTM fault,
        // then there is no need to raise a new fault
    }

    // Stores mark themselves as completed.
    if (!head_inst->isStore() && inst_fault == NoFault) {
        head_inst->setCompleted();
    }

    if (inst_fault != NoFault) {
        traceLogInstFault(head_inst, inst_fault);
        if (!iewStage->flushStores(tid, head_inst->seqNum) || inst_num > 0) {
            DPRINTF(Commit,
                    "[tid:%i] [sn:%llu] "
                    "Stores outstanding, fault must wait.\n",
                    tid, head_inst->seqNum);
            return false;
        }

        if (head_inst->staticInst->isFusion()) {
            // re-execute the fusion instruction and notify decode
            // do not fuse again
            inst_fault = std::make_shared<ReExec>();
            decodeStage->setIgnoreNextFusion(head_inst->getPC());
            DPRINTF(Commit, "Fault on fusion instruction, re-execute without fusion, PC %s\n",
                    head_inst->pcState());
        }

        if (faultNum.find(inst_fault->exception()) != faultNum.end()) {
            stats.pagefaulttimes[tid]++;
        }

        head_inst->setCompleted();

        // If instruction has faulted, let the checker execute it and
        // check if it sees the same fault and control flow.
        if (cpu->checker) {
            // Need to check the instruction before its fault is processed
            cpu->checker->verify(head_inst);
        }

        assert(!thread[tid]->noSquashFromTC);

        // Mark that we're in state update mode so that the trap's
        // execution doesn't generate extra squashes.
        thread[tid]->noSquashFromTC = true;

        // Execute the trap.  Although it's slightly unrealistic in
        // terms of timing (as it doesn't wait for the full timing of
        // the trap event to complete before updating state), it's
        // needed to update the state as soon as possible.  This
        // prevents external agents from changing any specific state
        // that the trap need.
        cpu->mmu->setOldPriv(cpu->getContext(tid));
        cpu->trap(inst_fault, tid,
                  head_inst->notAnInst() ? nullStaticInstPtr :
                      head_inst->staticInst);

        // TraceCtrlFlowFault redirects to the source-record successor and
        // intentionally keeps the faulting DynInst in the ROB for squash.
        // Its source record still defines one trace ROI instruction, so count
        // it once after the redirect without entering the normal ROB-retire
        // path below.
        logical_trace_record_retired =
            traceAccountInjectedCtrlFlowRecord(tid, head_inst);

        // Exit state update mode to avoid accidental updating.
        thread[tid]->noSquashFromTC = false;

        commitStatus[tid] = TrapPending;

        DPRINTF(
            Commit,
            "[tid:%i] [sn:%llu] %s Committing instruction with fault %s\n",
            tid, head_inst->seqNum,
            head_inst->staticInst->disassemble(
                head_inst->pcState().instAddr()).c_str(), inst_fault->name());

        updateCommittedBranchHistory(tid, head_inst);


        if (head_inst->traceData) {
            // We ignore ReExecution "faults" here as they are not real
            // (architectural) faults but signal flush/replays.
            if (debug::ExecFaulting
                && dynamic_cast<ReExec*>(inst_fault.get()) == nullptr) {

                head_inst->traceData->setFaulting(true);
                head_inst->traceData->setFetchSeq(head_inst->seqNum);
                head_inst->traceData->setCPSeq(thread[tid]->numOp);
                head_inst->traceData->dump();
            }
            delete head_inst->traceData;
            head_inst->traceData = NULL;
        }

        if (cpu->difftestEnabled() && inst_fault->isFromISA()) {
            auto priv = cpu->readMiscRegNoEffect(
                RiscvISA::MiscRegIndex::MISCREG_PRV, tid);
            RegVal cause = 0;
            if (priv == RiscvISA::PRV_M) {
                DPRINTF(Commit, "Force to raise exception at machine mode\n");
                cause = cpu->readMiscReg(
                    RiscvISA::MiscRegIndex::MISCREG_MCAUSE, tid);
            } else if (priv == RiscvISA::PRV_S) {
                DPRINTF(Commit, "Force to raise exception at supvs mode\n");
                cause = cpu->readMiscReg(
                    RiscvISA::MiscRegIndex::MISCREG_SCAUSE, tid);
            } else {
                DPRINTF(Commit,
                        "Trap ended in unexpected PRV_U, fallback to MCAUSE\n");
                assert(priv == RiscvISA::PRV_U);
                cause = cpu->readMiscReg(
                    RiscvISA::MiscRegIndex::MISCREG_MCAUSE, tid);
            }
            auto exception_no = inst_fault->exception();
            if (faultNum.find(exception_no) != faultNum.end()) {
                DPRINTF(Commit, "Force to raise No.%lu exception at page fault\n", exception_no);
                cpu->setExceptionGuideExecInfo(
                    exception_no, cpu->readMiscReg(RiscvISA::MiscRegIndex::MISCREG_MTVAL, tid),
                    cpu->readMiscReg(RiscvISA::MiscRegIndex::MISCREG_STVAL, tid), false, 0, tid);
            }
            if (cause == RiscvISA::ExceptionCode::ECALL_USER ||
                cause == RiscvISA::ExceptionCode::ECALL_SUPER ||
                cause == RiscvISA::ExceptionCode::ECALL_MACHINE) {
                diffInst(tid, head_inst);
            }

            // Maybe set interrupt here?

        }

        // Generate trap squash event.
        if (auto *tea = cpu->getTea()) {
            if (dynamic_cast<ReExec *>(inst_fault.get()) == nullptr) {
                head_inst->teaSetEvent(TeaEvent::FL_EX);
            }
            tea->setFlush(tid, head_inst->getPC(), head_inst->teaPSV());
        }
        if (auto *dip = cpu->getDip()) {
            dip->setFlushCause(head_inst,
                dynamic_cast<ReExec *>(inst_fault.get()) == nullptr ?
                    Dip::SoftwareException : Dip::Flush, SquashCause::Trap);
        }
        generateTrapEvent(tid, inst_fault);
        return false;
    }

    panic_if(head_inst->badAddressPaddr.has_value(),
             "[tid:%i] [sn:%llu] Load with BadAddressError reached commit: "
             "PC %s, bad paddr=%#lx\n",
             tid, head_inst->seqNum, head_inst->pcState(),
             *head_inst->badAddressPaddr);

    // if (IsSerializeAfter, IsNonSpeculative, IsReturn)
    if (head_inst->isSerializeAfter() && head_inst->isNonSpeculative() &&
        head_inst->isReturn()) {
        traceLogPrivReturn(head_inst, tid);
    }

    committedPC[tid] = head_inst->pcState().instAddr();

    updateComInstStats(head_inst);

    // head_inst->printDisassembly();
    uint64_t delta = (curTick() - lastCommitTick) / 500;
    if (head_inst->isLoad() && (delta > 250)) {
        traceLogCommitBlockedCycles(head_inst, delta);
    }

    if (archDBer && head_inst->isMemRef())
        dumpTicks(head_inst);
    lastCommitTick = curTick();

    DPRINTF(Commit,
            "[tid:%i] [sn:%llu] Committing instruction with PC %s\n",
            tid, head_inst->seqNum, head_inst->pcState());

    DPRINTF(
        InstCommited, "[instCommited: %d, %s]\n", head_inst->opClass(),
        head_inst->staticInst->disassemble(head_inst->pcState().instAddr()));

    if (head_inst->traceData) {
        head_inst->traceData->setFetchSeq(head_inst->seqNum);
        head_inst->traceData->setCPSeq(thread[tid]->numOp);
        head_inst->traceData->dump();
        delete head_inst->traceData;
        head_inst->traceData = NULL;
    }
    if (head_inst->isReturn()) {
        DPRINTF(Commit,
                "[tid:%i] [sn:%llu] Return Instruction Committed PC %s \n",
                tid, head_inst->seqNum, head_inst->pcState());
    }

    if (head_inst->isStoreConditional()) {
        DPRINTF(Commit, "[tid:%i] [sn:%llu] Store Conditional success: %i\n", tid, head_inst->seqNum,
                head_inst->lockedWriteSuccess());
        cpu->setSCSuccess(head_inst->lockedWriteSuccess(),
                          head_inst->physEffAddr, tid);
    }

    // Update the commit rename map
    for (int i = 0; i < head_inst->numDestRegs(); i++) {
        renameMap[tid]->setEntry(head_inst->flattenedDestIdx(i),
                                 head_inst->extRenamedDestIdx(i));
        DPRINTF(Commit, "Committing rename map entry %s -> %s\n",
                head_inst->destRegIdx(i),
                head_inst->extRenamedDestIdx(i).toString());
    }

    // hardware transactional memory
    // the HTM UID is purely for correctness and debugging purposes
    if (head_inst->isHtmStart())
        iewStage->setLastRetiredHtmUid(tid, head_inst->getHtmTransactionUid());

#if GEM5_ENABLE_MATRIX
    cpu->commitMatrixResetToken(head_inst);
#endif
    if (valuePred && head_inst->canLVP() && (inst_fault == NoFault)) {
        // essential trainning info for all value predictors
        valuepred::VPUpdateInfo updateInfo;
        updateInfo.pc = head_inst->getPC();
        updateInfo.seqNo = head_inst->seqNum;
        updateInfo.tid = tid;
        updateInfo.actualValue = head_inst->actualValue;
        updateInfo.isMisprediction = head_inst->vpMisprediction;
        // extra trainning info for specific value predictors
        updateInfo.emplaceExt<valuepred::ESUpdateInfoExt>(
                head_inst->isLoad(),
                curTick() - head_inst->fetchTick,
                head_inst->staticInst->disassemble(head_inst->pcState().instAddr()));
        if (head_inst->hasProducerStorePC()) {
            updateInfo.emplaceExt<valuepred::ProducerInfoExt>(
                    head_inst->producerStorePC());
        }
        // ExampleValuePredictor shows how a predictor can request extra
        // commit-time inputs through VPUpdateInfo extensions.
        updateInfo.emplaceExt<valuepred::ExampleUpdateInfoExt>(
                head_inst->effAddrValid(),
                head_inst->effAddr,
                head_inst->physEffAddr);

        // additional auxiliary info for the value predictor
        valuepred::VPFeedback feedback;
        feedback.selected = head_inst->vpApplied;
        feedback.applied = head_inst->vpApplied;
        feedback.offeredPrediction = head_inst->vpRecord &&
            head_inst->vpRecord->offeredPrediction;
        feedback.predictedValue = head_inst->vpRecord ?
            head_inst->vpRecord->predictedValue : 0;
        feedback.wouldHaveBeenCorrect = feedback.applied &&
            !head_inst->vpMisprediction;

        valuePred->update(updateInfo, head_inst->vpRecord.get(), feedback);
        valuePred->stats.VPsupported++;
        if (head_inst->vpApplied) {
            valuePred->stats.VPpredicted++;
            if (!head_inst->vpMisprediction) {
                valuePred->stats.VPcorrected++;
            }
        }
    }

    if (valuePred) {
        valuepred::VPCommitInfo commit_info;
        commit_info.seqNo = head_inst->seqNum;
        commit_info.tid = tid;
        valuePred->commitInstruction(commit_info);
    }

    if (head_inst->isLoad()) {
        head_inst->clearProducerStorePC();
    }

    // A fused load trains the original representative load PC, not the
    // architectural PC of the first instruction in the fusion pair.
    const Addr mlpLoadPC = head_inst->isLoad()
        ? (head_inst->mlpLoadPCValid ? head_inst->mlpLoadPC
                                    : head_inst->pcState().instAddr())
        : 0;

    // MLP predictor: set longLatencyLoad and generate load feedback
    if (head_inst->isLoad() && !head_inst->isSquashed()) {
        int depth = head_inst->cacheAccessDepth;
        // VP hit (correct prediction) eliminates dependency chain
        if (head_inst->vpResult.speculative && !head_inst->vpMisprediction) {
            depth = 0;
        }
        int depthForStats = (depth < 0) ? 0 : depth;
        stats.commitCacheAccessDepthDist.sample(depthForStats);
        bool actualLongLatency = (depth >= (int)mlpLongLatencyCacheDepth);
        head_inst->longLatencyLoad = actualLongLatency;

        if (mlpPredictor) {
            // loadFeedback rides the commit wire (commitToFetchDelay),
            // consistent with llsrPush below, instead of the IEW wire.
            auto &fb = toIEW->commitInfo[tid];
            fb.loadFeedback.push_back({
                mlpLoadPC,
                actualLongLatency,
                head_inst->mlpPredictedLongLatency,
                head_inst->mlpPredictedDistance});
        }
    }

    // MLP predictor: record LLSR push for fetch to consume
    if (mlpPredictor) {
        bool isLL = head_inst->isLoad() && head_inst->longLatencyLoad;
        auto &commitInfo = toIEW->commitInfo[tid];
        const unsigned numSlots = head_inst->isFusion() ? 2 : 1;
        assert(commitInfo.llsrPush.size() + numSlots <=
               2 * commitWidth * rob->getInstsPerGroup());
        const auto entry = TimeStruct::CommitComm::LLSRPushEntry{
            isLL, mlpLoadPC,
            head_inst->isLoad() ? head_inst->mlpPredictedDistance : 0,
            head_inst->isLoad() && head_inst->mlpPredictionMade &&
                head_inst->mlpDistanceValid, false};
        commitInfo.llsrPush.push_back(entry);
        if (head_inst->isFusion()) {
            // Approximation: represent a fusion with two pre-fusion instruction
            // slots, rather than reconstructing each component's load feedback.
            // Both slots copy the fused LL state, representative load PC and
            // prediction snapshot; only the first trains on eviction. The second
            // is a non-training placeholder that still contributes to distance.
            // This avoids fusion-compression underestimation within the observed
            // window, conservatively counting a later LL fusion through its end.
            // The copied LL state may belong to a different component than the
            // representative PC, so training can be attributed to the wrong PC.
            // The window intentionally starts at the first slot, even if the
            // actual LL load is second; do not extend it to recover that load's
            // final lookahead slot. This boundary limitation is part of the
            // compromise, not a guarantee against all distance underprediction.
            auto placeholder = entry;
            placeholder.isFusionPlaceholder = true;
            commitInfo.llsrPush.push_back(placeholder);
        }
    }

#if GEM5_ENABLE_MATRIX
    rob->noteMatrixAmuCommit(head_inst);
#endif
    // Finally clear the head ROB entry.
    if (auto *tea = cpu->getTea()) {
        tea->commit(head_inst);
    }
    if (auto *dip = cpu->getDip()) {
        dip->commit(head_inst);
    }
    rob->retireHead(tid);

#if TRACING_ON
    if (debug::O3PipeView) {
        head_inst->commitTick = curTick() - head_inst->fetchTick;
        // DPRINTF(O3PipeView, "Record commit for inst sn:%lu, commitTick=%lu\n",
        //         head_inst->seqNum, head_inst->commitTick);
    }
#endif

    // If this was a store, record it for this cycle.
    if (head_inst->isStore() || head_inst->isAtomic())
        committedStores[tid] = true;

    // Return true to indicate that we have committed an instruction.
    return true;
}

void
Commit::moveInstsToBuffer()
{
    DPRINTF(Commit, "Getting instructions from Rename stage.\n");
    int insts_from_rename = fromRename->size;
    if (insts_from_rename != 0) {
        for (int i = 0; i < insts_from_rename; ++i) {
            const DynInstPtr &inst = fromRename->insts[i];
            const ThreadID tid = inst->threadNumber;
            // A Commit-time squash can be generated after this bundle has
            // already left Rename.  Apply the same squash-version check used
            // by Rename so that stale in-flight instructions cannot be
            // inserted into the ROB after recovery completes.
            if (localSquashVer[tid].largerThan(inst->getVersion())) {
                inst->setSquashed();
            }
            if (!inst->isSquashed()) {
                panic_if(fixedbuffer[tid].full(),
                         "Commit rename-input buffer overflow for SMT "
                         "thread %u", tid);
                fixedbuffer[tid].push_back({inst, fromRename->insts[0]->seqNum});
            }
        }
    }

    for (int i = 0; i < numThreads; ++i) {
        bool has_buffered_rename = !fixedbuffer[i].empty();
        bool donor = false;

        if (has_buffered_rename) {
            borrowingDonorCycles[i] = 0;
        } else {
            donor = smtHasBorrowThrottleStall(robInfoFromIEW->iewInfo[i]);
            if (donor) {
                borrowingDonorCycles[i] = smtBorrowDonorHoldCycles;
            } else if (borrowingDonorCycles[i] > 0) {
                --borrowingDonorCycles[i];
            }
            donor = borrowingDonorCycles[i] > 0;
        }

        rob->setBorrowingDonor(i, donor, this);
    }

    const auto &rab = cpu->getRename()->getRAB();
    const auto &input = fixedbuffer[0];
    unsigned window = std::min<unsigned>(renameWidth, input.size());
    if (rab.capacity() && !input.empty()) {
        window = 0;
        unsigned writes = 0;
        const auto group = input.front().group;
        for (const auto &lane : input) {
            if (lane.group != group)
                break;
            ++window;
            if (!lane.inst->isSquashed())
                writes += lane.inst->rabMappings;
        }
        assert(window <= renameWidth);
        assert(rab.fitsWritePorts(writes) && writes <= rab.reserved());
    }

    // Hybrid is single-threaded. The plan lives only for this invocation:
    // failed admission leaves the window intact and retries reclassify it.
    // Count positions before filtering squash marks; never refill the window.
    const unsigned hybrid_window = rob->isHybrid() ? window : 0;
    std::vector<DynInstPtr> hybrid_insts;
    ROB::HybridPlan hybrid_plan;
    if (rob->isHybrid()) {
        hybrid_insts.reserve(hybrid_window);
        for (unsigned pos = 0; pos < hybrid_window; ++pos) {
            const auto &inst = fixedbuffer[0][pos].inst;
            if (!inst->isSquashed()) {
                hybrid_insts.push_back(inst);
            }
        }
        hybrid_plan = rob->planHybridBatch(hybrid_insts);
        DPRINTF(Commit, "Hybrid window=%u valid=%u requiredGroups=%u\n",
                hybrid_window, hybrid_insts.size(), hybrid_plan.size());
    }

    // check threads stall & status
    SmtActiveThreadArbiter active_arbiter;
    std::vector<ThreadID> active_tids;
    auto freezeActiveThread = [this](ThreadID tid) {
        stallSig->blockIEW[tid] = true;
        stallSig->iewBlockReason[tid] = StallReason::OtherFragStall;
    };
    for (int i = 0; i < numThreads; i++) {
        bool robblock = commitStatus[i] == ROBSquashing ||
                        commitStatus[i] == TrapPending;
        const unsigned lanes = i == 0 ? window :
            std::min<unsigned>(fixedbuffer[i].size(), renameWidth);
        const unsigned allocation = rob->isHybrid() ? hybrid_plan.size() : lanes;
        bool block = !rob->canAllocate(i, allocation) || robblock;
#if GEM5_ENABLE_MATRIX
        if (!block && cpu->isMatrixBackendEnabled()) {
            const auto first = fixedbuffer[i].cbegin();
            const unsigned demand = std::count_if(
                first, first + lanes, [this](const RenameInput &lane) {
                    return rob->shouldTrackMatrixAmu(lane.inst) &&
                           !lane.inst->isSquashed();
                });
            block = !rob->canAllocateMatrixAmu(i, demand);
        }
#endif
        bool active = !block && !fixedbuffer[i].empty();
        StallReason block_reason = StallReason::NoStall;
        if (robblock) {
            block_reason = squashCauseToStallReason(curSquashCause[i]);
        } else if (block) {
            if (auto *dip = cpu->getDip()) {
                dip->upstreamStall(Dip::ROB);
                if (!fixedbuffer[i].empty()) {
                    dip->block(fixedbuffer[i].front().inst, Dip::ROB);
                }
            }
            block_reason = robInfoFromIEW->iewInfo[i].robHeadStallReason;
            stats.ROBFull[i]++;
            unsigned restEntry = rob->getTotalEntries();
            for (int j = 0; j < numThreads; j++) {
                restEntry -= rob->getThreadEntries(j);
            }
            stats.smtRestEntryWhileROBFull.sample(restEntry);
            if (block_reason == StallReason::NoStall) {
                block_reason = StallReason::ROBFull;
            }
        }
        DPRINTF(Commit, "Thread %i: block %i robblock %i active %i\n", i, block, robblock, active);

        stallSig->blockIEW[i] = block;
        stallSig->iewBlockReason[i] = block ? block_reason : StallReason::NoStall;
        if (active) {
            active_tids.push_back(i);
            const auto freeze = active_arbiter.observe(
                i, smtBorrowPriority(robInfoFromIEW->iewInfo[i]));
            if (numPreDispatchThreads == 1) {
                if (freeze.previousActive != InvalidThreadID) {
                    freezeActiveThread(freeze.previousActive);
                }
                if (freeze.freezeCurrent) {
                    freezeActiveThread(i);
                }
            }
        }
    }
    const ThreadID primary_tid = active_arbiter.selected();
    if (primary_tid == InvalidThreadID) {
        DPRINTF(Commit, "No instructions from Rename stage.\n");
        return;
    }

    std::vector<ThreadID> selected_tids{primary_tid};
    for (const ThreadID tid : active_tids) {
        if (tid != primary_tid &&
            selected_tids.size() < numPreDispatchThreads) {
            selected_tids.push_back(tid);
        }
    }
    for (const ThreadID tid : active_tids) {
        if (std::find(selected_tids.begin(), selected_tids.end(), tid) ==
            selected_tids.end()) {
            freezeActiveThread(tid);
        }
    }

    for (const ThreadID tid : selected_tids) {
        const unsigned insts_to_process = tid == 0 ? window :
            std::min<unsigned>(fixedbuffer[tid].size(), renameWidth);
        const unsigned required_groups = rob->isHybrid() ?
            hybrid_plan.size() : insts_to_process;
        if (!rob->canAllocate(tid, required_groups)) {
            stallSig->blockIEW[tid] = true;
            stallSig->iewBlockReason[tid] = StallReason::ROBFull;
            stats.ROBFull[tid]++;
            continue;
        }

        if (rob->isHybrid()) {
            assert(tid == 0 && insts_to_process == hybrid_window);
            assert(commitStatus[tid] != ROBSquashing &&
                   commitStatus[tid] != TrapPending);
            rob->insertHybridBatch(hybrid_insts, hybrid_plan);
            if (!hybrid_insts.empty()) {
                changedROBNumEntries[tid] = true;
                youngestSeqNum[tid] = hybrid_insts.back()->seqNum;
            }
            for (unsigned pos = 0; pos < hybrid_window; ++pos) {
                fixedbuffer[tid].pop_front();
            }
        } else {
            for (unsigned inst_num = 0; inst_num < insts_to_process; ++inst_num) {
                const DynInstPtr &inst = fixedbuffer[tid].front().inst;
                if (!inst->isSquashed() &&
                    commitStatus[tid] != ROBSquashing &&
                    commitStatus[tid] != TrapPending) {
                    changedROBNumEntries[tid] = true;

                    DPRINTF(Commit,
                            "[tid:%i] [sn:%llu] Inserting PC %s into ROB.\n",
                            tid, inst->seqNum, inst->pcState());

                    rob->insertInst(inst);
                    assert(rob->canAllocate(tid, 0));
                    youngestSeqNum[tid] = inst->seqNum;
                } else {
                    DPRINTF(Commit, "[tid:%i] [sn:%llu] "
                            "Instruction PC %s was squashed, skipping.\n",
                            tid, inst->seqNum, inst->pcState());
                }

                fixedbuffer[tid].pop_front();
            }
        }

        if (!fixedbuffer[tid].empty()) {
            stallSig->blockIEW[tid] = true;
            stallSig->iewBlockReason[tid] = StallReason::OtherFragStall;
            DPRINTF(Commit,
                    "Not all instructions from Rename stage could be "
                    "processed, blocking thread %i\n", tid);
        }
    }
}


void
Commit::squashInflightAndUpdateVersion(ThreadID tid)
{
    DPRINTF(Commit, "Squashing in-flight renamed instructions\n");
    for (unsigned i_idx = 0; i_idx < fromRename->size; i_idx++) {
        const DynInstPtr &inst = fromRename->insts[i_idx];
        if (inst->threadNumber != tid) {
            DPRINTF(Commit,
                    "[tid:%i] [sn:%llu] Preserving other-thread in-flight "
                    "instruction during squash for tid %i\n",
                    inst->threadNumber, inst->seqNum, tid);
            continue;
        }
        DPRINTF(Commit, "[tid:%i] [sn:%llu] Squashing in-flight "
                "instruction PC %s\n",
                inst->threadNumber, inst->seqNum, inst->pcState());
        inst->setSquashed();
    }

    // Selectively remove only instructions younger than squash boundary
    {
        InstSeqNum squash_seq = toIEW->commitInfo[tid].doneSeqNum;
        for (auto it = fixedbuffer[tid].begin(); it != fixedbuffer[tid].end(); ) {
            if (it->inst->seqNum > squash_seq) {
                it = fixedbuffer[tid].erase(it);
            } else {
                ++it;
            }
        }
    }

    localSquashVer[tid].update(localSquashVer[tid].nextVersion());
    toIEW->commitInfo[tid].squashVersion = localSquashVer[tid];
    if (auto *dip = cpu->getDip()) {
        dip->squash(toIEW->commitInfo[tid].doneSeqNum, localSquashVer[tid]);
    }
    DPRINTF(Commit, "Updating squash version to %u\n",
            localSquashVer[tid].getVersion());
}

void
Commit::markCompletedInsts()
{
    // Grab completed insts out of the IEW instruction queue, and mark
    // instructions completed within the ROB.
    for (int inst_num = 0; inst_num < fromIEW->size; ++inst_num) {
        assert(fromIEW->insts[inst_num]);
        if (!fromIEW->insts[inst_num]->isSquashed()) {
            DPRINTF(Commit,
                    "[tid:%i] Marking PC %s, [sn:%llu] ready "
                    "within ROB.\n",
                    fromIEW->insts[inst_num]->threadNumber, fromIEW->insts[inst_num]->pcState(),
                    fromIEW->insts[inst_num]->seqNum);

            // Mark the instruction as ready to commit.
            fromIEW->insts[inst_num]->setCanCommit();
            auto &inst = fromIEW->insts[inst_num];
#if GEM5_ENABLE_MATRIX
            rob->noteMatrixAmuWriteback(inst);
#endif

            panic_if(!inst->isInROB(),
                     "[tid:%i] [sn:%llu] Committed instruction not found in ROB",
                     inst->threadNumber,
                     inst->seqNum);
        }
    }
}

void
Commit::recordRetirementCycle(ThreadID tid, bool mispredicted)
{
    const auto cycle = cpu->curCycle();
    if (ismispred[tid]) {
        stats.recovery_bubble[tid] +=
            (cycle - lastCommitCycle[tid]) * renameWidth;
    }
    ismispred[tid] = mispredicted;
    lastCommitCycle[tid] = cycle;
}

void
Commit::updateComInstStats(const DynInstPtr &inst)
{
    ThreadID tid = inst->threadNumber;

    if (!inst->isMicroop() || inst->isLastMicroop())
        stats.instsCommitted[tid]++;
    stats.opsCommitted[tid]++;

    // To match the old model, don't count nops and instruction
    // prefetches towards the total commit count.
    if (!inst->isNop() &&
        !inst->isInstPrefetch()) {
        cpu->instDone(tid, inst);
    }

    //  Control Instructions
    if (inst->isControl()) {
        bool mispred = inst->mispredicted();
        std::unique_ptr<PCStateBase> tmp_next_pc(inst->pcState().clone());
        inst->staticInst->advancePC(*tmp_next_pc);
        // add if taken
        if (tmp_next_pc->instAddr() != inst->fallThruPC) {
            BranchInfo temp = {inst->pcState().instAddr(),
                               tmp_next_pc->instAddr()};
            if (branchLog.size() >= 20) {
                branchLog.pop_front();
            }
            branchLog.push_back(temp);
        }
        updateCommittedBranchHistory(tid, inst);
        // tracing recent taken branches
        DPRINTF(DecoupleBP, "Control inst %lu, PC: %#lx -> target: %#lx\n",
                inst->seqNum, inst->pcState().instAddr(),
                tmp_next_pc->instAddr());
        DPRINTF(DecoupleBP, "mispredicted: %i, pred taken: %i\n", mispred,
                inst->readPredTaken());
        DPRINTF(DecoupleBP, "Start print branch logs\n");
        for (auto it : branchLog) {
            DPRINTF(DecoupleBP, "control pc: %#lx -> target pc: %#lx\n,",
                    it.pc, it.target);
        }
        DPRINTF(DecoupleBP, "End\n");


        stats.branches[tid]++;
    }

    //
    //  Memory references
    //
    if (inst->isMemRef()) {
        stats.memRefs[tid]++;

        if (inst->isLoad()) {
            stats.loads[tid]++;
        }

        if (inst->isStore()) {
            stats.stores[tid]++;
        }

        if (inst->isAtomic()) {
            stats.amos[tid]++;
        }
    }

    if (inst->isFullMemBarrier()) {
        stats.membars[tid]++;
    }

    // Integer Instruction
    if (inst->isInteger())
        stats.integer[tid]++;

    // Floating Point Instruction
    if (inst->isFloating())
        stats.floating[tid]++;
    // Vector Instruction
    if (inst->isVector()) {
        stats.vectorInstructions[tid]++;
        if (!inst->isMicroop() || inst->isLastMicroop()) {
            if (inst->opClass() == enums::VectorSegUnitStrideLoad) {
                stats.segUnitStrideNF.sample(inst->staticInst->getNF());
            } else if (inst->opClass() == enums::VectorSegStridedLoad) {
                stats.segStrideNF.sample(inst->staticInst->getNF());
            } else if (inst->opClass() == enums::VectorSegIndexedLoad) {
                stats.segIndexedNF.sample(inst->staticInst->getNF());
            }
        }
    }

    // Function Calls
    if (inst->isCall())
        stats.functionCalls[tid]++;

}

////////////////////////////////////////
//                                    //
//  SMT COMMIT POLICY MAINTAINED HERE //
//                                    //
////////////////////////////////////////
ThreadID
Commit::getCommittingThread()
{
    if (numThreads > 1) {
        switch (commitPolicy) {
          case CommitPolicy::RoundRobin:
            return roundRobin();

          case CommitPolicy::OldestReady:
            return oldestReady();

          default:
            return InvalidThreadID;
        }
    } else {
        assert(!activeThreads->empty());
        ThreadID tid = activeThreads->front();

        if (commitStatus[tid] == Running ||
            commitStatus[tid] == Idle ||
            commitStatus[tid] == FetchTrapPending) {
            return tid;
        } else {
            return InvalidThreadID;
        }
    }
}

ThreadID
Commit::roundRobin()
{
    std::list<ThreadID>::iterator pri_iter = priority_list.begin();
    std::list<ThreadID>::iterator end      = priority_list.end();

    while (pri_iter != end) {
        ThreadID tid = *pri_iter;

        if (commitStatus[tid] == Running ||
            commitStatus[tid] == Idle ||
            commitStatus[tid] == FetchTrapPending) {

            if (rob->isHeadGroupReady(tid)) {
                priority_list.erase(pri_iter);
                priority_list.push_back(tid);

                return tid;
            }
        }

        pri_iter++;
    }

    return InvalidThreadID;
}

ThreadID
Commit::oldestReady()
{
    unsigned oldest = 0;
    unsigned oldest_seq_num = 0;
    bool first = true;

    std::list<ThreadID>::iterator threads = activeThreads->begin();
    std::list<ThreadID>::iterator end = activeThreads->end();

    while (threads != end) {
        ThreadID tid = *threads++;

        if (!rob->isEmpty(tid) &&
            (commitStatus[tid] == Running ||
             commitStatus[tid] == Idle ||
             commitStatus[tid] == FetchTrapPending)) {

            if (rob->isHeadGroupReady(tid)) {

                const DynInstPtr &head_inst = rob->readHeadInst(tid);

                if (first) {
                    oldest = tid;
                    oldest_seq_num = head_inst->seqNum;
                    first = false;
                } else if (head_inst->seqNum < oldest_seq_num) {
                    oldest = tid;
                    oldest_seq_num = head_inst->seqNum;
                }
            }
        }
    }

    if (!first) {
        return oldest;
    } else {
        return InvalidThreadID;
    }
}

void
Commit::dumpTicks(const DynInstPtr &inst)
{
    assert(archDBer);
    archDBer->memTraceWrite(curTick(), inst->isLoad(), inst->pcState().instAddr(), inst->effAddr, inst->physEffAddr,
                            inst->firstIssue, inst->translatedTick, inst->completionTick, curTick(), 0, inst->pf_source);
}


void
Commit::recordROBBorrowingStateChangeStats(
    ThreadID tid, bool old_donor,
    unsigned state_hold_cycle,
    unsigned rob_entries_used,
    unsigned rob_entries_free)
{
    stats.smtStateHoldCycle[old_donor].sample(state_hold_cycle);
    stats.smtROBEntriesWhileStateChange[(int)(old_donor) * 2]
        .sample(rob_entries_used);
    stats.smtROBEntriesWhileStateChange[(int)(old_donor) * 2 + 1]
        .sample(rob_entries_free);
    stats.ROBBorrowingStateChange[tid]++;
}

} // namespace o3
} // namespace gem5
