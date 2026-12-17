/*
 * Copyright (c) 2010-2014 ARM Limited
 * Copyright (c) 2012-2013 AMD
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

#include "cpu/o3/fetch.hh"

#include <algorithm>
#include <cstring>
#include <list>
#include <map>
#include <queue>

#include "arch/generic/tlb.hh"
#include "arch/riscv/decoder.hh"
#include "arch/riscv/faults.hh"
#include "arch/riscv/pcstate.hh"
#include "base/debug_helper.hh"
#include "base/random.hh"
#include "base/types.hh"
#include "config/the_isa.hh"
#include "cpu/base.hh"
#include "cpu/exetrace.hh"
#include "cpu/nop_static_inst.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/fdip_two_prefetch.hh"
#include "cpu/o3/limits.hh"
#include "cpu/o3/trace/TraceFetch.hh"
#include "cpu/pred/btb/decoupled_bpred.hh"
#include "cpu/valuepred/example_value_predictor_metadata.hh"
#include "debug/Activity.hh"
#include "debug/Drain.hh"
#include "debug/FDIP.hh"
#include "debug/FastFetch.hh"
#include "debug/Fetch.hh"
#include "debug/FetchFault.hh"
#include "debug/FetchVerbose.hh"
#include "debug/O3CPU.hh"
#include "debug/O3PipeView.hh"
#include "debug/TraceReader.hh"
#include "mem/cache/prefetch/fdip.hh"
#include "mem/packet.hh"
#include "params/BaseO3CPU.hh"
#include "sim/full_system.hh"
#include "sim/system.hh"

namespace gem5
{

namespace o3
{

Fetch::IcachePort::IcachePort(Fetch *_fetch, CPU *_cpu) :
        RequestPort(_cpu->name() + ".icache_port"), fetch(_fetch)
{}


Fetch::Fetch(CPU *_cpu, const BaseO3CPUParams &params)
    : fetchPolicy(params.smtFetchPolicy),
      numPreDispatchThreads(params.smtNumPreDispatchThreads),
      smtDecodePolicy(params.smtDecodePolicy),
      smtBorrowThrottleHoldCycles(params.smtBorrowThrottleCycles),
      delayedSchedulerDelay(params.smtFetchDelayedSchedulerDelay),
      smtFetchBlockPolicy(params.smtFetchBlockPolicy),
      longLatencyThreshold(params.smtFetchBlockThreshold),
      mlpPredictor(nullptr),
      smtMlpFetchBlockPolicy(params.smtMlpFetchBlockPolicy),
      mlpLongLatencyCacheDepth(params.mlpLongLatencyCacheDepth),
      cpu(_cpu),
      branchPred(nullptr),
      dbpbtb(nullptr),
      resolveQueueSize(params.resolveQueueSize),
      decodeToFetchDelay(params.decodeToFetchDelay),
      renameToFetchDelay(params.renameToFetchDelay),
      iewToFetchDelay(params.iewToFetchDelay),
      commitToFetchDelay(params.commitToFetchDelay),
      fetchWidth(params.fetchWidth),
      enableTwoFetch(params.enableTwoFetch),
      twoFetchMaxBytes(params.twoFetchMaxBytes),
      decodeWidth(params.decodeWidth),
      enableFastFetch(params.enableFastFetch),
      packetRoutingEnabled(params.enablePredecode && params.numThreads == 1 &&
                           !params.enableTraceMode &&
                           !params.enableDecodeFusionCompaction &&
                           params.fetchToDecodeDelay >= Cycles(3)),
      enableFastFetchOnEmpty(params.enableFastFetchOnEmpty),
      normalDeliveryDelay(params.fetchToDecodeDelay),
      fastFetchBytes(params.fastFetchBytes),
      retryTagRead([this] { recvReqRetry(); }, _cpu->name() + ".fetchRetry"),
      retryPkt(),
      cacheBlkSize(cpu->cacheLineSize()),
      fetchBufferSize(params.fetchBufferSize),
      fetchQueueSize(params.fetchQueueSize),
      numThreads(params.numThreads),
      numFetchingThreads(params.smtNumFetchingThreads),
      numFetchTargetThreads(params.smtNumFetchTargetThreads),
      enablePredecode(params.enablePredecode),
      icachePort(this, _cpu),
      fetchStats(_cpu, this),
      valuePred(params.valuePred)
{
    // Validate public CPU parameters here as well as in the XiangShan CLI.
    // The predictor pointer is wired later by CPU, so check its enable parameter
    // rather than the still-null pointer. These checks must survive NDEBUG.
    if (smtMlpFetchBlockPolicy == SMTMLPFetchBlockPolicy::MlpAwarePolicy) {
        fatal_if(!params.mlpPredictorEnable,
                 "MlpAwarePolicy requires mlpPredictorEnable=true");
        fatal_if(!isBlockPolicy() && !isFlushPolicy(),
                 "MlpAwarePolicy requires a Block or Flush smtFetchBlockPolicy; "
                 "BaseLine is not supported");
    }

    if (numThreads > MaxThreads)
        fatal("numThreads (%d) is larger than compiled limit (%d),\n"
              "\tincrease MaxThreads in src/cpu/o3/limits.hh\n",
              numThreads, static_cast<int>(MaxThreads));
    if (fetchWidth > MaxWidth)
        fatal("fetchWidth (%d) is larger than compiled limit (%d),\n"
             "\tincrease MaxWidth in src/cpu/o3/limits.hh\n",
             fetchWidth, static_cast<int>(MaxWidth));
    panic_if(fetchBufferSize < 4 || fetchBufferSize % 2,
             "fetchBufferSize must be even and at least four bytes");
    panic_if(enableTwoFetch &&
             (twoFetchMaxBytes == 0 ||
              fetchBufferSize < 2 ||
              twoFetchMaxBytes > fetchBufferSize - 2),
             "twoFetchMaxBytes (%u) requires a fetch buffer of at least "
             "%u bytes, but fetchBufferSize is %u",
             twoFetchMaxBytes, twoFetchMaxBytes + 2, fetchBufferSize);
    if (enableFastFetch) {
        panic_if(fastFetchBytes == 0 || fastFetchBytes > fetchBufferSize,
                 "fastFetchBytes (%u) must be in [1, fetchBufferSize=%u]",
                 fastFetchBytes, fetchBufferSize);
        panic_if(!packetRoutingEnabled,
                 "fast fetch requires single-thread non-trace predecode "
                 "without compaction and fetchToDecodeDelay >= 3");
    }
    panic_if(numFetchTargetThreads == 0 ||
             numFetchTargetThreads > numThreads ||
             numFetchTargetThreads > 2,
             "smtNumFetchTargetThreads (%u) must be in [1, min(2, "
             "numThreads (%u))]",
             numFetchTargetThreads, numThreads);
    panic_if(numFetchTargetThreads > 1 && numFetchingThreads > 1,
             "smtNumFetchTargetThreads and smtNumFetchingThreads cannot both "
             "exceed one because fetch() would be invoked multiple times");
    panic_if(numPreDispatchThreads == 0 ||
             numPreDispatchThreads > numThreads ||
             numPreDispatchThreads > 2,
             "smtNumPreDispatchThreads (%u) must be in [1, min(2, "
             "numThreads (%u))]",
             numPreDispatchThreads, numThreads);
    panic_if(decodeWidth * numPreDispatchThreads > MaxWidth,
             "aggregate SMT decode width (%u * %u) exceeds MaxWidth (%u)",
             decodeWidth, numPreDispatchThreads, MaxWidth);

    // IEW reports an early redirect before the formal Commit squash reaches
    // Fetch:
    //   T0                 IEW detects a wrong-path condition
    //   T0 + iewToFetch    Fetch sees redirectPending
    //   T0 + commitToFetch Commit squash reaches Fetch
    // Hold the hint only across that gap so SMT arbitration can avoid the
    // doomed thread without turning the hint into a sticky recovery state.
    const auto redirect_pending_gap =
        commitToFetchDelay > iewToFetchDelay ?
        static_cast<unsigned>(commitToFetchDelay - iewToFetchDelay) : 0;
    redirectPendingHoldCycles = redirect_pending_gap + 1;
    for (int i = 0; i < MaxThreads; i++) {
        fetchStatus[i] = Idle;
        setThreadStatus(i, Idle);
        decoder[i] = nullptr;
        threads[i].fetchpc.reset(params.isa[0]->newPCState());
        macroop[i] = nullptr;
        delayedCommit[i] = false;
        redirectPending[i] = false;
        redirectPendingCycles[i] = 0;
        lastIcacheStall[i] = 0;
        smtBorrowThrottleCycles[i] = 0;
        threadFetchThrottled[i] = false;
        mlpThreadFetchThrottled[i] = false;
        lastLoadHeadSeqNumForStats[i] = 0;
        lqReasonForStats[i] = StallReason::NumStallReasons;
        longLatencyStallReasonCyclesForStats[i] = 0;
        longLatencyStallCyclesForStats[i] = 0;
        blockStateHoldCycles[i] = 0;
        mlpBlockStateHoldCycles[i] = 0;
        longLatencyStallCycles[i] = 0;
        lastLoadHeadSeqNum[i] = UINT64_MAX;
        mlpAwareMode[i] = false;
        mlpRemainingInsts[i] = 0;
        mlpLongLatencyLoadSeqNum[i] = 0;
        flushFromInitiated[i] = false;
        mlpFlushFromInitiated[i] = false;
        deferVsetvlDecode[i] = false;
        postSquashFetchBatchSize[i] = 0;
    }
    smtLdstqHighWater = params.smtBorrowLdstqHighWater;
    if (smtLdstqHighWater == 0) {
        const unsigned perThreadLQ =
            params.enableSpMT ? params.LQEntries / 2 : params.LQEntries;
        const unsigned perThreadSQ =
            params.enableSpMT ? params.SQEntries / 2 : params.SQEntries;
        smtLdstqHighWater =
            (perThreadLQ +
             perThreadSQ * params.StoreQueueMultiple) *
            params.smtBorrowLdstqHighWaterPercent / 100;
    }

    branchPred = params.branchPred;

    // This fetch implementation only supports the decoupled frontend with the
    // decoupled BTB predictor. Fail fast to avoid silently using legacy paths.
    assert(branchPred);
    assert(branchPred->isDecoupled());
    assert(branchPred->isBTB());

    dbpbtb =
        dynamic_cast<branch_prediction::btb_pred::DecoupledBPUWithBTB*>(
            branchPred);
    assert(dbpbtb);
    dbpbtb->setCpu(_cpu);

    assert(params.decoder.size());
    for (ThreadID tid = 0; tid < numThreads; tid++) {
        decoder[tid] = params.decoder[tid];
        // Set the size and allocate data for each fetch buffer instance
        threads[tid].data = std::make_unique<uint8_t[]>(fetchBufferSize);
    }

    initDecodeScheduler();

    // Get the size of an instruction.
    // stallReason size should be the same as decodeWidth,renameWidth,dispWidth
    for (auto &v : stallReason)
        v.resize(decodeWidth, StallReason::NoStall);

    traceFetch = std::make_unique<TraceFetch>(*this, params);

    if (isTraceMode() && traceFetch && !traceFetch->allowDecoupledFrontend()) {
        fatal("Trace mode requires allowDecoupledFrontend=true for decoupled+BTB-only fetch\n");
    }
}

Fetch::~Fetch() = default;

Fetch::PredecodeEntry::PredecodeEntry() = default;
Fetch::PredecodeEntry::~PredecodeEntry() = default;
Fetch::PredecodeStage::~PredecodeStage() = default;

void
Fetch::PredecodeStage::clear()
{
    for (unsigned i = 0; i < size; ++i)
        entries[i].instruction = nullptr;
    size = 0;
}

void
Fetch::clearRedirectPending(ThreadID tid)
{
    redirectPending[tid] = false;
    redirectPendingCycles[tid] = 0;
    if (dbpbtb) {
        dbpbtb->setRedirectPending(tid, false);
    }
}

bool
Fetch::isTraceMode() const
{
    return traceFetch && traceFetch->enabled();
}

bool
Fetch::isTraceEOF() const
{
    return traceFetch && traceFetch->isEOF();
}

uint64_t
Fetch::getTraceReaderIndex() const
{
    return traceFetch ? traceFetch->getTraceReaderIndex() : 0;
}

std::string Fetch::name() const { return cpu->name() + ".fetch"; }

void
Fetch::recordFastFetchAccepted(const DynInstPtr &instruction)
{
    ++fetchStats.fastFetchAcceptedInsts;
    if (fastFetchEmptyEpoch[instruction->threadNumber]) {
        ++fetchStats.fastFetchEmptyAcceptedInsts;
    }
    // With a longer fetch link, predecode can finish before fast acceptance.
    // Count the instruction at whichever of these two events happens last.
    if (instruction->isPredecodeChecked()) {
        ++fetchStats.fastFetchPredecodeChecked;
    }
}

void
Fetch::stopFastFetchEpoch(ThreadID tid, uint64_t epoch)
{
    if (epoch == fastFetchEpoch[tid]) {
        fastFetchPending[tid] = false;
    }
}

void
Fetch::regProbePoints()
{
    ppFetch = new ProbePointArg<DynInstPtr>(cpu->getProbeManager(), "Fetch");
    ppFetchRequestSent = new ProbePointArg<RequestPtr>(cpu->getProbeManager(),
                                                       "FetchRequest");

}

Fetch::FetchStatGroup::FetchStatGroup(CPU *cpu, Fetch *fetch)
    : statistics::Group(cpu, "fetch"),
    ADD_STAT(icacheStallCycles, statistics::units::Cycle::get(),
             "Number of cycles fetch is stalled on an Icache miss"),
    ADD_STAT(insts, statistics::units::Count::get(),
             "Number of instructions fetch has processed"),
    ADD_STAT(branches, statistics::units::Count::get(),
             "Number of branches that fetch encountered"),
    ADD_STAT(predictedBranches, statistics::units::Count::get(),
             "Number of branches that fetch has predicted taken"),
    ADD_STAT(predecodeRedirects, statistics::units::Count::get(),
             "Redirects issued by predecode"),
    ADD_STAT(fastFetchAcceptedInsts, statistics::units::Count::get(),
             "Instructions accepted from the fast fetch channel"),
    ADD_STAT(fastFetchEmptyAcceptedInsts, statistics::units::Count::get(),
             "Instructions accepted in IBuffer-empty fast opportunities"),
    ADD_STAT(fastFetchPredecodeChecked, statistics::units::Count::get(),
             "Fast instructions checked by the normal predecode path"),
    ADD_STAT(fastFetchPredecodeRedirects, statistics::units::Count::get(),
             "Fast instructions covered by a predecode redirect"),
    ADD_STAT(cycles, statistics::units::Cycle::get(),
             "Number of cycles fetch has run and was not squashing or "
             "blocked"),
    ADD_STAT(squashCycles, statistics::units::Cycle::get(),
             "Number of cycles fetch has spent squashing"),
    ADD_STAT(tlbCycles, statistics::units::Cycle::get(),
             "Number of cycles fetch has spent waiting for tlb"),
    ADD_STAT(idleCycles, statistics::units::Cycle::get(),
             "Number of cycles fetch was idle"),
    ADD_STAT(smtidleCycles, statistics::units::Cycle::get(),
             "Number of cycles fetch was idle per tid"),
    ADD_STAT(blockedCycles, statistics::units::Cycle::get(),
             "Number of cycles fetch has spent blocked"),
    ADD_STAT(smtblockedCycles, statistics::units::Cycle::get(),
             "Number of cycles fetch has spent blocked per tid"),
    ADD_STAT(miscStallCycles, statistics::units::Cycle::get(),
             "Number of cycles fetch has spent waiting on interrupts, or bad "
             "addresses, or out of MSHRs"),
    ADD_STAT(pendingDrainCycles, statistics::units::Cycle::get(),
             "Number of cycles fetch has spent waiting on pipes to drain"),
    ADD_STAT(noActiveThreadStallCycles, statistics::units::Cycle::get(),
             "Number of stall cycles due to no active thread to fetch from"),
    ADD_STAT(pendingTrapStallCycles, statistics::units::Cycle::get(),
             "Number of stall cycles due to pending traps"),
    ADD_STAT(pendingQuiesceStallCycles, statistics::units::Cycle::get(),
             "Number of stall cycles due to pending quiesce instructions"),
    ADD_STAT(icacheWaitRetryStallCycles, statistics::units::Cycle::get(),
             "Number of stall cycles due to full MSHR"),
    ADD_STAT(cacheLines, statistics::units::Count::get(),
             "Number of cache lines fetched"),
    ADD_STAT(secondDemandLineRequests, statistics::units::Count::get(),
             "Second demand lines registered for FTQ blocks"),
    ADD_STAT(instructionRefetchSameLine, statistics::units::Count::get(),
             "Split instructions supplemented from the same cache line"),
    ADD_STAT(instructionRefetchNextLine, statistics::units::Count::get(),
             "Split instructions supplemented from the next cache line"),
    ADD_STAT(instructionRefetchNextPage, statistics::units::Count::get(),
             "Split instructions supplemented from the next virtual page"),
    ADD_STAT(splitLineJoins, statistics::units::Count::get(),
             "Instructions joined across FTQ blocks in the same page"),
    ADD_STAT(splitPageJoins, statistics::units::Count::get(),
             "Instructions joined across FTQ blocks on different pages"),
    ADD_STAT(fetchBufferRefills, statistics::units::Count::get(),
             "Refills caused by the PC leaving valid fetch-buffer bytes"),
    ADD_STAT(splitLineWaitCycles, statistics::units::Cycle::get(),
             "Fetch cycles waiting for fallback split-instruction refetches "
             "within the same page"),
    ADD_STAT(splitPageWaitCycles, statistics::units::Cycle::get(),
             "Fetch cycles waiting for fallback split-instruction refetches "
             "across pages"),
    ADD_STAT(icacheSquashes, statistics::units::Count::get(),
             "Number of outstanding Icache misses that were squashed"),
    ADD_STAT(tlbSquashes, statistics::units::Count::get(),
             "Number of outstanding ITLB misses that were squashed"),
    ADD_STAT(nisnDist, statistics::units::Count::get(),
             "Number of instructions fetched each cycle (Total)"),
    ADD_STAT(loadFeedbackDist, statistics::units::Count::get(),
             "Distribution of load feedback entries per cycle from IEW"),
    ADD_STAT(llsrPushDist, statistics::units::Count::get(),
             "Distribution of LLSR push entries per cycle from Commit"),
    ADD_STAT(mlpLongLatencyPred, statistics::units::Count::get(),
             "MLP predictor: long-latency prediction accuracy"),
    ADD_STAT(mlpDistancePred, statistics::units::Count::get(),
             "MLP predictor: MLP distance prediction accuracy"),
    ADD_STAT(mlpDistanceOverPredDist, statistics::units::Count::get(),
             "MLP predictor: distribution of over-prediction distance"),
    ADD_STAT(decodeThreadsPerCycle, statistics::units::Count::get(),
             "Distinct SMT threads sent to Decode in one cycle"),
    ADD_STAT(instsSentToDecodePerCycle, statistics::units::Count::get(),
             "Instructions sent from fetch queues to Decode in one cycle"),
    ADD_STAT(idleRate, statistics::units::Ratio::get(),
             "Ratio of cycles fetch was idle",
             idleCycles / cpu->baseStats.numCycles),
    ADD_STAT(branchRate, statistics::units::Ratio::get(),
             "Number of branch fetches per cycle",
             branches / cpu->baseStats.numCycles),
    ADD_STAT(rate, statistics::units::Rate<
                    statistics::units::Count, statistics::units::Cycle>::get(),
             "Number of inst fetches per cycle",
             insts / cpu->baseStats.numCycles),
    ADD_STAT(fetchStatusDist, statistics::units::Count::get(),
             "Distribution of fetch status"),
    ADD_STAT(decodeStalls, statistics::units::Count::get(),
             "Number of decode stalls"),
    ADD_STAT(smtdecodeStalls, statistics::units::Count::get(),
             "Number of decode stalls per tid"),
    ADD_STAT(smtftqempty, statistics::units::Count::get(),
             "Number of ftq empty per tid"),
    ADD_STAT(decodeStallRate, statistics::units::Rate<
                    statistics::units::Count, statistics::units::Cycle>::get(),
             "Number of decode stalls per cycle",
             decodeStalls / cpu->baseStats.numCycles),
    ADD_STAT(fetchBubbles, statistics::units::Count::get(),
             "Unutilized issue-pipeline slots while there is no backend-stall"),
    ADD_STAT(fetchBubbles_max, statistics::units::Count::get(),
             "Cycles that fetch 0 instruction while there is no backend-stall"),
    ADD_STAT(frontendBound, statistics::units::Rate<
                    statistics::units::Count, statistics::units::Cycle>::get(),
             "Frontend Bound",
             fetchBubbles / (cpu->baseStats.numCycles * fetch->decodeWidth)),
    ADD_STAT(frontendLatencyBound, statistics::units::Rate<
                    statistics::units::Count, statistics::units::Cycle>::get(),
             "Frontend Latency Bound",
             fetchBubbles_max / cpu->baseStats.numCycles),
    ADD_STAT(frontendBandwidthBound, statistics::units::Rate<
                    statistics::units::Count, statistics::units::Cycle>::get(),
             "Frontend Bandwidth Bound",
             frontendBound - frontendLatencyBound),
    ADD_STAT(resolveQueueFullEvents, statistics::units::Count::get(),
             "Number of events the resolve queue becomes full"),
    ADD_STAT(resolveEnqueueFailEvent, statistics::units::Count::get(),
             "Number of times an entry could not be enqueued to the resolve queue"),
    ADD_STAT(resolveSquashedEvents, statistics::units::Count::get(),
             "Number of resolved events discarded because of a squash"),
    ADD_STAT(resolveDequeueCount, statistics::units::Count::get(),
             "Number of times an entry is dequeued from the resolve queue"),
    ADD_STAT(resolveDequeueEventCount, statistics::units::Count::get(),
             "Number of individual resolved events consumed from the resolve queue"),
    ADD_STAT(resolveEnqueueCount, statistics::units::Count::get(),
             "Number of times an entry is enqueued to the resolve queue"),
    ADD_STAT(resolveQueueOccupancy, statistics::units::Count::get(),
             "Number of entries in the resolve queue"),
    ADD_STAT(redirectPendingFetchSkips, statistics::units::Count::get(),
             "Number of FTQ heads skipped because IEW reported a pending redirect"),
    ADD_STAT(redirectPendingOnlyFetchCycles, statistics::units::Count::get(),
             "Number of fetch attempts blocked because all FTQ heads were redirect-pending"),
    ADD_STAT(fetchTargetsStartedPerCycle, statistics::units::Count::get(),
             "Number of distinct SMT thread FTQ fetches started in one cycle"),
    ADD_STAT(fetchTargetsStartedByThread, statistics::units::Count::get(),
             "Number of FTQ fetches started for each SMT thread"),
    ADD_STAT(fetchLineRequestsCreatedPerCycle, statistics::units::Count::get(),
             "Number of demand I-cache request fragments created in one Fetch tick"),
    ADD_STAT(fetchTargetThreadNotReady, statistics::units::Count::get(),
             "Selected FTQ heads whose thread state could not start a fetch"),
    ADD_STAT(fetchTargetRequestBlocked, statistics::units::Count::get(),
             "Prepared FTQ heads whose cache request could not be started"),
    ADD_STAT(twoFetchAttempts, statistics::units::Count::get(),
             "Predicted-taken FTQ boundaries considered for limited two-fetch"),
    ADD_STAT(twoFetchSuccesses, statistics::units::Count::get(),
             "FTQ boundaries crossed using the current fetch buffer"),
    ADD_STAT(traceMetaStores, statistics::units::Count::get(),
             "Number of stored trace metadata records (seqNum -> traceInst)"),
    ADD_STAT(traceMetaCleanupSquashCalls, statistics::units::Count::get(),
             "Number of times cleanup was called due to squash/rollback"),
    ADD_STAT(traceMetaCleanupSquashEntries, statistics::units::Count::get(),
             "Total entries erased by squash/rollback cleanups"),
    ADD_STAT(traceMetaCleanupCommitCalls, statistics::units::Count::get(),
             "Number of times cleanup was called on successful commit"),
    ADD_STAT(fetchBlockState, statistics::units::Count::get(),
             "Block policy thread state combination per cycle "
             "(0=both unblocked, 1=tid0 blocked, 2=tid1 blocked, 3=both blocked)"),
    ADD_STAT(fetchThrottleState, statistics::units::Count::get(),
             "Decode policy thread state combination per cycle, Th means "
             "uncandidated or throttled. (0=both not Th, 1=tid0 Th, 2=tid1 Th, 3=both Th)"),
    ADD_STAT(fetchBlockHoldCycle, statistics::units::Count::get(),
             "Per-thread block/unblock state holding cycle distribution in base mode"),
    ADD_STAT(loadStallReasonHoldCycle, statistics::units::Count::get(),
             "LqHead StallReason Holding cycle distribution"),
    ADD_STAT(loadStallReasonRaiseCycle, statistics::units::Count::get(),
             "LqHead StallReason Raise cycle distribution"),
    ADD_STAT(flushForFlushPolicy, statistics::units::Count::get(),
             "Number of long-latency load flush events per thread"),
    ADD_STAT(flushFromFirstUseFound, statistics::units::Count::get(),
             "FlushFromUse: first-use consumer found, squash initiated"),
    ADD_STAT(flushFromFirstUseNoConsumer, statistics::units::Count::get(),
             "FlushFromUse: no consumer found, squash from ROB tail"),
    ADD_STAT(mlpAwarePolicyActive, statistics::units::Count::get(),
             "Per-thread MlpAwarePolicy active/inactive state combination per cycle. "
             "(0=both InActive, 1=tid0 Active, 2=tid1 Active, 3=both Active)"),
    ADD_STAT(mlpFetchBlockState, statistics::units::Count::get(),
             "Block policy thread state combination per cycle for mlp policy"
             "(0=both unblocked, 1=tid0 blocked, 2=tid1 blocked, 3=both blocked)"),
    ADD_STAT(mlpFetchBlockHoldCycle, statistics::units::Count::get(),
             "Per-thread block/unblock state holding cycle distribution in mlp mode"),
    ADD_STAT(mlpPolicyContribute, statistics::units::Count::get(),
             "whether MlpPolicy find MLP behavior in block/flush Policy")
{
        icacheStallCycles
            .prereq(icacheStallCycles);
        insts
            .prereq(insts);
        branches
            .prereq(branches);
        predictedBranches
            .prereq(predictedBranches);
        cycles
            .prereq(cycles);
        squashCycles
            .prereq(squashCycles);
        tlbCycles
            .prereq(tlbCycles);
        idleCycles
            .prereq(idleCycles);
        blockedCycles
            .prereq(blockedCycles);
        cacheLines
            .prereq(cacheLines);
        miscStallCycles
            .prereq(miscStallCycles);
        pendingDrainCycles
            .prereq(pendingDrainCycles);
        noActiveThreadStallCycles
            .prereq(noActiveThreadStallCycles);
        pendingTrapStallCycles
            .prereq(pendingTrapStallCycles);
        pendingQuiesceStallCycles
            .prereq(pendingQuiesceStallCycles);
        icacheWaitRetryStallCycles
            .prereq(icacheWaitRetryStallCycles);
        icacheSquashes
            .prereq(icacheSquashes);
        tlbSquashes
            .prereq(tlbSquashes);
        nisnDist
            .init(/* base value */ 0,
              /* last value */ fetch->fetchWidth,
              /* bucket size */ 1)
            .flags(statistics::pdf);
        loadFeedbackDist
            .init(0, 4, 1)
            .flags(statistics::pdf);
        llsrPushDist
            .init(0 ,159, 10)
            .flags(statistics::pdf);
        mlpLongLatencyPred
            .init(4)
            .subname(0, "TruePositive")
            .subname(1, "TrueNegative")
            .subname(2, "FalsePositive")
            .subname(3, "FalseNegative");
        mlpDistancePred
            .init(3)
            .subname(0, "FinePredicted")
            .subname(1, "OverPredicted")
            .subname(2, "MisPredicted");
        mlpDistanceOverPredDist
            .init(0, 128, 16)
            .flags(statistics::pdf);
        decodeThreadsPerCycle
            .init(0, fetch->numPreDispatchThreads, 1)
            .flags(statistics::pdf);
        instsSentToDecodePerCycle
            .init(0, fetch->decodeWidth * fetch->numPreDispatchThreads, 1)
            .flags(statistics::pdf);
        idleRate
            .prereq(idleRate);
        branchRate
            .flags(statistics::total);
        rate
            .flags(statistics::total);
        fetchStatusDist
            .init(NumFetchStatus)
            .flags(statistics::pdf | statistics::total);

        for (int i = 0; i < NumFetchStatus; i++) {
            fetchStatusDist.subname(i, fetch->fetchStatusStr[static_cast<Fetch::ThreadStatus>(i)]);
        }
        decodeStalls
            .prereq(decodeStalls);
        smtdecodeStalls
            .init(fetch->numThreads)
            .flags(statistics::total);
        smtftqempty
            .init(fetch->numThreads)
            .flags(statistics::total);
        smtidleCycles
            .init(fetch->numThreads)
            .flags(statistics::total);
        smtblockedCycles
            .init(fetch->numThreads)
            .flags(statistics::total);
        fetchTargetsStartedPerCycle
            .init(0, fetch->numThreads, 1);
        fetchTargetsStartedByThread
            .init(fetch->numThreads)
            .flags(statistics::total);
        fetchLineRequestsCreatedPerCycle
            .init(0, 2 * fetch->numThreads, 1);
        decodeStallRate
            .flags(statistics::total);
        fetchBubbles
            .prereq(fetchBubbles);
        fetchBubbles_max
            .prereq(fetchBubbles_max);
        frontendBound
            .flags(statistics::total);
        frontendLatencyBound
            .flags(statistics::total);
        frontendBandwidthBound
            .flags(statistics::total);
        resolveEnqueueCount
            .init(1, 8, 1);
        resolveQueueOccupancy
            .init(0, 32, 1);
        redirectPendingFetchSkips
            .prereq(redirectPendingFetchSkips);
        redirectPendingOnlyFetchCycles
            .prereq(redirectPendingOnlyFetchCycles);
        traceMetaStores
            .prereq(traceMetaStores);
        traceMetaCleanupSquashCalls
            .prereq(traceMetaCleanupSquashCalls);
        traceMetaCleanupSquashEntries
            .prereq(traceMetaCleanupSquashEntries);
        traceMetaCleanupCommitCalls
            .prereq(traceMetaCleanupCommitCalls);
        fetchBlockState
            .init(1 << cpu->numThreads)
            .flags(statistics::total);
        fetchBlockState.subname(0, "BothUnBlocked");
        fetchBlockState.subname(1, "Tid0Blocked");
        fetchBlockState.subname(2, "Tid1Blocked");
        fetchBlockState.subname(3, "BothBlocked");
        fetchThrottleState
            .init(1 << cpu->numThreads)
            .flags(statistics::total);
        fetchThrottleState.subname(0, "BothUnThrottled");
        fetchThrottleState.subname(1, "Tid0Throttled");
        fetchThrottleState.subname(2, "Tid1Throttled");
        fetchThrottleState.subname(3, "BothThrottled");
        fetchBlockHoldCycle
            .init(2, 0, 999, 100)
            .flags(statistics::pdf);
        fetchBlockHoldCycle.subname(0, "UnBlocked");
        fetchBlockHoldCycle.subname(1, "Blocked");
        loadStallReasonHoldCycle
            .init((int)(StallReason::NumStallReasons) + 1, 0, 63, 8)
            .flags(statistics::pdf);
        loadStallReasonRaiseCycle
            .init((int)(StallReason::NumStallReasons) + 1, 0, 63, 8)
            .flags(statistics::pdf);
        flushForFlushPolicy
            .init(cpu->numThreads)
            .flags(statistics::total);
        flushForFlushPolicy
            .prereq(flushForFlushPolicy);
        flushFromFirstUseNoConsumer
            .prereq(flushFromFirstUseNoConsumer);
        mlpAwarePolicyActive
            .init(1 << cpu->numThreads)
            .flags(statistics::total);
        mlpAwarePolicyActive.subname(0, "BothInActive");
        mlpAwarePolicyActive.subname(1, "Tid0Active");
        mlpAwarePolicyActive.subname(2, "Tid1Active");
        mlpAwarePolicyActive.subname(3, "BothActive");
        mlpFetchBlockState
            .init(1 << cpu->numThreads)
            .flags(statistics::total);
        mlpFetchBlockState.subname(0, "BothUnBlocked");
        mlpFetchBlockState.subname(1, "Tid0Blocked");
        mlpFetchBlockState.subname(2, "Tid1Blocked");
        mlpFetchBlockState.subname(3, "BothBlocked");
        mlpFetchBlockHoldCycle
            .init(2, 0, 999, 100)
            .flags(statistics::pdf);
        mlpFetchBlockHoldCycle.subname(0, "UnBlocked");
        mlpFetchBlockHoldCycle.subname(1, "Blocked");
        mlpPolicyContribute
            .init(2)
            .flags(statistics::total);
        mlpPolicyContribute.subname(0, "NoMLP");
        mlpPolicyContribute.subname(1, "FindMLP");
}

void
Fetch::setIEWStage(IEW *iew_stage) {
    iewStage = iew_stage;
}

void
Fetch::setTimeBuffer(TimeBuffer<TimeStruct> *time_buffer)
{
    timeBuffer = time_buffer;

    // Create wires to get information from proper places in time buffer.
    fromDecode = timeBuffer->getWire(-decodeToFetchDelay);
    fromRename = timeBuffer->getWire(-renameToFetchDelay);
    fromIEW = timeBuffer->getWire(-iewToFetchDelay);
    fromCommit = timeBuffer->getWire(-commitToFetchDelay);
}

void
Fetch::initDecodeScheduler()
{
     // Initialize counters (same as before)
    lsqCounter = new InstsCounter();
    iqCounter  = new InstsCounter();
    robCounter = new InstsCounter();
    DPRINTF(Fetch, "Initialized SMT Decode Scheduler: 0\n");

    for (ThreadID tid = 0; tid < numThreads; tid++)
    {
        lsqCounter->setCounter(tid, 0);
        iqCounter->setCounter(tid, 0);
        robCounter->setCounter(tid, 0);
    }
    DPRINTF(Fetch, "Initialized SMT Decode Scheduler: 1\n");

    if (smtDecodePolicy == SMTDecodePolicy::ICount) {
        // Use ROB as default counter for icount
        decodeScheduler = new ICountScheduler(numThreads, robCounter);
    }
    else if (smtDecodePolicy == SMTDecodePolicy::DelayedICount) {
        decodeScheduler = new DelayedICountScheduler(numThreads, robCounter, delayedSchedulerDelay);
    }
    else if (smtDecodePolicy == SMTDecodePolicy::MultiPriority) {
        decodeScheduler = new MultiPrioritySched(numThreads, {lsqCounter, iqCounter, robCounter});
    }
    else if (smtDecodePolicy == SMTDecodePolicy::RoundRobin) {
        decodeScheduler = new RoundRobinScheduler(numThreads, robCounter);
    } else {
        panic("undifined smtDecodePolicy:%d\n", (int)smtDecodePolicy);
    }

    DPRINTF(Fetch, "Initialized SMT Decode Scheduler: %d\n", (int)smtDecodePolicy);
}

void
Fetch::setActiveThreads(std::list<ThreadID> *at_ptr)
{
    activeThreads = at_ptr;
}

void
Fetch::setFetchQueue(TimeBuffer<FetchStruct> *ftb_ptr)
{
    // Create wire to write information to proper place in fetch time buf.
    toDecode = ftb_ptr->getWire(0);

    // initialize to toDecode stall vector
    toDecode->fetchStallReason = stallReason;
}

void
Fetch::startupStage()
{
    assert(priorityList.empty());
    resetStage();

    // Fetch needs to start fetching instructions at the very beginning,
    // so it must start up in active state.
    switchToActive();

    if (isTraceMode() && !traceFetch->initTraceMode()) {
        fatal("Failed to initialize trace mode\n");
    }
}

void
Fetch::clearStates(ThreadID tid)
{
    clearFastFetchState(tid);
    clearResolveQueue(tid);
    setThreadStatus(tid, Running);
    set(threads[tid].fetchpc, cpu->pcState(tid));
    macroop[tid] = NULL;
    delayedCommit[tid] = false;
    clearRedirectPending(tid);
    clearCacheRequest(tid);
    pendingTraceSupplyValid[tid] = false;
    fetchQueue[tid].clear();
    squashIcachePrefetchHints(tid);
    deferVsetvlDecode[tid] = false;
    postSquashFetchBatchSize[tid] = 0;
    clearPredecodePipeline(tid);

    // Thread removal discards in-flight commit notifications. Clear the
    // policy latches here instead of waiting for a boundary that is gone.
    mlpAwareMode[tid] = false;
    mlpThreadFetchThrottled[tid] = false;
    mlpRemainingInsts[tid] = 0;
    mlpLongLatencyLoadSeqNum[tid] = 0;
    mlpFlushFromInitiated[tid] = false;
    mlpBlockStateHoldCycles[tid] = 0;

    // Leaving MLP mode selects the base policy; it must not retain the old
    // thread's block/flush state or its derived scheduler throttle either.
    threadFetchThrottled[tid] = false;
    lastLoadHeadSeqNum[tid] = UINT64_MAX;
    longLatencyStallCycles[tid] = 0;
    flushFromInitiated[tid] = false;
    blockStateHoldCycles[tid] = 0;
    smtBorrowThrottleCycles[tid] = 0;

    // TODO not sure what to do with priorityList for now
    // priorityList.push_back(tid);
}

void
Fetch::resetStage()
{
    numInst = 0;
    interruptPending = false;
    retryPkt.clear();
    if (retryTagRead.scheduled())
        cpu->deschedule(retryTagRead);
    cacheBlocked = false;

    priorityList.clear();

    // Setup PC and nextPC with initial state.
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        clearFastFetchState(tid);
        clearResolveQueue(tid);
        setThreadStatus(tid, Running);
        set(threads[tid].fetchpc, cpu->pcState(tid));
        macroop[tid] = NULL;

        delayedCommit[tid] = false;
        clearRedirectPending(tid);
        clearCacheRequest(tid);
        pendingTraceSupplyValid[tid] = false;
        ftqEntryFetchedInsts[tid] = 0;

        fetchQueue[tid].clear();
        clearPredecodePipeline(tid);

        priorityList.push_back(tid);
        deferVsetvlDecode[tid] = false;
        postSquashFetchBatchSize[tid] = 0;
        waitForVsetvl[tid] = false;

        // Startup and CPU takeover begin without any old in-flight MLP
        // boundary. Match clearStates() so stale policy latches cannot block
        // the new instruction stream. Keep learned predictor state intact.
        mlpAwareMode[tid] = false;
        mlpThreadFetchThrottled[tid] = false;
        mlpRemainingInsts[tid] = 0;
        mlpLongLatencyLoadSeqNum[tid] = 0;
        mlpFlushFromInitiated[tid] = false;
        mlpBlockStateHoldCycles[tid] = 0;

        threadFetchThrottled[tid] = false;
        lastLoadHeadSeqNum[tid] = UINT64_MAX;
        longLatencyStallCycles[tid] = 0;
        flushFromInitiated[tid] = false;
        blockStateHoldCycles[tid] = 0;
        smtBorrowThrottleCycles[tid] = 0;
    }

    wroteToTimeBuffer = false;
    _status = Inactive;

    if (traceFetch) {
        traceFetch->resetStage();
    }

    assert(dbpbtb);
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        dbpbtb->resetPC(tid, threads[tid].fetchpc->instAddr());
        squashIcachePrefetchHints(tid);
    }
}

void
Fetch::translateCacheRequests(ThreadID tid, size_t first)
{
    auto &group = threads[tid].cacheReq;
    setThreadStatus(tid, WaitingCache);
    setAllFetchStalls(tid, StallReason::ITlbStall);

    for (size_t i = first; i < group.lines.size(); ++i) {
        // A synchronous fault may shrink the group. Keep the Request alive
        // across the callback and read the group size again afterwards.
        const auto req = group.lines[i].req;
        cpu->mmu->translateTiming(req, cpu->thread[tid]->getTC(),
                                  new FetchTranslation(this),
                                  BaseMMU::Execute);
    }
}

void
Fetch::processCacheCompletion(PacketPtr raw_pkt)
{
    // The port transfers ownership even for an error or a squashed response.
    std::unique_ptr<Packet> pkt(raw_pkt);
    const ThreadID tid = cpu->contextToThread(pkt->req->contextId());
    auto &buffer = threads[tid];
    auto *line = buffer.cacheReq.find(pkt->req);
    if (!line || line->status != CacheWaitResponse) {
        ++fetchStats.icacheSquashes;
        return;
    }

    if (pkt->isError()) {
        line->fail(std::make_shared<RiscvISA::AddressFault>(
            pkt->req->getVaddr(), 0, RiscvISA::ExceptionCode::INST_ACCESS));
    } else {
        // TraceFetch supplies synthetic bytes, but still waits for cache
        // coverage through the completed prefix.
        if (!isTraceMode()) {
            const Addr offset = pkt->req->getVaddr() - buffer.startPC;
            assert(offset + pkt->getSize() <= buffer.cacheReq.totalSize);
            std::memcpy(buffer.data.get() + offset,
                        pkt->getConstPtr<uint8_t>(), pkt->getSize());
        }
        line->status = AccessComplete;
        if ((cpu->getTea() || cpu->getDip()) && pkt->cacheAccessDepth > 0)
            line->teaPsv |= TeaEvent::bit(TeaEvent::DR_L1);
    }
    updateCacheRequest(tid);
}

void
Fetch::updateCacheRequest(ThreadID tid)
{
    auto &buffer = threads[tid];
    auto &group = buffer.cacheReq;
    const auto status = group.getOverallStatus();
    if (status != AccessComplete && status != AccessFailed)
        return;

    buffer.validBytes = group.completedBytes();
    if (buffer.splitWaitKind) {
        const auto cycles = cpu->ticksToCycles(curTick() -
                                               buffer.splitWaitStart);
        if (buffer.splitWaitKind == 2)
            fetchStats.splitPageWaitCycles += cycles;
        else
            fetchStats.splitLineWaitCycles += cycles;
        buffer.splitWaitKind = 0;
    }
    if (status == AccessFailed) {
        group.discardAfterFault();
        discardRetryPackets(tid);
    }

    buffer.valid = true;
    cpu->wakeCPU();
    switchToActive();
    setThreadStatus(tid, Running);
}

void
Fetch::discardRetryPackets(ThreadID tid)
{
    retryPkt.erase(std::remove_if(retryPkt.begin(), retryPkt.end(),
        [this, tid](const auto &pkt) {
            return cpu->contextToThread(pkt->req->contextId()) == tid;
        }), retryPkt.end());
    // A rejected send still owns the port retry until recvReqRetry().
}

void
Fetch::clearCacheRequest(ThreadID tid)
{
    discardRetryPackets(tid);
    threads[tid].cacheReq.reset();
    threads[tid].reset();
    pendingHalfword[tid].reset();
}

void
Fetch::drainResume()
{
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        icachePrefetchNeedsResync[tid] = true;
    }
}

void
Fetch::drainSanityCheck() const
{
    assert(isDrained());
    assert(retryPkt.size() == 0);
    assert(!cacheBlocked);
    assert(!interruptPending);

    for (ThreadID i = 0; i < numThreads; ++i) {
        assert(fetchStatus[i] == Idle);
    }

    branchPred->drainSanityCheck();
}

bool
Fetch::isDrained() const
{
    /* Make sure that threads are either idle of that the commit stage
     * has signaled that draining has completed by setting the drain
     * stall flag. This effectively forces the pipeline to be disabled
     * until the whole system is drained (simulation may continue to
     * drain other components).
     */
    for (ThreadID i = 0; i < numThreads; ++i) {
        // Verify fetch queues are drained
        if (!fetchQueue[i].empty())
            return false;

        // Return false if not idle or drain stalled
        if (fetchStatus[i] != Idle) {
            return false;
        }
    }

    return !cacheBlocked;
}

void
Fetch::takeOverFrom()
{
    assert(cpu->getInstPort().isConnected());
    resetStage();

}

void
Fetch::drainStall(ThreadID tid)
{
}

void
Fetch::wakeFromQuiesce()
{
    DPRINTF(Fetch, "Waking up from quiesce\n");
    // Hopefully this is safe
    // @todo: Allow other threads to wake from quiesce.
    setThreadStatus(0, Running);
}

void
Fetch::switchToActive()
{
    if (_status == Inactive) {
        DPRINTF(Activity, "Activating stage.\n");

        cpu->activateStage(CPU::FetchIdx);

        _status = Active;
    }
}

void
Fetch::switchToInactive()
{
    if (_status == Active) {
        DPRINTF(Activity, "Deactivating stage.\n");

        cpu->deactivateStage(CPU::FetchIdx);

        _status = Inactive;
    }
}

void
Fetch::deactivateThread(ThreadID tid)
{
    // Update priority list
    auto thread_it = std::find(priorityList.begin(), priorityList.end(), tid);
    if (thread_it != priorityList.end()) {
        priorityList.erase(thread_it);
    }
}

bool
Fetch::lookupAndUpdateNextPC(const DynInstPtr &inst, PCStateBase &next_pc,
                             bool allow_two_fetch,
                             bool &continued_to_next_target,
                             bool &false_hit)
{
    // Do branch prediction check here.
    // A bit of a misnomer...next_PC is actually the current PC until
    // this function updates it.
    bool predict_taken = false;
    continued_to_next_target = false;
    false_hit = false;

    // Decoupled+BTB-only: compute next PC directly from the supplying FSQ entry.
    ThreadID tid = inst->threadNumber;
    assert(dbpbtb);
    assert(dbpbtb->ftqHasFetching(tid));
    const auto prediction = dbpbtb->ftqFetchBlock(tid);

    const Addr curr_pc = next_pc.instAddr();
    assert(prediction.startPC <= curr_pc && curr_pc < prediction.endPC);

    bool run_out = false;

    // Taken when the current PC matches the predicted control PC.
    predict_taken = prediction.taken && (curr_pc == prediction.controlPC);
    if (predict_taken) {
        auto &rpc = next_pc.as<GenericISA::PCStateWithNext>();
        rpc.pc(prediction.target);
        rpc.npc(prediction.target + 4);
        rpc.uReset();
        run_out = true;
    } else if (inst->staticInst->isMicroop()) {
        // Microops must advance uPC explicitly; they do not rely on decoder NPC.
        inst->staticInst->advancePC(next_pc);
        run_out = next_pc.instAddr() >= prediction.endPC;
    } else {
        // Sequential fetch: decoder already computed npc with correct inst size.
        auto &rpc = next_pc.as<RiscvISA::PCState>();
        const Addr fall_thru = rpc.npc();
        rpc.pc(fall_thru);
        // Placeholder; decoder will overwrite npc on the next decode.
        rpc.npc(fall_thru + 4);
        rpc.uReset();
        run_out = fall_thru >= prediction.endPC;
    }

    // Track how many dynamic instructions were fetched for this (legacy) FTQ/FSQ entry.
    ftqEntryFetchedInsts[tid]++;
    false_hit = run_out && prediction.taken && !predict_taken;
    if (false_hit) {
        DPRINTF(DecoupleBP,
                "False BTB hit at FTQ %lu: stream [%#lx, %#lx) "
                "predicted control %#lx -> %#lx, fetched through %#lx; "
                "redirect to fall-through %s\n",
                prediction.ftqId, prediction.startPC, prediction.endPC,
                prediction.controlPC, prediction.target,
                curr_pc, next_pc);
        // nonControlSquash mutates the FTQ without entering Fetch::doSquash;
        // advance FDIP generation so wrong-path hints and fills are dropped.
        squashIcachePrefetchHints(tid);
        dbpbtb->nonControlSquash(prediction.ftqId, next_pc,
                                 next_pc.instAddr(), inst->seqNum, tid,
                                 currentLoopIter);
        ftqEntryFetchedInsts[tid] = 0;
        threads[tid].valid = false;
        pendingHalfword[tid].reset();
    } else if (run_out) {
        // A split instruction still belongs to the source target. The
        // current buffer already supplies its successor.
        const bool joined = pendingHalfword[tid].has_value();
        if (!joined && enableTwoFetch && !isTraceMode() &&
            allow_two_fetch && predict_taken) {
            ++fetchStats.twoFetchAttempts;

            if (dbpbtb->ftqHasNext(tid)) {
                const auto next_prediction = dbpbtb->ftqFetchBlock(tid, 1);
                const bool target_matches =
                    next_pc.instAddr() == next_prediction.startPC;
                const bool valid_range =
                    next_prediction.startPC >= prediction.startPC &&
                    next_prediction.endPC >= next_prediction.startPC;
                const bool fits_window = valid_range &&
                    next_prediction.demandEndPC() - prediction.startPC <=
                        twoFetchMaxBytes &&
                    next_prediction.demandEndPC() - threads[tid].startPC <=
                        threads[tid].validBytes &&
                    next_prediction.startPC >= threads[tid].startPC &&
                    (next_prediction.startPC / RiscvISA::PageBytes ==
                     prediction.startPC / RiscvISA::PageBytes);
                const bool has_fetch_capacity =
                    numInst < fetchWidth &&
                    fetchQueue[tid].size() < fetchQueueSize;
                const bool can_cross_boundary =
                    !redirectPending[tid] &&
                    (!checkInterrupt(next_pc.instAddr()) ||
                     delayedCommit[tid]);

                continued_to_next_target = target_matches && fits_window &&
                    has_fetch_capacity && can_cross_boundary;
            }
        }

        dbpbtb->consumeFetchTarget(ftqEntryFetchedInsts[tid], tid);
        ftqEntryFetchedInsts[tid] = 0;
        pendingHalfword[tid].reset();
        if (joined) {
            assert(dbpbtb->ftqHasFetching(tid));
            assert(threads[tid].startPC ==
                   dbpbtb->ftqFetchBlock(tid).startPC);
        } else if (continued_to_next_target) {
            dbpbtb->markTwoFetchBlock(tid);
            threads[tid].usedForTwoFetch = true;
            ++fetchStats.twoFetchSuccesses;
            DPRINTF(DecoupleBP,
                    "2Fetch: continue with FTQ %lu in the current buffer.\n",
                    dbpbtb->ftqFetchBlock(tid).ftqId);
        } else {
            threads[tid].valid = false;
            DPRINTF(DecoupleBP, "Used up fetch targets.\n");
        }
    }

    inst->setLoopIteration(currentLoopIter);

    // For decoupled frontend, the instruction type is predicted with BTB
    if (!predict_taken) {
        inst->setPredTarg(next_pc);
        inst->setPredTaken(false);
        return false;
    }

    DPRINTF(Fetch, "[tid:%i] [sn:%llu] Branch at PC %#x predicted to be taken to %s\n",
            tid, inst->seqNum, inst->pcState().instAddr(), next_pc);
    DPRINTF(Fetch, "[tid:%i] [sn:%llu] Branch at PC %#x "
            "predicted to go to %s\n",
            tid, inst->seqNum, inst->pcState().instAddr(), next_pc);
    inst->setPredTarg(next_pc);
    inst->setPredTaken(predict_taken);

    ++fetchStats.branches;

    if (predict_taken) {
        ++fetchStats.predictedBranches;
    }

    return predict_taken;
}

void
Fetch::handleSuccessfulTranslation(ThreadID tid,
                                   DemandFetchRequest::Line &line)
{
    const auto &req = line.req;
    // Reject accesses outside physical memory as architectural fetch faults.
    if (!cpu->system->isMemAddr(req->getPaddr()) ||
        !cpu->system->isMemAddr(req->getPaddr() + req->getSize() - 1)) {
        line.fail(std::make_shared<RiscvISA::AddressFault>(
            req->getVaddr(), 0, RiscvISA::ExceptionCode::INST_ACCESS));
        return;
    }

    auto *pkt = new Packet(req, MemCmd::ReadReq);
    pkt->allocate();
    pkt->setSendRightAway();
    ++fetchStats.cacheLines;
    setAllFetchStalls(tid, StallReason::IcacheStall);

    if (!cacheBlocked && sendDemandPacket(pkt)) {
        line.status = CacheWaitResponse;
        lastIcacheStall[tid] = curTick();
        ppFetchRequestSent->notify(req);
    } else {
        if (!cacheBlocked)
            pkt->setRetriedPkt();
        cacheBlocked = true;
        line.status = CacheWaitRetry;
        retryPkt.emplace_back(pkt);
    }
}

void
Fetch::deliverFetchFault(ThreadID tid, const Fault &fault)
{
    auto &buffer = threads[tid];
    auto &pc = buffer.fetchpc->as<RiscvISA::PCState>();
    const unsigned size =
        pendingHalfword[tid] ? 4 : buffer.refillInstructionSize;
    if (size) {
        pc.compressed(size == 2);
        pc.npc(pc.instAddr() + size);
    }
    // The current instruction PC remains at the low halfword. The fault
    // itself holds the address of the request for the inaccessible bytes.
    DynInstPtr instruction =
        buildInst(tid, nopStaticInstPtr, nullptr, pc, pc, false);
    instruction->setVersion(localSquashVer[tid]);
    instruction->setNotAnInst();
    instruction->fault = fault;
    std::unique_ptr<PCStateBase> next_pc(pc.clone());
    instruction->staticInst->advancePC(*next_pc);
    set(instruction->predPC, next_pc);

    ++numInst;
    clearCacheRequest(tid);
    wroteToTimeBuffer = true;
    cpu->activityThisCycle();
    setThreadStatus(tid, TrapPending);
    DPRINTF(FetchFault, "[tid:%i] Fault (%s) at PC %s\n",
            tid, fault->name(), pc);
}

void
Fetch::finishTranslation(const Fault &fault, const RequestPtr &mem_req,
                         bool delayed)
{
    const ThreadID tid = cpu->contextToThread(mem_req->contextId());
    auto &group = threads[tid].cacheReq;
    auto *line = group.find(mem_req);
    if (!line || line->status != TlbWait) {
        ++fetchStats.tlbSquashes;
        return;
    }

    assert(!cpu->switchedOut());
    cpu->wakeCPU();
    if ((cpu->getTea() || cpu->getDip()) && delayed)
        line->teaPsv |= TeaEvent::bit(TeaEvent::DR_TLB);

    if (fault != NoFault)
        line->fail(fault);
    else
        handleSuccessfulTranslation(tid, *line);

    updateCacheRequest(tid);
    _status = updateFetchStatus();
}

void
Fetch::doSquash(PCStateBase &new_pc, const DynInstPtr squashInst, const InstSeqNum seqNum,
        ThreadID tid)
{
    DPRINTF(Fetch, "[tid:%i] Squashing, setting PC to: %s. seqNum: %lu\n",
            tid, new_pc, seqNum);
    squashResolveQueue(tid, seqNum);
    // Notify the value predictor at the point the frontend actually stops
    // fetching down the wrong path: instructions fetched after the commit
    // stage initiated this squash have already entered the predictor's
    // inflight window and are only cleaned up here.
    if (valuePred) {
        valuePred->squash(tid, seqNum);
    }
    if (squashInst) {
        DPRINTF(Fetch, "[tid:%i] Squash caused by inst at PC: %s, seqNum: %lu\n",
                tid, squashInst->pcState(), squashInst->seqNum);
    }

    // restore vtype
    uint8_t restored_vtype = cpu->readMiscReg(RiscvISA::MISCREG_VTYPE, tid);
    for (auto& it : cpu->instList) {
        if (!it->isSquashed() &&
            it->seqNum <= seqNum &&
            it->staticInst->isVectorConfig()) {
            auto vset = static_cast<RiscvISA::VConfOp*>(it->staticInst.get());
            if (vset->vtypeIsImm) {
                restored_vtype = vset->earlyVtype;
            }
        }
    }
    decoder[tid]->as<RiscvISA::Decoder>().setVtype(restored_vtype);

    // Native speculative targets may be odd. Trace mapping can produce
    // odd PCs that identify distinct records and must survive recovery.
    if (!isTraceMode() && new_pc.instAddr() % 2 != 0) {
        // Modify new_pc directly to make it 2-byte aligned
        auto& riscv_pc = new_pc.as<RiscvISA::PCState>();
        riscv_pc.set(new_pc.instAddr() & ~1);
        set(threads[tid].fetchpc, new_pc);
        DPRINTF(Fetch, "[tid:%i] pc is misaligned, aligned to %#lx\n", tid, new_pc.instAddr());
    } else {
        set(threads[tid].fetchpc, new_pc);
    }
    if (squashInst && squashInst->pcState().instAddr() == new_pc.instAddr())
        macroop[tid] = squashInst->macroop;
    else
        macroop[tid] = NULL;
    decoder[tid]->reset();
    clearRedirectPending(tid);

    clearCacheRequest(tid);
    pendingTraceSupplyValid[tid] = false;

    setThreadStatus(tid, Squashing);
    setAllFetchStalls(tid, StallReason::BpStall); // may caused by other stages like load and store

    // Empty fetch queue
    fetchQueue[tid].clear();
    clearFastFetchState(tid);
    deferVsetvlDecode[tid] = true;
    postSquashFetchBatchSize[tid] = 0;
    clearPredecodePipeline(tid);


    // microops are being squashed, it is not known wheather the
    // youngest non-squashed microop was  marked delayed commit
    // or not. Setting the flag to true ensures that the
    // interrupts are not handled when they cannot be, though
    // some opportunities to handle interrupts may be missed.
    delayedCommit[tid] = true;

    ftqEntryFetchedInsts[tid] = 0;
    squashIcachePrefetchHints(tid);

    if (traceFetch) {
        traceFetch->handleTraceSquash(tid, new_pc, squashInst, seqNum);
    }

    ++fetchStats.squashCycles;
}

void
Fetch::flushFetchBuffer()
{
    for (ThreadID i = 0; i < numThreads; ++i) {
        clearCacheRequest(i);
        squashIcachePrefetchHints(i);
        if (fetchStatus[i] == WaitingCache)
            setThreadStatus(i, Running);
    }
}

Addr
Fetch::getPreservedReturnAddr(const DynInstPtr &dynInst)
{
    assert(dbpbtb);
    return dbpbtb->getPreservedReturnAddr(dynInst);
}

void
Fetch::squashFromDecode(PCStateBase &new_pc, const DynInstPtr squashInst,
        const InstSeqNum seq_num, ThreadID tid)
{
    DPRINTF(Fetch, "[tid:%i] Squashing from decode.\n", tid);

    doSquash(new_pc, squashInst, seq_num, tid);

    // Tell the CPU to remove any instructions that are in flight between
    // fetch and decode.
    cpu->removeInstsUntil(seq_num, tid);
}

Fetch::FetchStatus
Fetch::updateFetchStatus()
{
    //Check Running
    std::list<ThreadID>::iterator act_tid = activeThreads->begin();
    std::list<ThreadID>::iterator end = activeThreads->end();

    while (act_tid != end) {
        ThreadID tid = *act_tid++;

        if (canFetchInstructions(tid) || fetchStatus[tid] == Squashing ||
            threads[tid].cacheReq.getOverallStatus() == AccessComplete) {

            if (_status == Inactive) {
                DPRINTF(Activity, "[tid:%i] Activating stage.\n",tid);

                if (threads[tid].cacheReq.getOverallStatus() == AccessComplete) {
                    DPRINTF(Activity, "[tid:%i] Activating fetch due to cache"
                            "completion\n",tid);
                }

                cpu->activateStage(CPU::FetchIdx);
            }

            return Active;
        }
    }

    // Stage is switching from active to inactive, notify CPU of it.
    if (_status == Active) {
        DPRINTF(Activity, "Deactivating stage.\n");

        cpu->deactivateStage(CPU::FetchIdx);
    }

    return Inactive;
}

void
Fetch::squash(PCStateBase &new_pc, const InstSeqNum seq_num,
        DynInstPtr squashInst, ThreadID tid)
{
    DPRINTF(Fetch, "[tid:%i] Squash from commit.\n", tid);

    doSquash(new_pc, squashInst, seq_num, tid);
    assert((isTraceMode() || new_pc.instAddr() % 2 == 0) &&
           "native squash PC should be 2-byte aligned");

    // Tell the CPU to remove any instructions that are not in the ROB.
    cpu->removeInstsNotInROB(tid);
}

void
Fetch::tick()
{
    // Initialize state for this tick cycle
    bool status_change = initializeTickState();

    // Simple decoupled+BTB ordering:
    // - first consume incoming squashes/redirects (in initializeTickState())
    // - then advance predictor pipeline + try to supply an FTQ head
    // - then run fetch using the supplied FTQ entry (if any)
    assert(dbpbtb);
    dbpbtb->tick();
    issueIcachePrefetchHints();

    // Perform fetch operations and instruction delivery
    fetchAndProcessInstructions(status_change);
}

void
Fetch::squashIcachePrefetchHints(ThreadID tid)
{
    icachePrefetchNeedsResync[tid] = true;
    if (cpu->fdipPrefetcher) {
        cpu->fdipPrefetcher->squashThread(tid);
        icachePrefetchLastGen[tid] =
            cpu->fdipPrefetcher->currentGeneration(tid);
    }
}

void
Fetch::issueIcachePrefetchHints()
{
    if (cpu->fdipPrefetcher == nullptr || dbpbtb == nullptr ||
        cpu->drainState() != DrainState::Running) {
        return;
    }

    const unsigned max_ahead = cpu->fdipPrefetcher->lookaheadEntriesLimit();
    if (max_ahead == 0 || activeThreads->empty()) {
        return;
    }

    const bool trace_mode = isTraceMode();
    using branch_prediction::btb_pred::FetchTargetId;
    // Arbitrate at most one FDIP bundle per cycle across active threads on
    // the shared L1I S0 port, rotating round-robin.
    for (ThreadID step = 0; step < numThreads; ++step) {
        const ThreadID tid = (icachePrefetchRrTid + step) % numThreads;
        if (std::find(activeThreads->begin(), activeThreads->end(), tid) ==
            activeThreads->end()) {
            continue;
        }
        if ((tid == 0 && interruptPending) || fetchStatus[tid] == Idle ||
            fetchStatus[tid] == Squashing ||
            fetchStatus[tid] == TrapPending) {
            continue;
        }
        if (trace_mode && traceFetch->isInputExhausted(tid)) {
            continue;
        }
        if (!dbpbtb->ftqHasFetching(tid)) {
            continue;
        }

        const uint64_t cur_gen = cpu->fdipPrefetcher->currentGeneration(tid);
        if (cur_gen != icachePrefetchLastGen[tid]) {
            icachePrefetchLastGen[tid] = cur_gen;
            icachePrefetchNeedsResync[tid] = true;
        }

        const FetchTargetId demand = dbpbtb->ftqFetchId(tid);
        if (icachePrefetchNeedsResync[tid] ||
            icachePrefetchPtr[tid] < demand) {
            icachePrefetchPtr[tid] = demand;
            icachePrefetchNeedsResync[tid] = false;
        }

        const FetchTargetId bpu = dbpbtb->ftqBpuPtr(tid);
        const FetchTargetId first_id = icachePrefetchPtr[tid];
        if (bpu == 0 || first_id >= bpu ||
            !fdipWithinLookahead(first_id, demand, max_ahead) ||
            !dbpbtb->ftqHasTarget(tid, first_id)) {
            continue;
        }

        const auto first_pred = dbpbtb->ftqFetchBlockById(tid, first_id);
        const auto first_lines = fdipTargetLines(
            first_pred, cacheBlkSize, fetchBufferSize, trace_mode);

        FdipTargetLines second_lines;
        const FdipTargetLines *second_ptr = nullptr;
        const FetchTargetId next_id = first_id + 1;
        if (next_id < bpu &&
            fdipWithinLookahead(next_id, demand, max_ahead) &&
            dbpbtb->ftqHasTarget(tid, next_id)) {
            const auto second_pred = dbpbtb->ftqFetchBlockById(tid, next_id);
            second_lines = fdipTargetLines(
                second_pred, cacheBlkSize, fetchBufferSize, trace_mode);
            second_ptr = &second_lines;
        }

        const FdipBundlePlan plan = planFdipBundle(
            first_lines, second_ptr, cacheBlkSize);
        std::vector<prefetch::FDIPPrefetchHint> hints;
        hints.reserve(plan.lineCount);
        for (unsigned i = 0; i < plan.lineCount; ++i) {
            prefetch::FDIPPrefetchHint hint;
            hint.tid = tid;
            hint.ftqId = plan.lines[i].ftqId;
            hint.generation = cur_gen;
            hint.vaddr = plan.lines[i].vaddr;
            hint.pc = plan.lines[i].pc;
            hint.contextId = cpu->thread[tid]->contextId();
            // Equal priority preserves strict FIFO (ascending FTQ age) order
            // in Queued::pfq without inversion as demand advances.
            hint.priority = 0;
            hint.twoPrefetchCase = plan.twoCase;
            hints.push_back(hint);
        }

        icachePrefetchRrTid = (tid + 1) % numThreads;
        if (hints.empty() || !cpu->fdipPrefetcher->submitFDIPBundle(hints)) {
            return;
        }

        DPRINTF(FDIP,
                "bundle tid=%d pf=%llu bpu=%llu targets=%u lines=%zu "
                "case=%u gen=%llu\n",
                tid, static_cast<unsigned long long>(first_id),
                static_cast<unsigned long long>(bpu), plan.advance,
                hints.size(), static_cast<unsigned>(plan.twoCase),
                static_cast<unsigned long long>(cur_gen));
        icachePrefetchPtr[tid] += plan.advance;
        return;
    }
}

bool
Fetch::initializeTickState()
{
    resolveSquashCutoff.fill(std::nullopt);
    std::list<ThreadID>::iterator threads = activeThreads->begin();
    std::list<ThreadID>::iterator end = activeThreads->end();
    bool status_change = false;

    wroteToTimeBuffer = false;
    for (ThreadID tid = 0; tid < numThreads; ++tid)
        setAllFetchStalls(tid, StallReason::NoStall);

    // get the distribution of fetch status
    fetchStats.fetchStatusDist[fetchStatus[0]]++;

    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        if (!redirectPending[tid]) {
            continue;
        }
        if (redirectPendingCycles[tid] == 0) {
            clearRedirectPending(tid);
        } else {
            --redirectPendingCycles[tid];
        }
    }

    // Check signal updates for all active threads
    while (threads != end) {
        ThreadID tid = *threads++;

        // Check the signals for each thread to determine the proper status
        // for each thread.
        bool updated_status = checkSignalsAndUpdate(tid);
        status_change =  status_change || updated_status;
        if (fromCommit->commitInfo[tid].emptyROB) {
            waitForVsetvl[tid] = false;
        }
    }

    handleIEWSignals();

    DPRINTF(Fetch, "Running stage.\n");
    return status_change;
}

void
Fetch::fetchAndProcessInstructions(bool status_change)
{
    advancePredecodePipeline();

    fetchLineRequestsCreated = 0;
    // Fetch instructions from active threads
    for (threadFetched = 0; threadFetched < numFetchingThreads;
         threadFetched++) {
        // Fetch each of the actively fetching threads.
        fetch(status_change);
    }

    fetchStats.fetchLineRequestsCreatedPerCycle.sample(
        fetchLineRequestsCreated);

    // === Block Policy: consume IEW long-latency signals ===
    checkLongLatencyLoads();

    // Pass stall reasons to decode stage
    toDecode->fetchStallReason = stallReason;

    // Record number of instructions fetched this cycle for distribution.
    fetchStats.nisnDist.sample(numInst);

    if (status_change) {
        // Change the fetch stage status if there was a status change.
        _status = updateFetchStatus();
    }

    // Handle interrupt processing in full system mode
    handleInterrupts();

    // Send instructions to decode stage, update stall reasons and measure frontend bubbles.
    sendInstructionsToDecode();
}

void
Fetch::handleInterrupts()
{
    if (FullSystem) {
        if (fromCommit->commitInfo[0].interruptPending) {
            DPRINTF(Fetch, "Set interrupt pending.\n");
            interruptPending = true;
        }

        if (fromCommit->commitInfo[0].clearInterrupt) {
            DPRINTF(Fetch, "Clear interrupt pending.\n");
            interruptPending = false;
        }
    }
}

ThreadID
Fetch::selectUnstalledThread()
{
    ThreadID selected = InvalidThreadID;
    bool has_candidate = false;
    bool has_unthrottled_candidate = false;
    bool candidate[MaxThreads];
    bool throttled[MaxThreads];

    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        candidate[tid] = true;
        throttled[tid] = false;

        // update throttle status
        //
        // Policy differences:
        //   BlockStallPolicy (Hold):
        //     - throttle_now uses BASE throttle (ROB/IQ full, memory pressure)
        //     - block is an ADDITIONAL throttle source: when isThrottlePolicyActive()
        //       and thread is blocked, throttled[tid] is set directly (OR with base)
        //   BlockThrottlePolicy (Drive):
        //     - throttle_now = threadFetchThrottled[tid] (block REPLACES base throttle)
        //     - the block signal continuously refreshes smtBorrowThrottleCycles hold counter
        //   FlushFromLoadPolicy / FlushFromUsePolicy:
        //     - same throttle behavior as BlockThrottlePolicy (block drives throttle)
        //     - additionally initiates a squash to free pipeline resources
        bool throttle_active = isThrottlePolicyActive();
        bool thread_fetch_throttled = mlpAwareMode[tid] ?
            mlpThreadFetchThrottled[tid] : threadFetchThrottled[tid];
        {
            bool throttle_now = false;
            if (isBlockPolicy()) {
                // BlockThrottlePolicy completely replaces base throttle policy
                throttle_now = thread_fetch_throttled;
            } else {
                // base throttle policy
                throttle_now =
                    smtHasBorrowThrottleStall(fromIEW->iewInfo[tid]) ||
                    smtHasMemoryPressure(fromIEW->iewInfo[tid], smtLdstqHighWater);
            }
            if (throttle_now) {
                smtBorrowThrottleCycles[tid] = smtBorrowThrottleHoldCycles;
            } else if (smtBorrowThrottleCycles[tid] > 0) {
                --smtBorrowThrottleCycles[tid];
            }
            // BlockStallPolicy and Flush*Policy will directly set throttled[tid]
            if ((smtFetchBlockPolicy == SMTFetchBlockPolicy::BlockStallPolicy ||
                 isFlushPolicy()) &&
                throttle_active && thread_fetch_throttled) {
                throttled[tid] = true;
            }
            throttled[tid] |= smtBorrowThrottleCycles[tid] > 0;
        }

        // thread can not candidate has lowest priv, should not be chosen
        if (stallSig->blockFetch[tid] || fetchQueue[tid].empty()) {
            smtBorrowThrottleCycles[tid] = 0;
            lsqCounter->setCounter(tid, UINT64_MAX);
            iqCounter->setCounter(tid, UINT64_MAX);
            robCounter->setCounter(tid, UINT64_MAX);
            candidate[tid] = false;
            continue;
        }
        // flush policy: should not pipedown insts
        if ((smtFetchBlockPolicy == SMTFetchBlockPolicy::BlockStallPolicy ||
             isFlushPolicy()) &&
             throttle_active && thread_fetch_throttled) {
            smtBorrowThrottleCycles[tid] = 0;
            lsqCounter->setCounter(tid, UINT64_MAX);
            iqCounter->setCounter(tid, UINT64_MAX);
            robCounter->setCounter(tid, UINT64_MAX);
            candidate[tid] = false;
            continue;
        }
        has_candidate = true;
    }
    if (has_candidate) {
        for (ThreadID tid = 0; tid < numThreads; ++tid) {
            if (!candidate[tid]) continue;
            bool thread_fetch_throttled = mlpAwareMode[tid] ?
                mlpThreadFetchThrottled[tid] : threadFetchThrottled[tid];
            lsqCounter->setCounter(tid, fromIEW->iewInfo[tid].ldstqCount);
            iqCounter->setCounter(tid, fromIEW->iewInfo[tid].iqCount);
            robCounter->setCounter(tid, fromIEW->iewInfo[tid].robCount);
            if (throttled[tid]) {
                lsqCounter->setCounter(tid, UINT64_MAX - 1);
                iqCounter->setCounter(tid, UINT64_MAX - 1);
                robCounter->setCounter(tid, UINT64_MAX - 1);
            } else {
                has_unthrottled_candidate = true;
            }
            DPRINTF(Fetch,
                    "[tid:%i] block=%u mem_pressure=%u hold=%u throttled=%u lsq=%u iq=%u rob=%u\n",
                    tid, thread_fetch_throttled,
                    smtHasMemoryPressure(fromIEW->iewInfo[tid], smtLdstqHighWater),
                    smtBorrowThrottleCycles[tid], throttled[tid], fromIEW->iewInfo[tid].ldstqCount,
                    fromIEW->iewInfo[tid].iqCount, fromIEW->iewInfo[tid].robCount);
        }
        // while both threads are throttled, select policy as both threads are not throttle
        if (!has_unthrottled_candidate) {
            for (ThreadID tid = 0; tid < numThreads; ++tid) {
                if (!candidate[tid]) continue;
                lsqCounter->setCounter(tid, fromIEW->iewInfo[tid].ldstqCount);
                iqCounter->setCounter(tid, fromIEW->iewInfo[tid].iqCount);
                robCounter->setCounter(tid, fromIEW->iewInfo[tid].robCount);
            }
        }
        int throttleState = 0;
        for (ThreadID tid = numThreads - 1; tid >= 0; tid--) {
            throttleState = (throttleState << 1) + (int)(!candidate[tid] || throttled[tid]);
        }
        fetchStats.fetchThrottleState[throttleState]++;
        selected = decodeScheduler->getThread();
    } else {
        DPRINTF(Fetch, "No candidate thread at this tick!\n");
    }
    return selected;
}

bool
Fetch::isThrottlePolicyActive()
{
    if (smtFetchBlockPolicy == SMTFetchBlockPolicy::BaseLine) {
        return false;
    }
    int blocked_count = 0;
    int unblocked_count = 0;

    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        bool thread_fetch_throttled = mlpAwareMode[tid] ?
            mlpThreadFetchThrottled[tid] : threadFetchThrottled[tid];
        if (thread_fetch_throttled)
            blocked_count++;
        else
            unblocked_count++;
    }

    // Only active when both blocked and unblocked candidates exist
    return (blocked_count > 0 && unblocked_count > 0);
}

void
Fetch::sendInstructionsToDecode()
{

    toDecode->fastFetchMask.reset();
    toDecode->normalFetchMask.reset();
    toDecode->fastFetchRouted = false;
    toDecode->fastFetchEpoch = 0;
    toDecode->normalReadyCycle = cpu->curCycle() + normalDeliveryDelay;
    toDecode->fastFetchStopReason = FastFetchStopReason::None;

    // Reset the number of instructions we've fetched
    numInst = 0;

    bool any_thread_active = false;
    for (int i = 0; i < numThreads; i++) {
        if (!stallSig->blockFetch[i]) {
            any_thread_active = true;
            //break;
        }else{
            fetchStats.smtdecodeStalls[i]++;
        }

        // === Flush Policy: initiate flush after asymmetric check passes ===
        if (isFlushPolicy() && isThrottlePolicyActive()) {
            bool fromUse = smtFetchBlockPolicy == SMTFetchBlockPolicy::FlushFromUsePolicy;
            bool isMlpDetect = smtMlpFetchBlockPolicy == SMTMLPFetchBlockPolicy::MlpDetectPolicy;
            if (mlpAwareMode[i]) {
                if (mlpThreadFetchThrottled[i] && !mlpFlushFromInitiated[i]) {
                    DynInstPtr mlpInst = iewStage->findRobInst(i, mlpLongLatencyLoadSeqNum[i]);
                    if (mlpInst) {
                        flushFromInitiateFlush(mlpInst, i, fromUse, mlpAwareMode[i]);
                    }
                }
            } else {
                if (threadFetchThrottled[i] && !flushFromInitiated[i]) {
                    if (isMlpDetect) {
                        // MLP Detect: find the youngest miss Load in LoadQueue
                        InstSeqNum loadSeqNum = iewStage->ldstQueue.getLoadHeadSeqNum(i);
                        DynInstPtr loadInst = iewStage->findRobInst(i, loadSeqNum);
                        bool findMlp = false;
                        int lqSize = iewStage->ldstQueue.numLoads(i);
                        for (int lqOffset = 0; lqOffset < lqSize; lqOffset++) {
                            DynInstPtr inst =
                                iewStage->ldstQueue.getLoadInst(i, lqOffset);
                            if (!inst) continue;
                            if (inst->seqNum <= loadSeqNum) continue;
                            StallReason lqReason = iewStage->checkingLoadStoreInst(inst);
                            if (isLongLatency(lqReason)) {
                                loadSeqNum = inst->seqNum;
                                loadInst = inst;
                                findMlp = true;
                            }
                        }
                        if (loadInst) {
                            assert(!loadInst->isControl());
                            flushFromInitiateFlush(loadInst, i, fromUse, mlpAwareMode[i]);
                            fetchStats.mlpPolicyContribute[(int)findMlp]++;
                        }
                    } else {
                        InstSeqNum loadSeqNum = iewStage->ldstQueue.getLoadHeadSeqNum(i);
                        DynInstPtr loadInst = iewStage->findRobInst(i, loadSeqNum);
                        if (loadInst) {
                            assert(!loadInst->isControl());
                            flushFromInitiateFlush(loadInst, i, fromUse, mlpAwareMode[i]);
                        }
                    }
                }
            }
        }
    }

    if (!any_thread_active) {
        // All threads are blocked, no instructions to send.
        // Publish each blocked thread's own stall reason; initializeTickState
        // reset them all to NoStall, so the first-blocked-tid-only pattern
        // left the others with bogus NoStall samples in IEW.
        for (int i = 0; i < numThreads; i++) {
            if (stallSig->blockFetch[i]) {
                setAllFetchStalls(i, stallSig->fetchBlockReason[i]);
            }
        }

        toDecode->fetchStallReason = stallReason;

        for (int i = 0; i < numThreads; i++) {
            measureFrontendBubbles(0, i);
        }
        fetchStats.decodeThreadsPerCycle.sample(0);
        fetchStats.instsSentToDecodePerCycle.sample(0);
        return;
    }

    const ThreadID primary_tid = selectUnstalledThread();

    if (primary_tid == InvalidThreadID) {
        DPRINTF(Fetch, "All threads are stalled, no thread selected.\n");
        // Active threads still need to replace initializeTickState's default
        // NoStall even when none has queued instructions to select.
        for (const ThreadID tid : *activeThreads) {
            updateStallReasons(0, tid);
        }
        for (int i = 0; i < numThreads; i++) {
            measureFrontendBubbles(0, i);
        }
        fetchStats.decodeThreadsPerCycle.sample(0);
        fetchStats.instsSentToDecodePerCycle.sample(0);
        return;
    }

    std::vector<ThreadID> selected_tids{primary_tid};
    for (ThreadID tid = 0;
         tid < numThreads && selected_tids.size() < numPreDispatchThreads;
         ++tid) {
        bool block_policy_active = isThrottlePolicyActive();
        if (tid != primary_tid && !stallSig->blockFetch[tid] &&
            !fetchQueue[tid].empty() &&
            !(block_policy_active && (mlpAwareMode[tid] ?
                mlpThreadFetchThrottled[tid] : threadFetchThrottled[tid]))) {
            selected_tids.push_back(tid);
        }
    }

    unsigned total_insts_to_decode = 0;
    for (const ThreadID tid : selected_tids) {
        DPRINTF(Fetch, "select Unstalled [tid:%i]\n", tid);

        unsigned thread_insts = 0;
        auto &insts = fetchQueue[tid];

        if (deferVsetvlDecode[tid] && postSquashFetchBatchSize[tid] > 0) {
            const auto batch_end = insts.begin() +
                std::min<size_t>(postSquashFetchBatchSize[tid], insts.size());
            const bool has_vsetvli = std::any_of(
                    insts.begin(), batch_end,
                    [](const DynInstPtr& inst) {
                        if (!inst->staticInst->isVectorConfig())
                            return false;
                        const auto *vset = static_cast<const RiscvISA::VConfOp *>(
                            inst->staticInst.get());
                        return vset->vtypeIsImm;
                    });
            deferVsetvlDecode[tid] = false;
            postSquashFetchBatchSize[tid] = 0;
            if (has_vsetvli) {
                DPRINTF(Fetch,
                        "[tid:%i] Deferring post-squash vsetvli/vsetivli batch "
                        "in fetch queue for one cycle.\n",
                        tid);
                measureFrontendBubbles(0, tid);
                // Record BpStall for the deferred cycle; without this the
                // initializeTickState NoStall reset leaks through and IEW
                // undercounts fetch-bound stalls on the squash cycle.
                setAllFetchStalls(tid, StallReason::BpStall);
                continue;
            }
        }

        if (enableFastFetch && packetRoutingEnabled &&
            enableFastFetchOnEmpty && !fastFetchPending[tid] && !insts.empty() &&
            fetchStatus[tid] == Running && !redirectPending[tid] &&
            !cpu->isDraining() && cpu->getDecode()->canStartEmptyFastFetch(tid)) {
            startFastFetch(tid, true);
        }
        const auto packet_block = insts.empty() ? 0 : insts.front()->getFtqId();
        if (packetRoutingEnabled) {
            toDecode->fastFetchEpoch = fastFetchEpoch[tid];
        }
        // Preserve the normal packet boundaries; Decode bypasses a whole
        // packet or leaves it on the normal link.
        while (!insts.empty() && thread_insts < decodeWidth) {
            assert(toDecode->size < MaxWidth);
            const auto &inst = insts.front();
            if (packetRoutingEnabled && prepareFastFetchMask(inst)) {
                toDecode->fastFetchMask.set(toDecode->size);
            }
            toDecode->normalFetchMask.set(toDecode->size);
            toDecode->insts[toDecode->size++] = inst;
            DPRINTF(FastFetch,
                    "send tid=%u seq=%llu pc=%#lx ftq=%llu\n",
                    tid, inst->seqNum, inst->pcState().instAddr(),
                    inst->getFtqId());
            DPRINTF(Fetch,
                    "[tid:%i] [sn:%llu] Sending instruction to decode "
                    "from fetch queue. Fetch queue size: %i.\n",
                    tid, inst->seqNum, insts.size());

            wroteToTimeBuffer = true;
            insts.pop_front();
            ++thread_insts;
        }
        if (packetRoutingEnabled && thread_insts) {
            const auto &last = toDecode->insts[toDecode->size - 1];
            const bool complete =
                last->pcState().getFallThruPC() >= last->getFetchBlockEndPC() ||
                (last->isControl() && last->readPredTaken()) ||
                (!insts.empty() && insts.front()->getFtqId() != packet_block);
            DPRINTF(FastFetch,
                    "packet tid=%u epoch=%llu ftq=%llu size=%u mask=%#llx "
                    "ready=%llu complete=%u reason=%u\n",
                    tid, toDecode->fastFetchEpoch, packet_block, thread_insts,
                    toDecode->fastFetchMask.to_ullong(),
                    static_cast<uint64_t>(toDecode->normalReadyCycle),
                    complete,
                    static_cast<unsigned>(toDecode->fastFetchStopReason));
        }

        total_insts_to_decode += thread_insts;
        measureFrontendBubbles(thread_insts, tid);
        updateStallReasons(thread_insts, tid);

        // MLP block: count instructions sent after LL load
        if (smtMlpFetchBlockPolicy == SMTMLPFetchBlockPolicy::MlpAwarePolicy &&
            isBlockPolicy() && mlpAwareMode[tid]) {
            // Count instructions sent to decode this cycle
            // Check if any were sent after the LL load
            int instsAfterLL = 0;
            for (int i = 0; i < thread_insts; i++) {
                const auto &inst = toDecode->insts[toDecode->size - thread_insts + i];
                if (inst->seqNum >= mlpLongLatencyLoadSeqNum[tid]) {
                    instsAfterLL++;
                }
            }
            mlpRemainingInsts[tid] -= instsAfterLL;
            if (mlpRemainingInsts[tid] <= 0) {
                assert(toDecode->size >= 1);
                mlpLongLatencyLoadSeqNum[tid] = toDecode->insts[toDecode->size-1]->seqNum;
            }
            DPRINTF(Fetch,
                "[tid:%i] MLP-block: sent %d insts after LL, remaining=%d\n",
                tid, instsAfterLL, mlpRemainingInsts[tid]);
        }
    }

    // Per-thread fetch stall reasons are published inside the supply loop
    // above via updateStallReasons(thread_insts, tid). Threads that were not
    // selected still need their stall reason published; initializeTickState
    // reset them all to NoStall, so fix up here. Blocked threads get their
    // own block reason; runnable-but-unselected threads (lost pre-dispatch
    // arbitration with smtNumPreDispatchThreads < numThreads) get
    // OtherFragStall so IEW does not count them as non-stalled.
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        bool selected = false;
        for (const ThreadID st : selected_tids) {
            if (st == tid) { selected = true; break; }
        }
        if (!selected) {
            if (stallSig->blockFetch[tid]) {
                setAllFetchStalls(tid, stallSig->fetchBlockReason[tid]);
            } else if (!fetchQueue[tid].empty()) {
                setAllFetchStalls(tid, StallReason::OtherFragStall);
            }
        }
    }

    // total_insts_to_decode is kept only for the aggregate stats sample below.
    fetchStats.decodeThreadsPerCycle.sample(selected_tids.size());
    fetchStats.instsSentToDecodePerCycle.sample(total_insts_to_decode);

    // If there was activity this cycle, inform the CPU of it
    if (wroteToTimeBuffer) {
        DPRINTF(Activity, "Activity this cycle.\n");
        cpu->activityThisCycle();
    }
}

void
Fetch::updateStallReasons(unsigned insts_to_decode, ThreadID tid)
{
    // Per-thread: publish toDecode->fetchStallReason[tid] for this thread
    // only, so decode can read each thread's fetch lane reasons
    // independently instead of from a shared aggregate vector.
    if (stallSig->blockFetch[tid]) {
        setAllFetchStalls(tid, stallSig->fetchBlockReason[tid]);
        return;
    } else if (insts_to_decode == 0) {
        // fetch stalled: keep the thread-specific reason set during fetch
        // (e.g. IcacheStall/ITlbStall), or mark OtherFetchStall.
        if (stallReason[tid].empty() ||
            stallReason[tid][0] == StallReason::NoStall) {
            setAllFetchStalls(tid, StallReason::OtherFetchStall);
        } else {
            setAllFetchStalls(tid, stallReason[tid][0]);
        }
        return;
    }
    // fetch partially stalled or no stall: per-lane NoStall/FetchFragStall.
    auto &scratch = stallReason[tid];
    scratch.assign(decodeWidth, StallReason::NoStall);
    for (int i = insts_to_decode; i < decodeWidth; i++)
        scratch[i] = StallReason::FetchFragStall;
    toDecode->fetchStallReason[tid] = scratch;
}

void
Fetch::measureFrontendBubbles(unsigned insts_to_decode, ThreadID tid)
{
    // Intel TopDown method for measuring frontend bubbles
    // Count unutilized issue slots when backend is not stalled (decode not stalled)
    // For N-wide machine, if frontend supplies 0 instructions:
    // - fetchBubbles += N (count total empty slots)
    // - fetchBubbles_max += 1 (count occurrence of all slots being empty)
    if (!stallSig->blockFetch[tid] && !fromCommit->commitInfo[tid].robSquashing) {
        // backend not stalled
        int unused_slots = decodeWidth - insts_to_decode;
        if (unused_slots > 0) {
            // has empty slots
            fetchStats.fetchBubbles += unused_slots; // add number of empty slots
            if (unused_slots == decodeWidth) {
                // all slots empty, insts_to_decode == 0
                fetchStats.fetchBubbles_max++; // count max bubble occurrence
            }
        }
    }

    if (stallSig->blockFetch[tid]) {
        fetchStats.decodeStalls++;
        //fetchStats.smtdecodeStalls[tid]++;
    }
}

bool
Fetch::checkSignalsAndUpdate(ThreadID tid)
{
    // Check squash signals from commit.
    bool commitSquashed = handleCommitSignals(tid);

    if (commitSquashed) {
        return true;
    }

    if (handleDecodeSquash(tid)) {
        return true;
    }

    if (fetchStatus[tid] == Blocked ||
        fetchStatus[tid] == Squashing) {
        // Switch status to running if fetch isn't being told to block or
        // squash this cycle.
        DPRINTF(Fetch, "[tid:%i] Done squashing, switching to running.\n",
                tid);

        setThreadStatus(tid, Running);

        return true;
    }

    // Handle WaitingCache state: check if cache request is complete
    if (fetchStatus[tid] == WaitingCache &&
        threads[tid].cacheReq.getOverallStatus() == AccessComplete) {
        // Cache access completed, transition to Running
        setThreadStatus(tid, Running);
        return true;
    }

    // If we've reached this point, we have not gotten any signals that
    // cause fetch to change its status.  Fetch remains the same as before.
    return false;
}



bool
Fetch::isBlockPolicy() const
{
    return smtFetchBlockPolicy == SMTFetchBlockPolicy::BlockThrottlePolicy ||
           smtFetchBlockPolicy == SMTFetchBlockPolicy::BlockStallPolicy;
}

bool
Fetch::isFlushPolicy() const
{
    return smtFetchBlockPolicy == SMTFetchBlockPolicy::FlushFromLoadPolicy ||
           smtFetchBlockPolicy == SMTFetchBlockPolicy::FlushFromUsePolicy;
}

DynInstPtr
Fetch::findFirstUse(const DynInstPtr &loadInst, ThreadID tid)
{
    if (loadInst->numDestRegs() == 0) return nullptr;

    std::vector<RegIndex> destPhysRegs;
    for (int d = 0; d < loadInst->numDestRegs(); d++) {
        PhysRegIdPtr r = loadInst->renamedDestIdx(d);
        if (r) destPhysRegs.push_back(r->flatIndex());
    }
    if (destPhysRegs.empty()) return nullptr;

    auto& instList = iewStage->getRobInstList(tid);
    bool foundLoad = false;
    DynInstPtr lastNonControl = loadInst;  // fallback: load itself
    for (auto it = instList.begin(); it != instList.end(); ++it) {
        if (!foundLoad) {
            if ((*it)->seqNum == loadInst->seqNum) foundLoad = true;
            continue;
        }
        const auto &candidate = *it;
        if (!candidate->isControl()) {
            lastNonControl = candidate;
        }
        for (int s = 0; s < candidate->numSrcRegs(); s++) {
            PhysRegIdPtr srcReg = candidate->renamedSrcIdx(s);
            if (srcReg) {
                RegIndex srcFlat = srcReg->flatIndex();
                for (RegIndex destFlat : destPhysRegs) {
                    if (srcFlat == destFlat) {
                        DPRINTF(Fetch, "[tid:%i] FlushFromUse: first use PC=%#x "
                                "[sn:%llu] reads phys reg %u from load [sn:%llu]\n",
                                tid, candidate->pcState().instAddr(),
                                candidate->seqNum, srcFlat, loadInst->seqNum);
                        // Avoid selecting a control instruction as squash boundary
                        // to prevent predictor state corruption at commit.
                        if (candidate->isControl()) {
                            DPRINTF(Fetch, "[tid:%i] FlushFromUse: first use is control, "
                                    "falling back to last non-control before it\n", tid);
                        }
                        assert(foundLoad);
                        return lastNonControl;
                    }
                }
            }
        }
    }
    DPRINTF(Fetch, "[tid:%i] FlushFromUse: no consumer found for load [sn:%llu], "
            "no consumer, will squash from ROB tail\n", tid, loadInst->seqNum);
    assert(foundLoad);
    return nullptr;
}

void
Fetch::flushFromInitiateFlush(const DynInstPtr &loadInst, ThreadID tid, bool fromUse, bool isMlp)
{
    DynInstPtr squashFromInst = nullptr;
    bool includeSquashInst = true;

    if (!fromUse) {
        // FlushFromLoad: squash all instructions after the load (including pipeline in-flight)
        squashFromInst = loadInst;
        includeSquashInst = false;  // do not include the load itself
        DPRINTF(Fetch, "[tid:%i] FlushFromLoad: load PC=%#x [sn:%llu], "
                "squash all after load\n",
                tid, loadInst->pcState().instAddr(), loadInst->seqNum);
    } else {
        // FlushFromUse: try to find first consumer and flush from there
        squashFromInst = findFirstUse(loadInst, tid);
        if (squashFromInst) {
            if (squashFromInst == loadInst) {
                squashFromInst = loadInst;
                includeSquashInst = false;  // do not include the load itself
                DPRINTF(Fetch, "[tid:%i] FlushFromUse: load PC=%#x [sn:%llu], "
                        "squash all after load\n",
                        tid, loadInst->pcState().instAddr(), loadInst->seqNum);
            } else {
                includeSquashInst = true;
                DPRINTF(Fetch, "[tid:%i] FlushFromUse: load PC=%#x [sn:%llu], "
                        "squash from first-use PC=%#x [sn:%llu]\n",
                        tid, loadInst->pcState().instAddr(), loadInst->seqNum,
                        squashFromInst->pcState().instAddr(), squashFromInst->seqNum);
            }
            fetchStats.flushFromFirstUseFound++;
        } else {
            // Find the last non-control instruction in ROB (after load)
            // to avoid predictor state corruption when preserving a branch.
            DynInstPtr safeTail = nullptr;
            auto& instList2 = iewStage->getRobInstList(tid);
            for (auto it = instList2.rbegin(); it != instList2.rend(); ++it) {
                if ((*it)->seqNum <= loadInst->seqNum) break;
                if (!(*it)->isControl()) {
                    safeTail = *it;
                    break;
                }
            }
            if (!safeTail) {
                // All instructions after load are control, or ROB only has load
                squashFromInst = loadInst;
                includeSquashInst = false;
                DPRINTF(Fetch, "[tid:%i] FlushFromUse: no consumer, no non-control "
                        "inst after load, fallback squash from load [sn:%llu]\n",
                        tid, loadInst->seqNum);
            } else {
                squashFromInst = safeTail;
                includeSquashInst = false;
                DPRINTF(Fetch, "[tid:%i] FlushFromUse: no consumer, "
                        "squash from non-control [sn:%llu] next (preserve ROB)\n",
                        tid, safeTail->seqNum);
            }
            fetchStats.flushFromFirstUseNoConsumer++;
        }
    }

    if (isMlp) {
        mlpFlushFromInitiated[tid] = true;
    } else {
        flushFromInitiated[tid] = true;
    }

    fetchStats.flushForFlushPolicy[tid]++;

    iewStage->squashDueToLongLatencyLoad(loadInst, squashFromInst, tid,
                                          includeSquashInst);
}

void
Fetch::fusionInstUpdate(ThreadID tid, InstSeqNum seqNum0, InstSeqNum seqNum1)
{
    if (seqNum1 == mlpLongLatencyLoadSeqNum[tid]) {
        mlpLongLatencyLoadSeqNum[tid] = seqNum0;
        DPRINTF(Fetch, "[tid:%d] updates mlpLongLatencyLoadSeqNum from [sn:%d] to [sn:%d] "
                "for fusion\n", tid, seqNum1, seqNum0);
    }
}

void
Fetch::consumeLoadFeedback()
{
    assert(mlpPredictor);
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        // Commit feedback: load completion (miss-pattern table) and LLSR push
        // (MLP distance table). Both ride the commit wire (commitToFetchDelay).
        auto &commitInfo = fromCommit->commitInfo[tid];
        fetchStats.loadFeedbackDist.sample(commitInfo.loadFeedback.size());
        for (const auto &fb : commitInfo.loadFeedback) {
            auto &pred = mlpPredictor->getPredictor(tid);
            auto result = pred.updateOnLoadComplete(
                fb.loadPC, fb.actualLongLatency,
                fb.predictedLongLatency, fb.predictedDistance);
            fetchStats.mlpLongLatencyPred[result]++;
        }
        commitInfo.loadFeedback.clear();
        fetchStats.llsrPushDist.sample(commitInfo.llsrPush.size());
        for (const auto &entry : commitInfo.llsrPush) {
            auto &pred = mlpPredictor->getPredictor(tid);
            int64_t result = pred.pushLLSR(
                entry.isLongLatencyLoad, entry.pc,
                entry.predictedDistance, entry.predictionValid,
                entry.isFusionPlaceholder);
            // Compare the dynamic snapshot; INT64_MAX means no scored sample.
            if (result != INT64_MAX) {
                if (result < 0) {
                    fetchStats.mlpDistancePred[2]++;
                } else {
                    if (result >= 32) {
                        fetchStats.mlpDistancePred[1]++;
                    } else {
                        fetchStats.mlpDistancePred[0]++;
                    }
                    fetchStats.mlpDistanceOverPredDist.sample(result);
                }
            }
        }
        commitInfo.llsrPush.clear();
    }
}

bool
Fetch::isLongLatency(StallReason lqReason)
{
    return (lqReason == StallReason::LoadL2Bound ||
            lqReason == StallReason::LoadL3Bound ||
            lqReason == StallReason::LoadMemBound);
}

void
Fetch::checkLongLatencyLoads()
{
    // just for stats
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        StallReason lqReason = iewStage->ldstQueue.lqEmpty(tid)
            ? StallReason::NoStall
            : iewStage->checkLsqStall(tid, true);
        InstSeqNum newLoadHead = iewStage->ldstQueue.getLoadHeadSeqNum(tid);

        if (newLoadHead == lastLoadHeadSeqNumForStats[tid]) {
            if (lqReason == lqReasonForStats[tid]) {
                ;
            } else {
                fetchStats.loadStallReasonHoldCycle[lqReasonForStats[tid]]
                    .sample(longLatencyStallReasonCyclesForStats[tid]);
                fetchStats.loadStallReasonRaiseCycle[lqReason]
                    .sample(longLatencyStallCyclesForStats[tid]);
                lqReasonForStats[tid] = lqReason;
                longLatencyStallReasonCyclesForStats[tid] = 0;
            }
        } else {
            fetchStats.loadStallReasonHoldCycle[lqReasonForStats[tid]]
                .sample(longLatencyStallReasonCyclesForStats[tid]);
            fetchStats.loadStallReasonRaiseCycle[lqReason]
                .sample(longLatencyStallCyclesForStats[tid]);
            lastLoadHeadSeqNumForStats[tid] = newLoadHead;
            lqReasonForStats[tid] = lqReason;
            longLatencyStallReasonCyclesForStats[tid] = 0;
            longLatencyStallCyclesForStats[tid] = 0;
        }
        longLatencyStallReasonCyclesForStats[tid]++;
        longLatencyStallCyclesForStats[tid]++;
    }

    if (smtFetchBlockPolicy == SMTFetchBlockPolicy::BaseLine) {
        return;
    }

    if (mlpPredictor) {
        // MLP prediction: get feedback for backend
        consumeLoadFeedback();
        // MLP prediction: query and record on DynInst
        for (ThreadID tid = 0; tid < numThreads; ++tid) {
            for (const auto &instruction : fetchQueue[tid]) {
                if (instruction->isLoad() && !instruction->mlpPredictionMade) {
                    auto &pred = mlpPredictor->getPredictor(tid);
                    Addr mlpPC = instruction->pcState().instAddr();
                    instruction->mlpLoadPC = mlpPC;
                    instruction->mlpLoadPCValid = true;
                    instruction->mlpPredictionMade = true;
                    instruction->mlpPredictedLongLatency = pred.predictLongLatency(mlpPC);
                    // Do not overwrite a distance already used to arm Block.
                    if (!instruction->mlpDistanceSnapshotLocked) {
                        instruction->mlpPredictedDistance = pred.predictMLPDistance(
                            mlpPC, &instruction->mlpDistanceValid);
                    }
                }
            }
        }
    }

    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        blockStateHoldCycles[tid]++;
        mlpBlockStateHoldCycles[tid]++;

        // ========== MLP-aware path ==========
        if (smtMlpFetchBlockPolicy == SMTMLPFetchBlockPolicy::MlpAwarePolicy) {
            assert(mlpPredictor);
            // =========== MlpBlockPolicy ==========
            if (isBlockPolicy()) {
                if (!mlpAwareMode[tid]) {
                    // Pre-scan fetchQueue for predicted long-latency loads
                    DynInstPtr predictedLongLatencyLoad = nullptr;
                    for (const auto &inst : fetchQueue[tid]) {
                        if (inst->mlpPredictionMade &&
                            inst->mlpPredictedLongLatency &&
                            inst->seqNum > mlpLongLatencyLoadSeqNum[tid]) {
                            predictedLongLatencyLoad = inst;
                            break;
                        }
                    }
                    // MlpBlockPolicy: Track instructions sent after LL load
                    if (predictedLongLatencyLoad) {
                        // First time seeing this LL load
                        predictedLongLatencyLoad->mlpDistanceSnapshotLocked = true;
                        mlpAwareMode[tid] = true;
                        mlpRemainingInsts[tid] =
                            predictedLongLatencyLoad->mlpPredictedDistance + 1;
                        assert(mlpRemainingInsts[tid] >= 1);
                        mlpLongLatencyLoadSeqNum[tid] = predictedLongLatencyLoad->seqNum;
                        fetchStats.mlpPolicyContribute[(int)(mlpRemainingInsts[tid] > 1)]++;
                        DPRINTF(Fetch,
                            "[tid:%i] MLP-block ON: load [sn:%llu] "
                            "PC=%#x dist=%u\n",
                            tid, predictedLongLatencyLoad->seqNum,
                            predictedLongLatencyLoad->pcState().instAddr(),
                            mlpRemainingInsts[tid]);
                    }
                }

                if (mlpAwareMode[tid] &&
                    ((fromCommit->commitInfo[tid].squash &&
                    fromCommit->commitInfo[tid].doneSeqNum < mlpLongLatencyLoadSeqNum[tid]) ||
                    (fromDecode->decodeInfo[tid].squash &&
                    fromDecode->decodeInfo[tid].doneSeqNum < mlpLongLatencyLoadSeqNum[tid]) ||
                    (fromCommit->commitInfo[tid].doneSeqNum >= mlpLongLatencyLoadSeqNum[tid] &&
                    fromCommit->commitInfo[tid].doneSeqNum != 0))) {
                    // when mlp-inst is commited or squashed, release throttle
                    if (mlpThreadFetchThrottled[tid]){
                        mlpThreadFetchThrottled[tid] = false;
                        fetchStats.mlpFetchBlockHoldCycle[1].sample(mlpBlockStateHoldCycles[tid]);
                        mlpBlockStateHoldCycles[tid] = 0;
                        mlpAwareMode[tid] = false;
                        DPRINTF(Fetch, "[tid:%i] MLP-block: [sn:%d] commited, block Done\n",
                                        tid, mlpLongLatencyLoadSeqNum[tid]);
                    } else {
                        // when mlp-inst is commited or squashed while
                        // mlpRemainingInsts[tid] <= 0 firstly (!mlpThreadFetchThrottled[tid]),
                        // no need to block
                        mlpThreadFetchThrottled[tid] = false;
                        mlpAwareMode[tid] = false;
                        DPRINTF(Fetch, "[tid:%i] MLP-block: [sn:%d] is commited/squashed before try to triggered "
                                        "block, so no need to block\n", tid, mlpLongLatencyLoadSeqNum[tid]);
                    }
                } else if (mlpAwareMode[tid] && !mlpThreadFetchThrottled[tid] &&
                           mlpRemainingInsts[tid] <= 0) {
                    // when mlpRemainingInsts[tid] <= 0 firstly (!mlpThreadFetchThrottled[tid]), set throttle
                    mlpThreadFetchThrottled[tid] = true;
                    fetchStats.mlpFetchBlockHoldCycle[0].sample(mlpBlockStateHoldCycles[tid]);
                    mlpBlockStateHoldCycles[tid] = 0;
                    DPRINTF(Fetch, "[tid:%i] MLP-block: [sn:%d] has been send to decode, "
                                   "triggered block\n", tid, mlpLongLatencyLoadSeqNum[tid]);
                }
            }

            // =========== MlpFlushPolicy ==========
            if (isFlushPolicy()) {
                // Check LQ head
                InstSeqNum curLoadHead =
                    iewStage->ldstQueue.getLoadHeadSeqNum(tid);
                DynInstPtr loadInst =
                    iewStage->findRobInst(tid, curLoadHead);

                if (loadInst && loadInst->mlpPredictionMade &&
                    loadInst->mlpPredictedLongLatency &&
                    !mlpThreadFetchThrottled[tid]) {

                    uint32_t mlpDist =
                        loadInst->mlpPredictedDistance;
                    // Traverse ROB from loadInst, find flushFromInst
                    DynInstPtr flushFromInst = loadInst;
                    // Get ROB iterator starting from loadInst
                    auto &robList = iewStage->getRobInstList(tid);
                    auto it = std::find_if(robList.begin(), robList.end(),
                        [loadInst](const DynInstPtr &inst) {
                            return inst == loadInst;
                        });
                    if (it != robList.end()) {
                        ++it;
                        // LLSR distances start at the fusion's first slot and
                        // count pre-fusion instructions. Skipping a fused source
                        // also crosses its own placeholder at distance one.
                        // Keep each later fusion whole if the boundary falls
                        // inside it; its second slot is the conservative endpoint
                        // used by LLSR. This does not change the first-slot window
                        // approximation or reconstruct component-specific PCs.
                        // Use a wider counter so crossing a pair cannot wrap a
                        // maximum uint32_t prediction back to zero.
                        for (uint64_t instCount = 0;
                             instCount < mlpDist && it != robList.end(); ++it) {
                            // Track last non-control instruction, but count all
                            // entries, including controls, in the distance.
                            if (!(*it)->isControl()) {
                                flushFromInst = *it;
                            }
                            instCount += (*it)->isFusion() ? 2 : 1;
                        }
                    }
                    if (it == robList.end()) {
                        // nothing need to do
                    } else {
                        // flush
                        mlpThreadFetchThrottled[tid] = true;
                        mlpAwareMode[tid] = true;
                        fetchStats.mlpPolicyContribute[(int)(flushFromInst != loadInst)]++;
                        mlpLongLatencyLoadSeqNum[tid] = flushFromInst->seqNum;
                        fetchStats.mlpFetchBlockHoldCycle[0].sample(mlpBlockStateHoldCycles[tid]);
                        mlpBlockStateHoldCycles[tid] = 0;
                        DPRINTF(Fetch, "[tid:%i] MLP-flush: Long-latency load [sn:%d] detected: "
                                       "MLP-dist:%d, flush after [sn:%d]",
                                       tid, curLoadHead, mlpDist, mlpLongLatencyLoadSeqNum[tid]);
                    }
                }
                // when mlpLongLatencyLoadSeqNum[i] leave rob, release throttle
                if (mlpThreadFetchThrottled[tid] &&
                    !(iewStage->findRobInst(tid, mlpLongLatencyLoadSeqNum[tid]))) {
                    mlpThreadFetchThrottled[tid] = false;
                    mlpAwareMode[tid] = false;
                    mlpFlushFromInitiated[tid] = false;
                    fetchStats.mlpFetchBlockHoldCycle[1].sample(mlpBlockStateHoldCycles[tid]);
                    mlpBlockStateHoldCycles[tid] = 0;
                    DPRINTF(Fetch, "[tid:%i] MLP-flush: Long-latency load with MLP "
                                   "to [sn:%d] Done\n", tid, mlpLongLatencyLoadSeqNum[tid]);

                }
            }
        }

        // ========== Base/MlpDetect Block/Flush Polciy ==========
        if (1) {
            StallReason lqReason = iewStage->ldstQueue.lqEmpty(tid)
                ? StallReason::NoStall
                : iewStage->checkLsqStall(tid, true);
            if (isLongLatency(lqReason)) {
                InstSeqNum newLoadHead = iewStage->ldstQueue.getLoadHeadSeqNum(tid);
                if (newLoadHead == lastLoadHeadSeqNum[tid]) {
                    if (!threadFetchThrottled[tid] &&
                        longLatencyStallCycles[tid] >= longLatencyThreshold) {
                        threadFetchThrottled[tid] = true;
                        fetchStats.fetchBlockHoldCycle[0].sample(blockStateHoldCycles[tid]);
                        blockStateHoldCycles[tid] = 0;
                        DPRINTF(Fetch, "[tid:%i] Long-latency load detected: "
                            "LQ head stalled for %llu cycles (reason=%d)\n",
                            tid, longLatencyStallCycles[tid], (int)lqReason);
                    }
                    longLatencyStallCycles[tid]++;
                } else {
                    if (threadFetchThrottled[tid]) {
                        threadFetchThrottled[tid] = false;
                        flushFromInitiated[tid] = false;
                        fetchStats.fetchBlockHoldCycle[1].sample(blockStateHoldCycles[tid]);
                        blockStateHoldCycles[tid] = 0;
                        DPRINTF(Fetch, "[tid:%i] Long-latency load Done\n", tid);
                    }
                    longLatencyStallCycles[tid] = 0;
                    lastLoadHeadSeqNum[tid] = newLoadHead;
                }
            } else {
                if (threadFetchThrottled[tid]) {
                    threadFetchThrottled[tid] = false;
                    flushFromInitiated[tid] = false;
                    fetchStats.fetchBlockHoldCycle[1].sample(blockStateHoldCycles[tid]);
                    blockStateHoldCycles[tid] = 0;
                    DPRINTF(Fetch, "[tid:%i] Long-latency load Done\n", tid);
                }
                longLatencyStallCycles[tid] = 0;
                lastLoadHeadSeqNum[tid] = UINT64_MAX;
            }
        }
    }

    // blockState stats
    int blockState = 0;
    int mlpBlockState = 0;
    int mlpActiveState = 0;
    for (ThreadID tid = numThreads - 1; tid >= 0; tid--) {
        blockState = (blockState << 1) + (int)(threadFetchThrottled[tid]);
        mlpBlockState = (mlpBlockState << 1) + (int)(mlpThreadFetchThrottled[tid]);
        mlpActiveState = (mlpActiveState << 1) + (int)(mlpAwareMode[tid]);
    }
    fetchStats.fetchBlockState[blockState]++;
    fetchStats.mlpFetchBlockState[mlpBlockState]++;
    fetchStats.mlpAwarePolicyActive[mlpActiveState]++;
}

void
Fetch::handleIEWSignals()
{
    // Both consumers use the IEW notification, but own independent state.
    if (!isBTBPred()) {
        return;
    }

    updateEarlyRedirectHints();
    processResolveUpdates();
}

void
Fetch::updateEarlyRedirectHints()
{
    if (numThreads <= 1) {
        return;
    }

    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        if (fromIEW->iewInfo[tid].redirectPending) {
            redirectPending[tid] = true;
            redirectPendingCycles[tid] = redirectPendingHoldCycles;
            dbpbtb->setRedirectPending(tid, true);
        }
    }
}

void
Fetch::processResolveUpdates()
{
    const bool had_pending_resolve = !resolveQueue.empty();
    uint8_t enqueueCount = 0;
    uint8_t enqueueSize = 0;

    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        const auto &iewInfo = fromIEW->iewInfo[tid];
        if (iewInfo.redirectPending) {
            // The early redirect reaches Fetch before the formal Commit
            // squash. Apply its cutoff independently of the SMT scheduling
            // hint, including for a single thread.
            squashResolveQueue(tid, iewInfo.redirectLastValidSeqNum);
        }
        for (const auto &resolved : iewInfo.resolvedCFIs) {
            if (!resolveSquashCutoff[tid] ||
                resolved.seqNum <= *resolveSquashCutoff[tid]) {
                enqueueSize++;
            } else {
                fetchStats.resolveSquashedEvents++;
                DPRINTF(Fetch,
                        "[tid:%i] Dropping resolved branch seq=%llu PC=%#lx "
                        "past squash cutoff=%llu\n",
                        tid, resolved.seqNum, resolved.branch.pc,
                        *resolveSquashCutoff[tid]);
            }
        }
    }

    if (resolveQueueSize && resolveQueue.size() > resolveQueueSize - 4) {
        fetchStats.resolveQueueFullEvents++;
        fetchStats.resolveEnqueueFailEvent += enqueueSize;
    } else {
        for (ThreadID tid = 0; tid < numThreads; ++tid) {
            const auto &iewInfo = fromIEW->iewInfo[tid];
            auto &incoming = iewInfo.resolvedCFIs;
            for (const auto &resolved : incoming) {
                panic_if(resolved.tid != tid,
                         "Resolve event arrived on the wrong thread wire");
                if (resolveSquashCutoff[tid] &&
                    resolved.seqNum > *resolveSquashCutoff[tid]) {
                    continue;
                }
                bool merged = false;
                for (auto &queued : resolveQueue) {
                    if (queued.tid == tid &&
                        queued.ftqId == resolved.ftqId) {
                        queued.events.push_back(resolved);
                        merged = true;
                        break;
                    }
                }

                if (merged) {
                    continue;
                }

                ResolveQueueEntry new_entry;
                new_entry.tid = tid;
                new_entry.ftqId = resolved.ftqId;
                new_entry.events.push_back(resolved);
                resolveQueue.push_back(std::move(new_entry));
                enqueueCount++;
            }
        }
        fetchStats.resolveEnqueueCount.sample(enqueueCount);
    }

    fetchStats.resolveQueueOccupancy.sample(resolveQueue.size());

    // Process only entries that were already queued before this cycle.
    if (had_pending_resolve && !resolveQueue.empty()) {
        auto &entry = resolveQueue.front();
        ThreadID tid = entry.tid;
        bool success = dbpbtb->resolveUpdate(entry.events);
        if (success) {
            dbpbtb->notifyResolveSuccess(tid);
            fetchStats.resolveDequeueEventCount += entry.events.size();
            resolveQueue.pop_front();
            fetchStats.resolveDequeueCount++;
        } else {
            dbpbtb->notifyResolveFailure(tid);
        }
    }
}

void
Fetch::squashResolveQueue(ThreadID tid, InstSeqNum squashSeqNum)
{
    auto &cutoff = resolveSquashCutoff[tid];
    if (cutoff) {
        squashSeqNum = std::min(squashSeqNum, *cutoff);
    }
    cutoff = squashSeqNum;
    DPRINTF(Fetch, "[tid:%i] Resolve queue squash cutoff=%llu\n",
            tid, squashSeqNum);
    for (auto entry = resolveQueue.begin(); entry != resolveQueue.end();) {
        if (entry->tid != tid) {
            ++entry;
            continue;
        }

        const auto oldSize = entry->events.size();
        entry->events.erase(
            std::remove_if(
                entry->events.begin(), entry->events.end(),
                [squashSeqNum](const auto &event) {
                    return event.seqNum > squashSeqNum;
                }),
            entry->events.end());
        fetchStats.resolveSquashedEvents += oldSize - entry->events.size();

        if (entry->events.empty()) {
            entry = resolveQueue.erase(entry);
        } else {
            ++entry;
        }
    }
}

void
Fetch::clearResolveQueue(ThreadID tid)
{
    for (auto entry = resolveQueue.begin(); entry != resolveQueue.end();) {
        if (entry->tid != tid) {
            ++entry;
            continue;
        }

        entry = resolveQueue.erase(entry);
    }
}

bool
Fetch::handleCommitSignals(ThreadID tid)
{
    const auto &commit_info = fromCommit->commitInfo[tid];
    // A commit-time MDP violation can squash after older blocks retire in
    // this cycle. Consume those outcomes before recovering the younger FTQ.
    if (commit_info.doneFtqId) {
        DPRINTF(DecoupleBP, "Commit stream Id: %lu\n",
                commit_info.doneFtqId);
        assert(dbpbtb);
        dbpbtb->commit(
            commit_info.doneFtqId, tid,
            commit_info.committedFetchBlocks);
    }
    if (!commit_info.squash) {
        return false;
    }

    const bool is_fast_fetch_recovery =
        commit_info.squashCause == SquashCause::BranchMispredict ||
        commit_info.squashCause == SquashCause::MemOrderViolation ||
        commit_info.squashCause == SquashCause::ValuePrediction ||
        commit_info.squashCause == SquashCause::LongLatencyFlush;

    DPRINTF(FastFetch,
            "recovery tid=%u cause=%u seq=%llu pc=%#lx start=%u\n",
            tid, static_cast<unsigned>(commit_info.squashCause),
            commit_info.doneSeqNum, commit_info.pc->instAddr(),
            enableFastFetch && is_fast_fetch_recovery &&
            !commit_info.isTrapSquash);

    // Check squash signals from commit.
    DPRINTF(Fetch,
            "[tid:%i] Squashing instructions due to squash "
            "from commit.\n",
            tid);

        InstSeqNum squash_seq = fromCommit->commitInfo[tid].doneSeqNum;
        DynInstPtr squash_inst = fromCommit->commitInfo[tid].squashInst;
        if (fromCommit->commitInfo[tid].isTrapSquash &&
            fromCommit->commitInfo[tid].traceTrapSkipInst) {
            squash_seq = fromCommit->commitInfo[tid].traceTrapSeqNum;
            squash_inst = nullptr;
            DPRINTF(Fetch,
                    "[tid:%i] Trap squash with trace ctrl-flow fault: rollback seq=%llu (skip head)\n",
                    tid, static_cast<unsigned long long>(squash_seq));
        }

    // In any case, squash.
    squash(*fromCommit->commitInfo[tid].pc, squash_seq,
           squash_inst, tid);

    localSquashVer[tid].update(
        fromCommit->commitInfo[tid].squashVersion.getVersion());
    DPRINTF(Fetch, "Updating squash version to %u\n",
            localSquashVer[tid].getVersion());

    auto mispred_inst = fromCommit->commitInfo[tid].mispredictInst;
    clearRedirectPending(tid);

    if (mispred_inst) {
        DPRINTF(Fetch, "Use mispred inst to redirect, treating as control squash\n");
        const auto corr_pc = fromCommit->commitInfo[tid].pc->as<RiscvISA::PCState>();
        assert(dbpbtb);
        dbpbtb->controlSquash(mispred_inst->getFtqId(), mispred_inst->pcState(),
                              corr_pc, mispred_inst, mispred_inst->staticInst,
                              mispred_inst->getInstBytes(), fromCommit->commitInfo[tid].branchTaken,
                              mispred_inst->seqNum, tid, mispred_inst->getLoopIteration(), true);
    } else if (fromCommit->commitInfo[tid].isTrapSquash) {
        DPRINTF(Fetch, "Treating as trap squash\n", tid);
        const auto trap_pc = fromCommit->commitInfo[tid].pc->as<RiscvISA::PCState>();
        assert(dbpbtb);
        dbpbtb->trapSquash(fromCommit->commitInfo[tid].squashedTargetId, fromCommit->commitInfo[tid].committedPC,
                           trap_pc, tid, fromCommit->commitInfo[tid].squashedLoopIter);
    } else {
        if (fromCommit->commitInfo[tid].pc && fromCommit->commitInfo[tid].squashedTargetId != 0) {
            DPRINTF(Fetch, "Squash with stream id and target id from IEW\n");
            const auto nc_pc = fromCommit->commitInfo[tid].pc->as<RiscvISA::PCState>();
            assert(dbpbtb);
            dbpbtb->nonControlSquash(
                fromCommit->commitInfo[tid].squashedTargetId, nc_pc,
                nc_pc.instAddr(), 0, tid,
                fromCommit->commitInfo[tid].squashedLoopIter);
        } else {
            DPRINTF(Fetch, "Dont squash dbq because no meaningful stream\n");
        }
    }

    if (is_fast_fetch_recovery && !commit_info.isTrapSquash) {
        startFastFetch(tid);
    }

    return true;
}

bool
Fetch::handleDecodeSquash(ThreadID tid)
{
    // Check squash signals from decode.
    if (fromDecode->decodeInfo[tid].squash) {
        DPRINTF(Fetch, "[tid:%i] Squashing instructions due to squash "
                "from decode.\n",tid);

        // This must not depend on fetchStatus: an overlapping older squash
        // can already have placed Fetch in Squashing while Decode supplies a
        // tighter wrong-path cutoff.
        squashResolveQueue(tid, fromDecode->decodeInfo[tid].doneSeqNum);
        auto mispred_inst = fromDecode->decodeInfo[tid].mispredictInst;
        clearRedirectPending(tid);
        if (fromDecode->decodeInfo[tid].branchMispredict) {
            assert(dbpbtb);
            const auto next_pc =
                fromDecode->decodeInfo[tid].nextPC->as<RiscvISA::PCState>();
            dbpbtb->controlSquash(
                mispred_inst->getFtqId(),
                mispred_inst->pcState(),
                next_pc,
                mispred_inst,
                mispred_inst->staticInst, mispred_inst->getInstBytes(),
                fromDecode->decodeInfo[tid].branchTaken,
                mispred_inst->seqNum, tid, mispred_inst->getLoopIteration(),
                false, false,
                isTraceMode() && mispred_inst->hasTraceBranchInfo());
        } else {
            warn("Unexpected non-control squash from decode.\n");
        }

        if (fetchStatus[tid] != Squashing) {

            DPRINTF(Fetch, "Squashing from decode with PC = %s\n",
                *fromDecode->decodeInfo[tid].nextPC);
            // Squash unless we're already squashing
            squashFromDecode(*fromDecode->decodeInfo[tid].nextPC,
                             fromDecode->decodeInfo[tid].squashInst,
                             fromDecode->decodeInfo[tid].doneSeqNum,
                             tid);

            return true;
        } else {
            // An older squash already owns Fetch's state machine, but Decode
            // still mutated the BPU FTQ cutoff and requires a new generation.
            squashIcachePrefetchHints(tid);
        }
    }

    return false;
}

DynInstPtr
Fetch::buildInst(ThreadID tid, StaticInstPtr staticInst,
        StaticInstPtr curMacroop, const PCStateBase &this_pc,
        const PCStateBase &next_pc, bool trace)
{
    // Get a sequence number.
    InstSeqNum seq = cpu->getAndIncrementInstSeq();

    DynInst::Arrays arrays;
    arrays.numSrcs = staticInst->numSrcRegs();
    arrays.numDests = staticInst->numDestRegs();

    // Create a new DynInst from the instruction fetched.
    DynInstPtr instruction = new (arrays) DynInst(
            arrays, staticInst, curMacroop, this_pc, next_pc, seq, cpu);

    instruction->setTid(tid);

    // Attribute each line's events to the first architectural instruction
    // using its bytes, including instructions that span both lines.
    if ((cpu->getTea() || cpu->getDip()) &&
        (!instruction->isMicroop() || instruction->isFirstMicroop())) {
        instruction->teaPsv = threads[tid].cacheReq.takeTeaEvents(
            instruction->getPC(), instruction->getInstBytes());
        if (pendingHalfword[tid])
            instruction->teaPsv |= pendingHalfword[tid]->teaPsv;
    }

    cpu->perfCCT->createMeta(instruction);
    cpu->perfCCT->updateInstPos(instruction->seqNum, PerfRecord::AtFetch);

    instruction->setThreadState(cpu->thread[tid]);

    DPRINTF(Fetch, "[tid:%i] Instruction PC %s created [sn:%lli].\n",
            tid, this_pc, seq);

    DPRINTF(Fetch, "[tid:%i] Instruction is: %s\n", tid,
            instruction->staticInst->disassemble(this_pc.instAddr()));

    DPRINTF(Fetch, "Is nop: %i, is move: %i\n", instruction->isNop(),
            instruction->isMov());
    assert(dbpbtb);
    const auto prediction = dbpbtb->ftqFetchBlock(tid);
    DPRINTF(DecoupleBP, "Set instruction %lu with fetch id %lu\n",
            instruction->seqNum, prediction.ftqId);
    instruction->setFtqId(prediction.ftqId);
    instruction->setFetchBlockRange(prediction.startPC, prediction.endPC);

#if TRACING_ON
    if (trace) {
        instruction->traceData =
            cpu->getTracer()->getInstRecord(curTick(), cpu->tcBase(tid),
                    instruction->staticInst, this_pc, curMacroop);
    }
#else
    instruction->traceData = NULL;
#endif

    // Add instruction to the CPU's list of instructions.
    instruction->setInstListIt(cpu->addInst(instruction));

    // Write the instruction to the first slot in the queue
    // that heads to decode.
    assert(numInst < fetchWidth);
    fetchQueue[tid].push_back(instruction);
    assert(fetchQueue[tid].size() <= fetchQueueSize);
    DPRINTF(Fetch, "[tid:%i] Fetch queue entry created (%i/%i).\n",
            tid, fetchQueue[tid].size(), fetchQueueSize);
    //toDecode->insts[toDecode->size++] = instruction;

    // Keep track of if we can take an interrupt at this boundary
    delayedCommit[tid] = instruction->isDelayedCommit();

    instruction->fallThruPC = this_pc.getFallThruPC();

    return instruction;
}

void
Fetch::clearFastFetchState(ThreadID tid)
{
    if (fastFetchPending[tid]) {
        DPRINTF(FastFetch,
                "clear tid=%u epoch=%llu\n", tid, fastFetchEpoch[tid]);
    }
    fastFetchPending[tid] = false;
    fastFetchEmptyEpoch[tid] = false;
    fastFetchBlockInsts[tid] = 0;
    fastFetchBlockValid[tid] = false;
    fastFetchBlockStopped[tid] = false;
}

void
Fetch::startFastFetch(ThreadID tid, bool on_empty)
{
    if (!on_empty) {
        clearFastFetchState(tid);
    }
    if (packetRoutingEnabled) {
        ++fastFetchEpoch[tid];
        panic_if(fastFetchEpoch[tid] == 0, "Fast fetch epoch overflow");
    }
    fastFetchPending[tid] = enableFastFetch;
    fastFetchEmptyEpoch[tid] = on_empty;
    if (on_empty) {
        DPRINTF(FastFetch,
                "start-empty tid=%u epoch=%llu block=%llu block_valid=%u "
                "block_insts=%u stopped=%u\n",
                tid, fastFetchEpoch[tid], fastFetchMaskBlockId[tid],
                fastFetchBlockValid[tid], fastFetchBlockInsts[tid],
                fastFetchBlockStopped[tid]);
    } else {
        DPRINTF(FastFetch, "start tid=%u enabled=%u bytes=%u epoch=%llu\n",
                tid, fastFetchPending[tid], fastFetchBytes, fastFetchEpoch[tid]);
    }
}

bool
Fetch::prepareFastFetchMask(const DynInstPtr &instruction)
{
    const ThreadID tid = instruction->threadNumber;
    if (!fastFetchPending[tid]) {
        return false;
    }
    if (!fastFetchBlockValid[tid] ||
        fastFetchMaskBlockId[tid] != instruction->getFtqId()) {
        fastFetchBlockValid[tid] = true;
        fastFetchMaskBlockId[tid] = instruction->getFtqId();
        fastFetchBlockInsts[tid] = 0;
        fastFetchBlockStopped[tid] = false;
    }
    const Addr start = instruction->pcState().instAddr();
    const Addr end = instruction->pcState().getFallThruPC();
    const Addr block_start = instruction->getFetchBlockStartPC();
    const Addr block_end = instruction->getFetchBlockEndPC();
    FastFetchStopReason reason = FastFetchStopReason::None;
    if (fastFetchBlockInsts[tid] >= decodeWidth) {
        reason = FastFetchStopReason::InstructionLimit;
    } else if (start < block_start || end > block_end ||
               end <= start || end - block_start > fastFetchBytes) {
        reason = FastFetchStopReason::ByteLimit;
    } else if (fastFetchBlockStopped[tid] || instruction->faulted() ||
               instruction->isVector() ||
               instruction->staticInst->isVectorConfig() ||
               (instruction->readPredTaken() &&
                (!instruction->isControl() || end - start == 4))) {
        reason = FastFetchStopReason::Safety;
    }
    if (reason != FastFetchStopReason::None) {
        fastFetchPending[tid] = false;
        toDecode->fastFetchStopReason = reason;
        return false;
    }
    ++fastFetchBlockInsts[tid];
    fastFetchBlockStopped[tid] =
        (instruction->isDirectCtrl() || instruction->isIndirectCtrl()) &&
        (!instruction->isCondCtrl() || instruction->readPredTaken());
    return true;
}

bool
Fetch::predecodePipelineEnabled(ThreadID tid) const
{
    return enablePredecode && numThreads == 1 && tid < numThreads &&
        !isTraceMode();
}

bool
Fetch::predecodeEnabled(ThreadID tid, const StaticInstPtr &staticInst,
                        const StaticInstPtr &curMacroop) const
{
    return predecodePipelineEnabled(tid) &&
        !curMacroop && staticInst && !staticInst->isMacroop() &&
        !staticInst->isVectorConfig();
}

void
Fetch::clearPredecodePipeline(ThreadID tid)
{
    for (auto *stage : {&predecodeStage0[tid], &predecodeStage1[tid]}) {
        for (unsigned index = 0; index < stage->size; ++index) {
            if (stage->entries[index].instruction)
                stage->entries[index].instruction->setPredecodePending(false);
        }
        stage->clear();
    }
}

bool
Fetch::processPredecodeStage(ThreadID tid)
{
    auto &stage = predecodeStage1[tid];
    for (unsigned i = 0; i < stage.size; ++i) {
        const DynInstPtr instruction = stage.entries[i].instruction;
        if (!instruction || instruction->isSquashed())
            continue;

        const auto fault = classifyPredecodeFault(
            instruction, instruction->staticInst);
        instruction->setPredecodeChecked();
        if (instruction->isFastFetchAccepted() || fault != PredecodeFault::None) {
            DPRINTF(FastFetch,
                    "predecode tid=%u seq=%llu pc=%#lx ftq=%llu fast=%u fault=%u\n",
                    tid, instruction->seqNum, instruction->pcState().instAddr(),
                    instruction->getFtqId(), instruction->isFastFetchAccepted(),
                    static_cast<unsigned>(fault));
        }
        if (instruction->isFastFetchAccepted()) {
            ++fetchStats.fastFetchPredecodeChecked;
        }
        DPRINTF(Fetch,
                "[tid:%i] Predecode checker at PC %#lx, seq=%llu, fault=%u\n",
                tid, instruction->pcState().instAddr(), instruction->seqNum,
                static_cast<unsigned>(fault));
        if (fault != PredecodeFault::None) {
            if (instruction->isFastFetchAccepted()) {
                ++fetchStats.fastFetchPredecodeRedirects;
            }
            handlePredecodeFault(tid, instruction, fault);
            return true;
        }
    }
    stage.clear();
    return false;
}

void
Fetch::advancePredecodePipeline()
{
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        if (!predecodePipelineEnabled(tid))
            continue;

        if (processPredecodeStage(tid))
            continue;

        predecodeStage1[tid] = std::move(predecodeStage0[tid]);
        predecodeStage0[tid].clear();
    }
}

Fetch::PredecodeFault
Fetch::classifyPredecodeFault(const DynInstPtr &instruction,
                              const StaticInstPtr &staticInst) const
{
    if (instruction->readPredTaken() && !staticInst->isControl())
        return PredecodeFault::NonCfiTaken;
    if (staticInst->isReturn() && !staticInst->isNonSpeculative() &&
        !instruction->readPredTaken())
        return PredecodeFault::ReturnNotTaken;
    if (staticInst->isDirectCtrl()) {
        if (!instruction->readPredTaken() && staticInst->isUncondCtrl())
            return PredecodeFault::DirectNotTaken;
        if (instruction->readPredTaken()) {
            const auto target = instruction->branchTarget();
            if (target->instAddr() !=
                instruction->readPredTarg().instAddr())
                return PredecodeFault::DirectTargetMismatch;
        }
    }
    return PredecodeFault::None;
}

void
Fetch::handlePredecodeFault(ThreadID tid, const DynInstPtr &instruction,
                            PredecodeFault fault)
{
    RiscvISA::PCState target = instruction->pcState().as<RiscvISA::PCState>();
    bool actuallyTaken = true;
    const char *faultName = "unknown";
    switch (fault) {
      case PredecodeFault::DirectNotTaken:
        faultName = "direct-not-taken";
        target = instruction->branchTarget()->as<RiscvISA::PCState>();
        break;
      case PredecodeFault::DirectTargetMismatch:
        faultName = "direct-target-mismatch";
        target = instruction->branchTarget()->as<RiscvISA::PCState>();
        break;
      case PredecodeFault::ReturnNotTaken:
        faultName = "return-not-taken";
        target.set(getPreservedReturnAddr(instruction));
        break;
      case PredecodeFault::NonCfiTaken:
        faultName = "taken-non-cfi";
        target.set(instruction->pcState().getFallThruPC());
        actuallyTaken = false;
        break;
      case PredecodeFault::None:
        return;
    }

    DPRINTF(Fetch,
            "[tid:%i] Predecode redirect (%s) at PC %#lx to %#lx, seq=%llu\n",
            tid, faultName, instruction->pcState().instAddr(),
            target.instAddr(), instruction->seqNum);
    DPRINTF(FastFetch,
            "redirect tid=%u seq=%llu pc=%#lx target=%#lx ftq=%llu "
            "fast=%u reason=%s\n",
            tid, instruction->seqNum, instruction->pcState().instAddr(),
            target.instAddr(), instruction->getFtqId(),
            instruction->isFastFetchAccepted(), faultName);

    instruction->setPredTaken(actuallyTaken);
    instruction->setPredTarg(target);
    assert(dbpbtb);
    if (fault == PredecodeFault::NonCfiTaken) {
        dbpbtb->nonControlSquash(
            instruction->getFtqId(), instruction->pcState(),
            target.instAddr(), instruction->seqNum, tid,
            instruction->getLoopIteration());
    } else {
        dbpbtb->controlSquash(
            instruction->getFtqId(), instruction->pcState(), target,
            instruction,
            instruction->staticInst, instruction->getInstBytes(),
            actuallyTaken, instruction->seqNum, tid,
            instruction->getLoopIteration(), false, true);
    }

    // The faulting instruction is already registered. Preserve older entries
    // that may still be waiting for Decode; squash only removes younger work.
    std::deque<DynInstPtr> preservedFetchEntries;
    for (const auto &queued : fetchQueue[tid]) {
        if (queued->seqNum <= instruction->seqNum)
            preservedFetchEntries.push_back(queued);
    }

    // Redirect Fetch and mark younger in-flight front-end instructions as
    // squashed. At this point they cannot have reached the ROB yet.
    doSquash(target, instruction, instruction->seqNum, tid);
    cpu->removeInstsUntil(instruction->seqNum, tid);
    fetchQueue[tid] = std::move(preservedFetchEntries);
    delayedCommit[tid] = !fetchQueue[tid].empty() &&
        fetchQueue[tid].back()->isDelayedCommit();
    ++fetchStats.predecodeRedirects;
}

bool
Fetch::checkDecoupledFrontend(ThreadID tid)
{
    assert(dbpbtb);
    if (!isTraceMode() && !dbpbtb->ftqHasFetching(tid)) {
        dbpbtb->addFtqNotValid();
        DPRINTF(Fetch, "Skip fetch when FSQ head is not available\n");
        setAllFetchStalls(tid, StallReason::FTQBubble);
        return false;
    }
    return true;
}

ThreadID
Fetch::getEligibleFetchTargetTid(
    const std::array<bool, MaxThreads> &excluded,
    bool record_redirect_skips)
{
    std::array<bool, MaxThreads> eligible;
    eligible.fill(true);
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        eligible[tid] = !redirectPending[tid] && !excluded[tid];
        if (fetchStatus[tid] == Idle || fetchStatus[tid] == Blocked ||
            fetchStatus[tid] == TrapPending ||
            fetchStatus[tid] == WaitingCache) {
            eligible[tid] = false;
        }
    }

    unsigned skipped = 0;
    // Use fetch-queue-aware scheduling: prioritize threads with fewer queue
    // entries.
    std::array<unsigned, MaxThreads> fetchQueueSizes;
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        fetchQueueSizes[tid] = fetchQueue[tid].size();
    }
    ThreadID tid = dbpbtb->getTargetTidByFetchQueueSize(
        eligible, record_redirect_skips ? &skipped : nullptr,
        fetchQueueSizes);
    if (record_redirect_skips && skipped) {
        fetchStats.redirectPendingFetchSkips += skipped;
        DPRINTF(Fetch, "Skipped %u FTQ heads while backend redirect is pending\n",
                skipped);
    }
    if (record_redirect_skips && tid == InvalidThreadID && skipped) {
        fetchStats.redirectPendingOnlyFetchCycles++;
    }
    return tid;
}

bool
Fetch::prepareFetchAddress(ThreadID tid, bool &status_change)
{
    DPRINTF(Fetch, "Attempting to fetch from [tid:%i]\n", tid);

    // The current PC - directly use the actual instruction address
    PCStateBase &this_pc = *threads[tid].fetchpc;

    // Handle status transitions and cache access
    if (threads[tid].cacheReq.getOverallStatus() == AccessComplete) {
        DPRINTF(Fetch, "[tid:%i] Icache miss is complete.\n", tid);
        setThreadStatus(tid, Running);
        setAllFetchStalls(tid, StallReason::NoStall);
        status_change = true;
        return true;
    } else if (canFetchInstructions(tid)) {
        // If the decoder needs bytes, keep this thread eligible for the
        // FTQ-to-I-cache request phase that follows instruction decoding.
        if (!macroop[tid] && !threads[tid].valid) {
            return true;
        } else if (checkInterrupt(this_pc.instAddr()) && !delayedCommit[tid]) {
            // Stall CPU if an interrupt is posted
            ++fetchStats.miscStallCycles;
            DPRINTF(Fetch, "[tid:%i] Fetch is stalled!\n", tid);
            return false;
        }
        return true;
    } else {
        if (fetchStatus[tid] == Idle) {
            ++fetchStats.idleCycles;
            ++fetchStats.smtidleCycles[tid];
            DPRINTF(Fetch, "[tid:%i] Fetch is idle!\n", tid);
        }
        // Status is Idle, so fetch should do nothing.
        return false;
    }
}

void
Fetch::fetch(bool &status_change)
{
    //////////////////////////////////////////
    // Start actual fetch
    //////////////////////////////////////////
    std::list<ThreadID>::iterator threadit = activeThreads->begin();
    std::list<ThreadID>::iterator end = activeThreads->end();
    while (threadit != end) {
        ThreadID tid = *threadit++;
        performInstructionFetch(tid);
    }

    std::array<bool, MaxThreads> attempted{};
    unsigned fetch_targets_started = 0;
    bool fetch_attempted = false;

    // This loop widens only FTQ-to-I-cache target selection. Instruction
    // decoding above still visits all active threads once, independent of
    // smtNumFetchTargetThreads. Charge each selected thread against the
    // target-width budget even if it cannot start a request, so width one
    // retains the baseline single-selection scheduling behavior.
    for (unsigned attempt = 0;
         attempt < numFetchTargetThreads &&
         fetch_targets_started < numFetchTargetThreads;
         ++attempt) {
        const ThreadID tid = getEligibleFetchTargetTid(
            attempted, attempt == 0);
        if (tid == InvalidThreadID) {
            break;
        }
        attempted[tid] = true;

        if (!checkDecoupledFrontend(tid)) {
            continue;
        }
        if (!prepareFetchAddress(tid, status_change)) {
            fetchStats.fetchTargetThreadNotReady++;
            continue;
        }

        fetch_attempted = true;
        if (!sendNextCacheRequest(tid, *threads[tid].fetchpc)) {
            fetchStats.fetchTargetRequestBlocked++;
            continue;
        }

        fetch_targets_started++;
        fetchStats.fetchTargetsStartedByThread[tid]++;
    }

    if (fetch_attempted) {
        ++fetchStats.cycles;
    }
    fetchStats.fetchTargetsStartedPerCycle.sample(fetch_targets_started);
}

StallReason
Fetch::checkMemoryNeeds(ThreadID tid, PCStateBase &this_pc,
                        const StaticInstPtr &curMacroop)
{
    // If we are in the middle of a macro-op, the decoder does not need
    // more memory bytes. It will continue processing the existing instruction.
    if (curMacroop) {
        return StallReason::NoStall;
    }

    // Trace 按需消费：在 decode 前逐条供给解码器。
    if (isTraceMode()) {
        assert(traceFetch);
        return traceFetch->checkMemoryNeeds(tid, this_pc);
    }

    const Addr pc = this_pc.instAddr();
    auto *dec = decoder[tid];
    auto *input = dec->moreBytesPtr();
    const auto &buffer = threads[tid];
    if (const auto &half = pendingHalfword[tid]) {
        assert(pc == half->pc);
        const auto stall = ensureInstructionBytes(tid, half->nextPC(), 2, 4);
        if (stall != StallReason::NoStall)
            return stall;

        assert(buffer.startPC == half->nextPC());
        const auto bytes = half->join(buffer.data.get());
        std::memcpy(input, bytes.data(), bytes.size());
        dec->moreBytes(this_pc, pc);
        if (pc / RiscvISA::PageBytes == half->nextPC() / RiscvISA::PageBytes)
            ++fetchStats.splitLineJoins;
        else
            ++fetchStats.splitPageJoins;
        return StallReason::NoStall;
    }

    auto stall = ensureInstructionBytes(tid, pc, 2, 0);
    if (stall != StallReason::NoStall)
        return stall;

    const auto *bytes = buffer.data.get() + (pc - buffer.startPC);
    const unsigned size = riscvInstructionBytes(*bytes);
    if (size == 4) {
        if (pc - buffer.startPC + 2 == buffer.validBytes &&
            saveFetchHalfword(tid, pc, bytes)) {
            return StallReason::IcacheStall;
        }
        stall = ensureInstructionBytes(tid, pc, size, size);
        if (stall != StallReason::NoStall)
            return stall;
    }

    std::memset(input, 0, 4);
    std::memcpy(input, bytes, size);
    dec->moreBytes(this_pc, pc);
    return StallReason::NoStall;
}

bool
Fetch::saveFetchHalfword(ThreadID tid, Addr pc, const uint8_t *bytes)
{
    auto &buffer = threads[tid];
    const auto prediction = dbpbtb->ftqFetchBlock(tid);
    if (!canStitchFetchHalfword(pc, prediction.taken, prediction.endPC) ||
        buffer.cacheReq.getOverallStatus() != AccessComplete ||
        !dbpbtb->canFetchAcrossTargets(tid)) {
        return false;
    }

    PendingFetchHalfword half{
        pc, prediction.ftqId, {bytes[0], bytes[1]}, 0};
    if (dbpbtb->ftqHasNext(tid)) {
        const auto successor = dbpbtb->ftqFetchBlock(tid, 1);
        if (!half.matches(prediction.ftqId, successor.ftqId,
                          successor.startPC))
            return false;
    }

    half.teaPsv = buffer.cacheReq.takeTeaEvents(pc, 2);
    pendingHalfword[tid] = half;
    buffer.valid = false;
    return true;
}

StallReason
Fetch::ensureInstructionBytes(ThreadID tid, Addr pc, unsigned size,
                              unsigned instruction_size)
{
    auto &buffer = threads[tid];
    if (!buffer.valid)
        return StallReason::IcacheStall;

    const Addr offset = pc - buffer.startPC;
    if (pc >= buffer.startPC && offset < buffer.validBytes &&
        size <= buffer.validBytes - offset) {
        buffer.refillInstructionSize = 0;
        return StallReason::NoStall;
    }

    auto &group = buffer.cacheReq;
    if (group.getOverallStatus() == AccessFailed) {
        if (instruction_size)
            buffer.refillInstructionSize = instruction_size;
        const Fault fault = group.lines.back().fault;
        deliverFetchFault(tid, fault);
        return StallReason::TrapStall;
    }

    if (pc < buffer.startPC || offset >= buffer.validBytes ||
        size > fetchBufferSize - offset) {
        // Recover from stale prediction metadata or a small buffer by
        // refilling from the first instruction that could not be decoded.
        ++fetchStats.fetchBufferRefills;
        buffer.valid = false;
        return StallReason::IcacheStall;
    }

    // Request the uncovered suffix. Hash-mapped traces may split at any
    // byte, while native RISC-V normally needs the high halfword.
    Addr missing = buffer.startPC + buffer.validBytes;
    const Addr end = pc + size;
    if (pc / RiscvISA::PageBytes != (end - 1) / RiscvISA::PageBytes) {
        ++fetchStats.instructionRefetchNextPage;
        buffer.splitWaitKind = 2;
    } else if (pc / cacheBlkSize != (end - 1) / cacheBlkSize) {
        ++fetchStats.instructionRefetchNextLine;
        buffer.splitWaitKind = 1;
    } else {
        ++fetchStats.instructionRefetchSameLine;
        buffer.splitWaitKind = 1;
    }
    buffer.splitWaitStart = curTick();
    buffer.refillInstructionSize = instruction_size;
    const size_t index = group.lines.size();
    while (missing != end) {
        const auto bytes = fetchFragmentBytes(
            missing, end - missing, cacheBlkSize);
        addCacheRequest(tid, missing, bytes, threads[tid].fetchpc->instAddr());
        missing += bytes;
    }
    buffer.valid = false;
    translateCacheRequests(tid, index);
    return StallReason::IcacheStall;
}

bool
Fetch::processSingleInstruction(ThreadID tid, PCStateBase &pc,
                                StaticInstPtr &curMacroop,
                                bool allow_two_fetch,
                                bool &continued_to_next_target)
{
    auto *dec_ptr = decoder[tid];
    bool predictedBranch = false;
    bool newMacroop = false;

    // Create a copy of the current PC state to calculate the next PC.
    std::unique_ptr<PCStateBase> next_pc(pc.clone());

    // Decode the instruction, handling macro-op transitions.
    StaticInstPtr staticInst = nullptr;
    if (!curMacroop) {
        // Decode a new instruction if not currently in a macro-op.
        if (isTraceMode() && traceFetch->hasPendingTraceStaticInst()) {
            staticInst = traceFetch->consumePendingTraceStaticInst(pc);
        } else {
            staticInst = dec_ptr->decode(pc);
        }
        ++fetchStats.insts;

        if (staticInst->isMacroop()) {
            curMacroop = staticInst;
            DPRINTF(Fetch, "[tid:%i] Macroop instruction decoded\n", tid);
        }
    }
    if (curMacroop) {
        // Fetch the next micro-op from the current macro-op.
        staticInst = curMacroop->fetchMicroop(pc.microPC());
        DPRINTF(Fetch, "[tid:%i] Fetched macroop microop\n", tid);
        // Check if this is the last micro-op.
        newMacroop = staticInst->isLastMicroop();
    }

    // Build the dynamic instruction and add it to the fetch queue
    DynInstPtr instruction =
        buildInst(tid, staticInst, curMacroop, pc, *next_pc, true);

    const o3::TraceInstruction *traceForThisInst = nullptr;
    if (isTraceMode()) {
        assert(traceFetch);
        traceForThisInst =
            traceFetch->bindPendingTraceMetadata(tid, instruction, pc);
    }

    // Special handling for RISC-V vector configuration instructions.
    if (staticInst->isVectorConfig()) {
        waitForVsetvl[tid] = dec_ptr->stall();
        DPRINTF(Fetch, "[tid:%i] Vector config instruction, waitForVsetvl[tid]=%d\n",
                tid, waitForVsetvl[tid]);
    }

    instruction->setVersion(localSquashVer[tid]);
    ppFetch->notify(instruction);
    numInst++;

#if TRACING_ON
    if (debug::O3PipeView) {
        instruction->fetchTick = curTick();
    }
#endif

    // Save current PC to next_pc first
    set(next_pc, pc);

    // Handle branch prediction and update next_pc for both modes
    bool false_hit = false;
    predictedBranch = lookupAndUpdateNextPC(
        instruction, *next_pc, allow_two_fetch, continued_to_next_target,
        false_hit);

    if (predictedBranch) {
        DPRINTF(Fetch, "[tid:%i] Branch detected with PC = %s, target = %s\n",
                instruction->threadNumber, pc, *next_pc);
    }

    // Value prediction must run before a predecode recovery can return early.
    if (valuePred && instruction->canLVP()) {
        valuepred::VPPredictRequest predictRequest;
        predictRequest.pc = instruction->getPC();
        predictRequest.seqNo = instruction->seqNum;
        predictRequest.tid = tid;
        // ExampleValuePredictor shows how a predictor can extend the public
        // request with extra fetch-time inputs without changing core fields.
        predictRequest.emplaceExt<valuepred::ExamplePredictRequestExt>(
                curTick(), instruction->opClass());
        instruction->vpResult =
            valuePred->valuePredict(predictRequest, instruction->vpRecord);
    }

    if (predecodeEnabled(tid, staticInst, curMacroop) &&
        !false_hit) {
        auto &stage = predecodeStage0[tid];
        assert(stage.size < MaxWidth);
        instruction->setPredecodePending();
        stage.entries[stage.size++].instruction = instruction;
        DPRINTF(Fetch,
                "[tid:%i] Predecode stage0 at PC %#lx, seq=%llu\n",
                tid, instruction->pcState().instAddr(), instruction->seqNum);
    }

    if (isTraceMode()) {
        assert(traceFetch);
        traceFetch->postBranchPredict(tid, instruction, traceForThisInst, pc, *next_pc, predictedBranch);
    }

    // A new macro-op also begins if the PC changes discontinuously.
    newMacroop |= pc.instAddr() != next_pc->instAddr();
    if (newMacroop) {
        curMacroop = NULL;
        DPRINTF(Fetch, "[tid:%i] New macroop transition, PC=%s\n",
                tid, pc);
    }

    // Update the main PC state for the next instruction.
    set(pc, *next_pc);

    return predictedBranch;
}

void
Fetch::performInstructionFetch(ThreadID tid)
{
    if (isTraceMode()) {
        assert(traceFetch);
        if (traceFetch->maybeStallFetch(tid)) {
            return;
        }
    }

    if (fetchStatus[tid] != Running)
        return;

    // Initialize local variables
    PCStateBase &pc_state = *threads[tid].fetchpc;
    StaticInstPtr &curMacroop = macroop[tid];

    // Control flags for main fetch loop
    bool stopFetchThisCycle = false;
    DPRINTF(Fetch, "[tid:%i] Adding instructions to queue to decode.\n", tid);

    // Main instruction fetch loop - process until fetch width or other limits
    // For decoupled frontend (including trace mode), check FTQ availability
    StallReason stall = StallReason::NoStall;
    while (numInst < fetchWidth && fetchQueue[tid].size() < fetchQueueSize &&
           !stopFetchThisCycle && !ftqEmpty(tid) && !waitForVsetvl[tid]) {

        // Check memory needs and supply bytes to decoder if required
        stall = checkMemoryNeeds(tid, pc_state, curMacroop);
        if (stall != StallReason::NoStall) {
            break;
        }

        // Inner loop: extract as many instructions as possible from buffered
        // memory. This is primarily for macro-op instructions, which decode
        // into multiple micro-ops.
        do {
            // Process a single instruction, from decoding to PC update.
            bool continued_to_next_target = false;
            const bool predicted_taken = processSingleInstruction(
                tid, pc_state, curMacroop,
                !threads[tid].usedForTwoFetch,
                continued_to_next_target);
            stopFetchThisCycle =
                predicted_taken && !continued_to_next_target;

        } while (curMacroop &&
                 numInst < fetchWidth &&
                 fetchQueue[tid].size() < fetchQueueSize);
    }

    // Debug output for fetch queue contents
    if (GEM5_UNLIKELY(TRACING_ON && debug::FetchVerbose)) {
        DPRINTF(FetchVerbose, "FetchQue start dumping\n");
        for (auto it : fetchQueue[tid]) {
            DPRINTF(FetchVerbose, "inst: %s\n", it->staticInst->disassemble(it->pcState().instAddr()));
        }
    }

    // Handle stall conditions and update statistics
    if (stall != StallReason::NoStall) {
        setAllFetchStalls(tid, stall);
    }

    // Log why fetch stopped
    if (stopFetchThisCycle) {
        DPRINTF(Fetch,
                "[tid:%i] Done fetching, predicted branch instruction "
                "encountered.\n", tid);
    } else if (numInst >= fetchWidth) {
        DPRINTF(Fetch, "[tid:%i] Done fetching, reached fetch bandwidth for this cycle.\n", tid);
    } else if (stall != StallReason::NoStall) {
        DPRINTF(Fetch, "[tid:%i] Done fetching, stalled due to %s.\n", tid,
                stall == StallReason::IcacheStall ? "ICache" : "other reasons");
    } else {
        DPRINTF(Fetch, "[tid:%i] Done fetching, no more instructions to fetch.\n", tid);
    }

    // Update persistent state
    macroop[tid] = curMacroop;

    if (deferVsetvlDecode[tid] && postSquashFetchBatchSize[tid] == 0 &&
        !fetchQueue[tid].empty()) {
        postSquashFetchBatchSize[tid] = fetchQueue[tid].size();
    }

    if (numInst > 0) {
        wroteToTimeBuffer = true;
    }

    // assert(fetchStatus[tid] == Running && "Fetch should be running");
}

bool
Fetch::sendNextCacheRequest(ThreadID tid, const PCStateBase &pc_state) {
    auto &buffer = threads[tid];
    if (buffer.valid || fetchStatus[tid] != Running)
        return false;

    if (cacheBlocked || (checkInterrupt(pc_state.instAddr()) &&
                         !delayedCommit[tid])) {
        setAllFetchStalls(tid, cacheBlocked ? StallReason::IcacheStall :
                                             StallReason::IntStall);
        return false;
    }

    if (isTraceMode() && !pendingTraceSupplyValid[tid]) {
        return false;
    }

    if (ftqEmpty(tid)) {
        ++fetchStats.smtftqempty[tid];
        DPRINTF(Fetch, "[tid:%i] No FSQ entry available for next fetch\n", tid);
        return false;
    }

    assert(dbpbtb);
    auto prediction = dbpbtb->ftqFetchBlock(tid);
    auto &half = pendingHalfword[tid];
    if (half) {
        if (dbpbtb->ftqHasNext(tid)) {
            const auto successor = dbpbtb->ftqFetchBlock(tid, 1);
            if (half->matches(prediction.ftqId, successor.ftqId,
                              successor.startPC)) {
                prediction = successor;
            } else {
                half.reset();
            }
        } else {
            if (dbpbtb->canFetchAcrossTargets(tid))
                return false;
            half.reset();
        }
    }
    const Addr current_pc = pc_state.instAddr();
    if (isTraceMode()) {
        panic_if(pendingTraceInstructionPc[tid] < prediction.startPC ||
                     pendingTraceInstructionPc[tid] >= prediction.endPC,
                 "Trace supply PC %#llx is outside FTQ range [%#llx, %#llx)",
                 static_cast<unsigned long long>(pendingTraceInstructionPc[tid]),
                 static_cast<unsigned long long>(prediction.startPC),
                 static_cast<unsigned long long>(prediction.endPC));
    }
    if (!half && (current_pc < prediction.startPC ||
                  current_pc >= prediction.endPC)) {
        auto &reset_pc = threads[tid].fetchpc->as<RiscvISA::PCState>();
        reset_pc.pc(prediction.startPC);
        reset_pc.npc(prediction.startPC + 4);
        reset_pc.uReset();
        DPRINTF(Fetch,
                "[tid:%i] Resetting fetch PC to new FTQ stream start %s "
                "(previous PC %#lx outside [%#lx, %#lx))\n",
                tid, *threads[tid].fetchpc, current_pc,
                prediction.startPC, prediction.endPC);
    }

    const Addr start = half ? half->nextPC() : pc_state.instAddr();
    const auto range = demandFetchRange(start, prediction.demandEndPC(),
                                        cacheBlkSize, fetchBufferSize);
    auto &group = buffer.cacheReq;
    group.reset();
    buffer.reset();
    buffer.startPC = start;

    Addr addr = start;
    for (const unsigned size : range) {
        if (!size)
            break;
        addCacheRequest(tid, addr, size, addr);
        addr += size;
    }
    if (range[1])
        ++fetchStats.secondDemandLineRequests;

    translateCacheRequests(tid, 0);
    return true;
}

void
Fetch::addCacheRequest(ThreadID tid, Addr addr, unsigned size, Addr pc)
{
    auto req = std::make_shared<Request>(
        addr, size, Request::INST_FETCH, cpu->instRequestorId(), pc,
        cpu->thread[tid]->contextId());
    req->taskId(cpu->taskId());
    threads[tid].cacheReq.add(req);
    ++fetchLineRequestsCreated;
}

void
Fetch::recvReqRetry()
{
    if (retryTagRead.scheduled())
        cpu->deschedule(retryTagRead);
    if (retryPkt.empty()) {
        // Access has been squashed since it was sent out.  Just clear
        // the cache being blocked.
        cacheBlocked = false;
        return;
    }
    assert(cacheBlocked);
    retryPendingIcacheRequests();
}

bool
Fetch::sendDemandPacket(PacketPtr pkt)
{
    pkt->tagReadFail = false;
    if (icachePort.sendTimingReq(pkt))
        return true;
    // L1 tag-port contention rejects a request without a port retry.
    if (pkt->tagReadFail)
        cpu->schedule(retryTagRead, cpu->clockEdge(Cycles(1)));
    return false;
}

void
Fetch::retryPendingIcacheRequests()
{
    while (!retryPkt.empty()) {
        PacketPtr pkt = retryPkt.front().get();
        if (!sendDemandPacket(pkt)) {
            return;
        }

        const ThreadID tid = cpu->contextToThread(pkt->req->contextId());
        auto *line = threads[tid].cacheReq.find(pkt->req);
        assert(line && line->status == CacheWaitRetry);
        line->status = CacheWaitResponse;
        ppFetchRequestSent->notify(pkt->req);
        retryPkt.front().release();
        retryPkt.pop_front();
    }

    cacheBlocked = false;
}

void
Fetch::profileStall(ThreadID tid)
{
    DPRINTF(Fetch,"There are no more threads available to fetch from.\n");

    // @todo Per-thread stats

    if (activeThreads->empty()) {
        ++fetchStats.noActiveThreadStallCycles;
        DPRINTF(Fetch, "Fetch has no active thread!\n");
    } else if (fetchStatus[tid] == Blocked) {
        ++fetchStats.blockedCycles;
        ++fetchStats.smtblockedCycles[tid];
        DPRINTF(Fetch, "[tid:%i] Fetch is blocked!\n", tid);
    } else if (fetchStatus[tid] == Squashing) {
        ++fetchStats.squashCycles;
        DPRINTF(Fetch, "[tid:%i] Fetch is squashing!\n", tid);
    } else if (threads[tid].cacheReq.getOverallStatus() == CacheWaitResponse) {
        ++fetchStats.icacheStallCycles;
        DPRINTF(Fetch, "[tid:%i] Fetch is waiting cache response!\n",
                tid);
    } else if (threads[tid].cacheReq.getOverallStatus() == TlbWait) {
        ++fetchStats.tlbCycles;
        DPRINTF(Fetch, "[tid:%i] Fetch is waiting ITLB walk to "
                "finish!\n", tid);
    } else if (fetchStatus[tid] == TrapPending) {
        ++fetchStats.pendingTrapStallCycles;
        DPRINTF(Fetch, "[tid:%i] Fetch is waiting for a pending trap!\n",
                tid);
    } else if (threads[tid].cacheReq.getOverallStatus() == CacheWaitRetry) {
        ++fetchStats.icacheWaitRetryStallCycles;
        DPRINTF(Fetch, "[tid:%i] Fetch is waiting for an I-cache retry!\n",
                tid);
    } else if (threads[tid].cacheReq.getOverallStatus() == AccessFailed) {
            DPRINTF(Fetch, "[tid:%i] Fetch predicted non-executable address\n",
                    tid);
    } else {
        DPRINTF(Fetch, "[tid:%i] Unexpected fetch stall reason "
            "(Status: %i)\n",
            tid, fetchStatus[tid]);
    }
}

void
Fetch::setAllFetchStalls(ThreadID tid, StallReason stall)
{
    stallReason[tid].assign(decodeWidth, stall);
    toDecode->fetchStallReason[tid] = stallReason[tid];
}


bool
Fetch::IcachePort::recvTimingResp(PacketPtr pkt)
{
    DPRINTF(O3CPU, "Fetch unit received timing\n");
    // We shouldn't ever get a cacheable block in Modified state
    assert(pkt->req->isUncacheable() ||
           !(pkt->cacheResponding() && !pkt->hasSharers()));

    DPRINTF(Fetch, "received pkt addr=%#lx, req addr=%#lx\n", pkt->getAddr(),
            pkt->req->getVaddr());

    fetch->processCacheCompletion(pkt);

    return true;
}

void
Fetch::IcachePort::recvReqRetry()
{
    fetch->recvReqRetry();
}

bool
Fetch::canFetchInstructions(ThreadID tid) const
{
    // Thread must be in Running state
    if (fetchStatus[tid] != Running) {
        return false;  // Covers Idle, Squashing, Blocked, TrapPending
    }

    // Cache must be ready for new requests or have completed data
    CacheRequestStatus cacheStatus = threads[tid].cacheReq.getOverallStatus();
    return cacheStatus == CacheIdle || cacheStatus == AccessComplete ||
           cacheStatus == AccessFailed;
}

void
Fetch::setThreadStatus(ThreadID tid, ThreadStatus status)
{
    assert(tid < MaxThreads);

    ThreadStatus oldStatus = fetchStatus[tid];
    fetchStatus[tid] = status;
    DPRINTF(Fetch, "[tid:%d] setThreadStatus: %s -> %s\n", tid, fetchStatusStr[oldStatus], fetchStatusStr[status]);
}

const o3::TraceInstruction*
Fetch::getTraceInstMetadata(InstSeqNum seqNum) const
{
    return traceFetch ? traceFetch->getTraceInstMetadata(seqNum) : nullptr;
}

bool
Fetch::isTraceInstruction(InstSeqNum seqNum) const
{
    return traceFetch ? traceFetch->isTraceInstruction(seqNum) : false;
}

void
Fetch::cleanupTraceMetadataOnCommit(InstSeqNum seqNum)
{
    if (traceFetch) {
        traceFetch->cleanupTraceMetadataOnCommit(seqNum);
    }
}

uint64_t
Fetch::findTraceIndexForSeqNum(InstSeqNum seqNum) const
{
    return traceFetch ? traceFetch->findTraceIndexForSeqNum(seqNum) : 0;
}

bool
Fetch::lookupTraceIndexForSeqNum(InstSeqNum seqNum, uint64_t &index) const
{
    if (!traceFetch) {
        index = 0;
        return false;
    }
    return traceFetch->lookupTraceIndexForSeqNum(seqNum, index);
}

Addr
Fetch::getTracePCByIndex(uint64_t index)
{
    return traceFetch ? traceFetch->getTracePCByIndex(index) : 0;
}

} // namespace o3
} // namespace gem5
