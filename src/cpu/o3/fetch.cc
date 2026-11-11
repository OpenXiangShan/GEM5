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
#include "cpu/o3/limits.hh"
#include "cpu/o3/trace/TraceFetch.hh"
#include "cpu/pred/btb/decoupled_bpred.hh"
#include "cpu/valuepred/example_value_predictor_metadata.hh"
#include "debug/Activity.hh"
#include "debug/Drain.hh"
#include "debug/FastFetch.hh"
#include "debug/Fetch.hh"
#include "debug/FetchFault.hh"
#include "debug/FetchVerbose.hh"
#include "debug/O3CPU.hh"
#include "debug/O3PipeView.hh"
#include "debug/TraceReader.hh"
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
      enableFastFetchContinuation(params.enableFastFetchContinuation),
      enableFastFetchMaskRouting(params.enableFastFetchMaskRouting),
      enableFastFetchOnEmpty(params.enableFastFetchOnEmpty),
      normalDeliveryDelay(params.fetchToDecodeDelay),
      fastFetchBytes(params.fastFetchBytes),
      retryPkt(),
      cacheBlkSize(cpu->cacheLineSize()),
      fetchBufferSize(params.fetchBufferSize),
      fetchQueueSize(params.fetchQueueSize),
      numThreads(params.numThreads),
      numFetchingThreads(params.smtNumFetchingThreads),
      numFetchTargetThreads(params.smtNumFetchTargetThreads),
      enablePredecode(params.enablePredecode),
      icachePort(this, _cpu),
      finishTranslationEvents(), fetchStats(_cpu, this),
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
        panic_if(!enablePredecode || numThreads != 1,
                 "fast fetch requires single-thread predecode");
        panic_if(params.fetchToDecodeDelay < Cycles(2),
                 "fast fetch requires fetchToDecodeDelay >= 2");
    }
    panic_if(enableFastFetchMaskRouting &&
             (!enablePredecode || numThreads != 1 || params.enableTraceMode ||
              params.enableDecodeFusionCompaction ||
              normalDeliveryDelay < Cycles(3)),
             "mask routing requires single-thread non-trace predecode "
             "without compaction "
             "and fetchToDecodeDelay >= 3");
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

    finishTranslationEvents.reserve(numThreads);
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        finishTranslationEvents.emplace_back(
            std::make_unique<FinishTranslationEvent>(this));
    }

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
        threads[tid].size = fetchBufferSize;
        threads[tid].data = new uint8_t[fetchBufferSize];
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
Fetch::recordFastFetchAccepted(ThreadID tid, unsigned count, bool continuation)
{
    ++fetchStats.fastFetchAcceptedBundles;
    fetchStats.fastFetchContinuedBundles += continuation;
    fetchStats.fastFetchAcceptedInsts += count;
    if (fastFetchEmptyEpoch[tid]) {
        ++fetchStats.fastFetchEmptyAcceptedBundles;
        fetchStats.fastFetchEmptyAcceptedInsts += count;
    }
}

void
Fetch::recordFastFetchDropped(const DynInstPtr &instruction)
{
    ++fetchStats.fastFetchDroppedBundles;
    if (enableFastFetchMaskRouting) {
        return;
    }
    const ThreadID tid = instruction->threadNumber;
    if (localSquashVer[tid].getVersion() == instruction->getVersion()) {
        clearFastFetchState(tid);
    }
}

void
Fetch::recordFastFetchDedup(unsigned count)
{
    fetchStats.fastFetchNormalDedupInsts += count;
}

void
Fetch::stopFastFetchEpoch(ThreadID tid, uint64_t epoch)
{
    if (epoch == fastFetchEpoch[tid]) {
        fastFetchPending[tid] = false;
    }
}

void
Fetch::recordFastFetchRouting(unsigned normal, unsigned invalid,
                             bool complete, bool next_block,
                             FastFetchStopReason reason)
{
    fetchStats.fastFetchNormalInsts += normal;
    fetchStats.fastFetchInvalidInsts += invalid;
    fetchStats.fastFetchCompleteBlocks += complete;
    fetchStats.fastFetchNextBlocks += next_block;
    if (reason != FastFetchStopReason::None) {
        ++fetchStats.fastFetchStopReasons[static_cast<unsigned>(reason)];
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
    ADD_STAT(fastFetchCandidateInsts, statistics::units::Count::get(),
             "Instructions considered by fast fetch"),
    ADD_STAT(fastFetchPublishedInsts, statistics::units::Count::get(),
             "Instructions published on the fast fetch channel"),
    ADD_STAT(fastFetchAcceptedBundles, statistics::units::Count::get(),
             "Fast fetch bundles successfully accepted by Decode"),
    ADD_STAT(fastFetchContinuedBundles, statistics::units::Count::get(),
             "Fast fetch bundles accepted after the first recovery bundle"),
    ADD_STAT(fastFetchAcceptedInsts, statistics::units::Count::get(),
             "Instructions accepted from the fast fetch channel"),
    ADD_STAT(fastFetchEmptyRearms, statistics::units::Count::get(),
             "Fast fetch opportunities rearmed after IBuffer drains"),
    ADD_STAT(fastFetchEmptyAcceptedBundles, statistics::units::Count::get(),
             "Fast bundles accepted in IBuffer-empty opportunities"),
    ADD_STAT(fastFetchEmptyAcceptedInsts, statistics::units::Count::get(),
             "Instructions accepted in IBuffer-empty fast opportunities"),
    ADD_STAT(fastFetchDroppedBundles, statistics::units::Count::get(),
             "Fast fetch bundles dropped by Decode"),
    ADD_STAT(fastFetchNormalDedupInsts, statistics::units::Count::get(),
             "Normal-path instructions removed after fast fetch acceptance"),
    ADD_STAT(fastFetchPredecodeChecked, statistics::units::Count::get(),
             "Fast instructions checked by the normal predecode path"),
    ADD_STAT(fastFetchPredecodeRedirects, statistics::units::Count::get(),
             "Fast instructions covered by a predecode redirect"),
    ADD_STAT(fastFetchCompleteBlocks, statistics::units::Count::get(),
             "Fetch blocks completely accepted through mask routing"),
    ADD_STAT(fastFetchNextBlocks, statistics::units::Count::get(),
             "Later fetch blocks accepted in the same fast recovery epoch"),
    ADD_STAT(fastFetchNormalInsts, statistics::units::Count::get(),
             "Instructions routed once into the normal buffer"),
    ADD_STAT(fastFetchInvalidInsts, statistics::units::Count::get(),
             "Invalid slots retained for normal-path resource accounting"),
    ADD_STAT(fastFetchStopReasons, statistics::units::Count::get(),
             "Reasons mask routing permanently switches an epoch to normal"),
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
             "Number of cache-line requests created by FTQ fetches in one cycle"),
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
        fastFetchStopReasons
            .init(static_cast<unsigned>(FastFetchStopReason::NumReasons))
            .subname(0, "None")
            .subname(1, "InstructionLimit")
            .subname(2, "ByteLimit")
            .subname(3, "Safety")
            .subname(4, "Fusion")
            .subname(5, "Blocked")
            .subname(6, "OlderNormal")
            .subname(7, "Stale")
            .subname(8, "SingleBundle");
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
    threads[tid].cacheReq.reset();
    threads[tid].reset();
    pendingTraceSupplyValid[tid] = false;
    fetchQueue[tid].clear();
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
    for (auto *pkt : retryPkt) {
        delete pkt;
    }
    retryPkt.clear();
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
        threads[tid].cacheReq.reset();

        threads[tid].reset();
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
    }
}

bool
Fetch::handleMultiCacheLineFetch(Addr vaddr, ThreadID tid, Addr pc)
{
    DPRINTF(Fetch, "[tid:%i] Handling multi-cacheline fetch for addr %#x, pc=%#lx\n", tid, vaddr, pc);
    // Transition to WaitingCache state when initiating cache access
    setThreadStatus(tid, WaitingCache);

    // Reset cache request state for this thread
    threads[tid].cacheReq.reset();
    threads[tid].usedForTwoFetch = false;
    threads[tid].cacheReq.baseAddr = vaddr;
    threads[tid].cacheReq.totalSize = fetchBufferSize;

    Addr fetchPC = vaddr;
    unsigned fetchSize = cacheBlkSize - fetchPC % cacheBlkSize;  // Size for first cache line

    DPRINTF(Fetch, "[tid:%i] Creating first cache line request: addr=%#x, size=%d\n",
            tid, fetchPC, fetchSize);

    // Create and send first request (tail of first cache line)
    RequestPtr first_mem_req = std::make_shared<Request>(
        fetchPC, fetchSize,
        Request::INST_FETCH, cpu->instRequestorId(), pc,
        cpu->thread[tid]->contextId());

    first_mem_req->taskId(cpu->taskId());
    first_mem_req->setMisalignedFetch();
    first_mem_req->setReqNum(1);

    threads[tid].cacheReq.addRequest(first_mem_req); // packet will be created later

    // Initiate translation for first request
    updateCacheRequestStatusByRequest(tid, first_mem_req, TlbWait);
    setAllFetchStalls(tid, StallReason::ITlbStall);
    FetchTranslation *trans = new FetchTranslation(this);
    cpu->mmu->translateTiming(first_mem_req, cpu->thread[tid]->getTC(),
                              trans, BaseMMU::Execute);

    // Prepare second request (head of second cache line)
    fetchPC += fetchSize;  // Move to start of next cache line
    assert(fetchPC % cacheBlkSize == 0);
    fetchSize = fetchBufferSize - fetchSize;  // Remaining size

    DPRINTF(Fetch, "[tid:%i] Creating second cache line request: addr=%#x, size=%d\n",
            tid, fetchPC, fetchSize);

    // Create and send second request
    RequestPtr second_mem_req = std::make_shared<Request>(
        fetchPC, fetchSize,
        Request::INST_FETCH, cpu->instRequestorId(), pc,
        cpu->thread[tid]->contextId());

    second_mem_req->taskId(cpu->taskId());
    second_mem_req->setMisalignedFetch();
    second_mem_req->setReqNum(2);

    threads[tid].cacheReq.addRequest(second_mem_req);  // Add second request to cache request

    DPRINTF(Fetch, "[tid:%i] Initiating translation for second cache line\n", tid);

    // Always initiate translation for second request, regardless of first request status
    updateCacheRequestStatusByRequest(tid, second_mem_req, TlbWait);
    setAllFetchStalls(tid, StallReason::ITlbStall);
    FetchTranslation *trans2 = new FetchTranslation(this);
    cpu->mmu->translateTiming(second_mem_req, cpu->thread[tid]->getTC(),
                              trans2, BaseMMU::Execute);
    return true;
}

bool
Fetch::processMultiCacheLineCompletion(ThreadID tid, PacketPtr pkt)
{
    DPRINTF(Fetch, "[tid:%i] Processing dual cacheline fetch completion for addr %#lx.\n",
            tid, pkt->getAddr());

    // Mark this packet as completed in the cache request (this also stores the packet)
    bool found_packet = threads[tid].cacheReq.markCompletedAndStorePacket(pkt);
    if (!found_packet) {
        DPRINTF(Fetch, "[tid:%i] Packet doesn't match current requests, deleting pkt %#lx\n",
                tid, pkt->getAddr());
        DPRINTF(Fetch, "[tid:%i] Expected requests: ", tid);
        for (size_t i = 0; i < threads[tid].cacheReq.requests.size(); i++) {
            DPRINTF(Fetch, "req[%d]=0x%lx ", i, threads[tid].cacheReq.requests[i]->getVaddr());
        }
        DPRINTF(Fetch, "\n");
        return false;
    }

    if ((cpu->getTea() || cpu->getDip()) && pkt->cacheAccessDepth > 0) {
        auto &request = threads[tid].cacheReq;
        request.teaPsv[request.findRequestIndex(pkt->req)] |=
            TeaEvent::bit(TeaEvent::DR_L1);
    }

    DPRINTF(Fetch, "[tid:%i] Packet successfully matched and stored. Current status: %s\n",
            tid, threads[tid].cacheReq.getStatusSummary().c_str());

    // Check if we're still waiting for other packets
    if (!threads[tid].cacheReq.allCompleted()) {
        DPRINTF(Fetch, "[tid:%i] Waiting for remaining packets. Completed: %d, Total: %d\n",
                tid, threads[tid].cacheReq.completedPackets, threads[tid].cacheReq.packets.size());

        bool waitingOnRetry = false;
        for (const auto status : threads[tid].cacheReq.requestStatus) {
            if (status == CacheWaitRetry) {
                waitingOnRetry = true;
                break;
            }
        }

        if (waitingOnRetry && cacheBlocked && !retryPkt.empty()) {
            PacketPtr queuedPkt = retryPkt.front();
            const ThreadID queuedTid =
                cpu->contextToThread(queuedPkt->req->contextId());
            const bool sameThreadRetry = queuedTid == tid &&
                threads[tid].cacheReq.findRequestIndex(queuedPkt->req) != SIZE_MAX;

            if (sameThreadRetry && icachePort.sendTimingReq(queuedPkt)) {
                DPRINTF(Fetch,
                        "[tid:%i] Retrying matching queued I-cache packet %#lx "
                        "after sibling response\n",
                        tid, queuedPkt->req->getVaddr());
                updateCacheRequestStatusByRequest(tid, queuedPkt->req,
                                                  CacheWaitResponse);
                ppFetchRequestSent->notify(queuedPkt->req);
                retryPkt.erase(retryPkt.begin());
                if (retryPkt.empty()) {
                    cacheBlocked = false;
                }
            }
        }

        return false;  // Return false to indicate we're still waiting
    }

    // All packets have arrived - merge them directly into fetchBuffer
    DPRINTF(Fetch, "[tid:%i] All packets arrived, merging data into fetchBuffer.\n", tid);

    // Find the packets by request number
    PacketPtr firstPkt = nullptr;
    PacketPtr secondPkt = nullptr;

    for (size_t i = 0; i < threads[tid].cacheReq.packets.size(); i++) {
        if (threads[tid].cacheReq.requests[i]->getReqNum() == 1) {
            firstPkt = threads[tid].cacheReq.packets[i];
        } else if (threads[tid].cacheReq.requests[i]->getReqNum() == 2) {
            secondPkt = threads[tid].cacheReq.packets[i];
        }
    }

    assert(firstPkt && secondPkt);

    // Copy merged data directly into fetchBuffer
    memcpy(threads[tid].data, firstPkt->getConstPtr<uint8_t>(), firstPkt->getSize());
    memcpy(threads[tid].data + firstPkt->getSize(), secondPkt->getConstPtr<uint8_t>(), secondPkt->getSize());
    threads[tid].usedForTwoFetch = false;
    threads[tid].valid = true;

    // Clean up the packets
    delete firstPkt;
    delete secondPkt;

    DPRINTF(Fetch, "[tid:%i] Dual cacheline fetch completion processed successfully.\n", tid);
    return true;
}

void
Fetch::processCacheCompletion(PacketPtr pkt)
{
    ThreadID tid = cpu->contextToThread(pkt->req->contextId());
    assert(pkt->req->isMisalignedFetch() && "Only multi-cacheline fetch is supported");

    bool allCompleted = processMultiCacheLineCompletion(tid, pkt);
    // If we're still waiting for another packet, return early
    if (!allCompleted) {
        return;
    }

    // Check if this completion should be processed
    // Either thread is waiting for cache, or cache just completed
    CacheRequestStatus cacheStatus = threads[tid].cacheReq.getOverallStatus();
    if (!hasPendingCacheRequests(tid) && cacheStatus != AccessComplete) {
        DPRINTF(Fetch, "[tid:%i] Thread not waiting for cache and no completion, ignoring\n", tid);
        ++fetchStats.icacheSquashes;
        return;
    }

    // Data has been merged into fetchBuffer, we can proceed
    DPRINTF(Fetch, "[tid:%i] All misaligned packets received and merged.\n", tid);

    assert(!cpu->switchedOut());

    // Trace 按需消费：不在 icache 完成时写入 trace 指令码，避免批量消费。
    if (isTraceMode()) {
        DPRINTF(TraceReader,
                "[TRACE] Icache completion: keep timing only; no trace bytes injection\n");
    }

    // Verify fetchBufferPC alignment with the supplying FSQ entry.
    if (threads[tid].valid && dbpbtb->ftqHasFetching(tid)) {
        const auto prediction = dbpbtb->ftqFetchBlock(tid);
        if (threads[tid].startPC != prediction.startPC) {
            panic("fetchBufferPC %#x should be aligned with FSQ startPC %#x",
                  threads[tid].startPC, prediction.startPC);
        }
    }

    // Wake up the CPU (if it went to sleep and was waiting on
    // this completion event).
    cpu->wakeCPU();

    DPRINTF(Activity, "[tid:%i] Activating fetch due to cache completion\n",
            tid);

    switchToActive();

    // Transition from WaitingCache back to Running when cache access completes
    setThreadStatus(tid, Running);
}

void
Fetch::drainResume()
{
}

void
Fetch::drainSanityCheck() const
{
    assert(isDrained());
    assert(retryPkt.size() == 0);
    assert(!cacheBlocked);
    assert(!interruptPending);

    for (ThreadID i = 0; i < numThreads; ++i) {
        assert(threads[i].cacheReq.packets.empty());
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

    /* The pipeline might start up again in the middle of the drain
     * cycle if the finish translation event is scheduled, so make
     * sure that's not the case.
     */
    return std::none_of(
        finishTranslationEvents.begin(), finishTranslationEvents.end(),
        [](const auto &event) { return event->scheduled(); });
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
        dbpbtb->nonControlSquash(prediction.ftqId, next_pc,
                                 inst->seqNum, tid, currentLoopIter);
        ftqEntryFetchedInsts[tid] = 0;
        threads[tid].valid = false;
    } else if (run_out) {
        if (enableTwoFetch && !isTraceMode() &&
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
                    next_prediction.endPC - prediction.startPC <=
                        twoFetchMaxBytes;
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
        if (continued_to_next_target) {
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

bool
Fetch::fetchCacheLine(Addr vaddr, ThreadID tid, Addr pc)
{
    assert(!cpu->switchedOut());

    // Check for blocking conditions
    if (cacheBlocked) {
        DPRINTF(Fetch, "[tid:%i] Can't fetch cache line, cache blocked\n", tid);
        setAllFetchStalls(tid, StallReason::IcacheStall);
        return false;
    } else if (checkInterrupt(pc) && !delayedCommit[tid]) {
        // Hold off fetch from getting new instructions when:
        // Cache is blocked, or
        // while an interrupt is pending and we're not in PAL mode, or
        // fetch is switched out.
        DPRINTF(Fetch, "[tid:%i] Can't fetch cache line, interrupt pending\n", tid);
        setAllFetchStalls(tid, StallReason::IntStall);
        return false;
    }

    DPRINTF(Fetch, "[tid:%i] Fetching cache line %#x for addr %#x, pc=%#lx\n",
            tid, vaddr, vaddr, pc);

    // With 66-byte fetchBufferSize, we always need to access 2 cache lines
    return handleMultiCacheLineFetch(vaddr, tid, pc);
}

bool
Fetch::validateTranslationRequest(ThreadID tid, const RequestPtr &mem_req)
{
    // Check if this request belongs to current cache request
    bool isExpectedReq = false;
    for (size_t i = 0; i < threads[tid].cacheReq.requests.size(); i++) {
        if (mem_req == threads[tid].cacheReq.requests[i]) {
            isExpectedReq = true;
            break;
        }
    }

    // Check if request should be processed using new state system
    if (!isExpectedReq || !hasPendingCacheRequests(tid)) {
        DPRINTF(Fetch, "[tid:%i] Ignoring translation completed after squash or unexpected request\n", tid);
        DPRINTF(Fetch, "[tid:%i] Ignoring req addr=%#lx\n", tid, mem_req->getVaddr());
        ++fetchStats.tlbSquashes;
        return false;
    }

    return true;
}

void
Fetch::handleSuccessfulTranslation(ThreadID tid, const RequestPtr &mem_req, Addr fetchPC)
{
    // Check that we're not going off into random memory
    if (!cpu->system->isMemAddr(mem_req->getPaddr())) {
        DPRINTF(Fetch, "Address %#x is outside of physical memory, stopping fetch, %lu\n",
                mem_req->getPaddr(), curTick());

        // Update cache request status using new interface
        updateCacheRequestStatusByRequest(tid, mem_req, AccessFailed);
        setAllFetchStalls(tid, StallReason::OtherFetchStall);
        // Note: Don't reset here, let the caller handle cleanup based on overall status
        return;
    }

    // Build packet here.
    PacketPtr data_pkt = new Packet(mem_req, MemCmd::ReadReq);
    data_pkt->dataDynamic(new uint8_t[fetchBufferSize]);
    // All requests are multi-cacheline, always set send right away
    data_pkt->setSendRightAway();

    DPRINTF(Fetch, "[tid:%i] Fetching data for addr %#x, pc=%#lx\n",
                tid, mem_req->getVaddr(), fetchPC);

    threads[tid].startPC = fetchPC;
    threads[tid].valid = false;
    DPRINTF(Fetch, "Fetch: Doing instruction read.\n");

    fetchStats.cacheLines++;

    if (cacheBlocked) {
        DPRINTF(Fetch, "[tid:%i] I-cache port already waiting for retry, queueing %#lx\n",
                tid, mem_req->getVaddr());

        updateCacheRequestStatusByRequest(tid, mem_req, CacheWaitRetry);
        setAllFetchStalls(tid, StallReason::IcacheStall);
        retryPkt.push_back(data_pkt);
        return;
    }

    // Access the cache.
    if (!icachePort.sendTimingReq(data_pkt)) {
        DPRINTF(Fetch, "[tid:%i] Out of MSHRs!\n", tid);

        // Update cache request status using new interface
        updateCacheRequestStatusByRequest(tid, mem_req, CacheWaitRetry);
        data_pkt->setRetriedPkt();
        DPRINTF(Fetch, "[tid:%i] mem_req.addr=%#lx needs retry.\n", tid,
                mem_req->getVaddr());
        setAllFetchStalls(tid, StallReason::IcacheStall);
        retryPkt.push_back(data_pkt);
        cacheBlocked = true;
    } else {
        DPRINTF(Fetch, "[tid:%i] Doing Icache access.\n", tid);
        DPRINTF(Activity, "[tid:%i] Activity: Waiting on I-cache response.\n", tid);
        lastIcacheStall[tid] = curTick();

        // Update cache request status using new interface
        updateCacheRequestStatusByRequest(tid, mem_req, CacheWaitResponse);
        setAllFetchStalls(tid, StallReason::IcacheStall);
        // Notify Fetch Request probe when a packet containing a fetch request is successfully sent
        ppFetchRequestSent->notify(mem_req);
    }
}

void
Fetch::handleTranslationFault(ThreadID tid, const RequestPtr &mem_req, const Fault &fault)
{
    DPRINTF(FetchFault, "fault, mem_req.addr=%#lx\n", mem_req->getVaddr());

    // Don't send an instruction to decode if we can't handle it.
    if (!(numInst < fetchWidth) || !(fetchQueue[tid].size() < fetchQueueSize)) {
        auto &finish_event = *finishTranslationEvents[tid];
        if (finish_event.scheduled() && finish_event.getReq() != mem_req) {
            DPRINTF(FetchFault,
                    "fault, finish_event.getReq().addr=%#lx, "
                    "mem_req.addr=%#lx\n",
                    finish_event.getReq()->getVaddr(), mem_req->getVaddr());
            return;
        }
        assert(!finish_event.scheduled());
        finish_event.setFault(fault);
        finish_event.setReq(mem_req);
        cpu->schedule(finish_event, cpu->clockEdge(Cycles(1)));
        return;
    }

    DPRINTF(Fetch, "[tid:%i] Got back req with addr %#x but expected base addr %#x\n",
            tid, mem_req->getVaddr(), threads[tid].cacheReq.baseAddr);

    // Update new cache request status system
    updateCacheRequestStatusByRequest(tid, mem_req, AccessFailed);

    // Translation faulted, icache request won't be sent.
    const PCStateBase &fetch_pc = *threads[tid].fetchpc;
    const auto tea_psv = (cpu->getTea() || cpu->getDip()) ?
        threads[tid].cacheReq.takeTeaEvents(
            fetch_pc.instAddr(), fetch_pc.getFallThruPC() - fetch_pc.instAddr()) :
        0;
    threads[tid].cacheReq.reset();

    // Send the fault to commit.  This thread will not do anything
    // until commit handles the fault.  The only other way it can
    // wake up is if a squash comes along and changes the PC.

    DPRINTF(Fetch, "[tid:%i] Translation faulted, building noop.\n", tid);
    // We will use a nop in order to carry the fault.
    DynInstPtr instruction = buildInst(tid, nopStaticInstPtr, nullptr,
            fetch_pc, fetch_pc, false);
    if (cpu->getTea() || cpu->getDip()) {
        instruction->teaPsv = tea_psv;
    }
    instruction->setVersion(localSquashVer[tid]);
    instruction->setNotAnInst();

    instruction->setPredTarg(fetch_pc);
    instruction->fault = fault;
    std::unique_ptr<PCStateBase> next_pc(fetch_pc.clone());
    instruction->staticInst->advancePC(*next_pc);
    set(instruction->predPC, next_pc);

    wroteToTimeBuffer = true;

    DPRINTF(Activity, "Activity this cycle.\n");
    cpu->activityThisCycle();

    setThreadStatus(tid, TrapPending);
    setAllFetchStalls(tid, StallReason::TrapStall);

    DPRINTF(Fetch, "[tid:%i] Blocked, need to handle the trap.\n", tid);
    DPRINTF(Fetch, "[tid:%i] fault (%s) detected @ PC %s.\n",
            tid, fault->name(), *threads[tid].fetchpc);
}

void
Fetch::finishTranslation(const Fault &fault, const RequestPtr &mem_req,
                         bool delayed)
{
    ThreadID tid = cpu->contextToThread(mem_req->contextId());

    // For multi-cacheline fetch, use the stored base address
    // Both requests should use the same fetchBufferPC
    Addr fetchPC = threads[tid].cacheReq.baseAddr;

    assert(!cpu->switchedOut());

    // Wake up CPU if it was idle
    cpu->wakeCPU();

    DPRINTF(Fetch, "[tid:%i] Translation completed for addr %#lx\n",
            tid, mem_req->getVaddr());

    // Validate if this request should be processed
    if (!validateTranslationRequest(tid, mem_req)) {
        return;
    }

    if ((cpu->getTea() || cpu->getDip()) && delayed) {
        auto &request = threads[tid].cacheReq;
        request.teaPsv[request.findRequestIndex(mem_req)] |=
            TeaEvent::bit(TeaEvent::DR_TLB);
    }

    // Handle translation result
    if (fault == NoFault) {
        handleSuccessfulTranslation(tid, mem_req, fetchPC);
    } else {
        handleTranslationFault(tid, mem_req, fault);
    }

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

    // align PC to 2 bytes
    // This handles cases where PC might be odd due to speculative execution,
    // but no need to throw INST_ADDR_MISALIGNED fault here
    if (new_pc.instAddr() % 2 != 0) {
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

    // Clear the icache miss if it's outstanding.
    DPRINTF(Fetch, "[tid:%i] Squash: clear cacheReq, current fetchStatus[tid]=%d\n", tid, fetchStatus[tid]);

    // Cancel all active cache requests in new status system
    threads[tid].cacheReq.cancelAllRequests();
    DPRINTF(Fetch, "[tid:%i] Squash: cancelled all cache requests, status: %s\n",
            tid, threads[tid].cacheReq.getStatusSummary().c_str());

    // Reset the cache request after cancelling
    threads[tid].cacheReq.reset();
    pendingTraceSupplyValid[tid] = false;

    // Drop any retry packets that belong to this squashed thread.
    for (auto it = retryPkt.begin(); it != retryPkt.end();) {
        if (cpu->contextToThread((*it)->req->contextId()) == tid) {
            delete *it;
            it = retryPkt.erase(it);
        } else {
            ++it;
        }
    }
    if (retryPkt.empty()) {
        cacheBlocked = false;
    }

    if (squashInst && !squashInst->isControl()) {
        // csrrw satp need to flush all fetch targets
        threads[tid].valid = false;
    }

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

    // Force a new I-cache request for the next FTQ head after squash.
    threads[tid].valid = false;
    ftqEntryFetchedInsts[tid] = 0;

    if (traceFetch) {
        traceFetch->handleTraceSquash(tid, new_pc, squashInst, seqNum);
    }

    ++fetchStats.squashCycles;
}

void
Fetch::flushFetchBuffer()
{
    for (ThreadID i = 0; i < numThreads; ++i) {
        threads[i].valid = false;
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
    assert(new_pc.instAddr() % 2 == 0 && "squash PC should be 2-byte aligned");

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

    // Perform fetch operations and instruction delivery
    fetchAndProcessInstructions(status_change);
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

    // Fetch instructions from active threads
    for (threadFetched = 0; threadFetched < numFetchingThreads;
         threadFetched++) {
        // Fetch each of the actively fetching threads.
        fetch(status_change);
    }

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

    toDecode->fastFetchSize = 0;
    toDecode->fastFetchTid = InvalidThreadID;
    toDecode->fastFetchContinuation = false;
    toDecode->fastFetchMask.reset();
    toDecode->normalFetchMask.reset();
    toDecode->fastFetchRouted = false;
    toDecode->fastFetchEpoch = 0;
    toDecode->normalReadyCycle = cpu->curCycle() + normalDeliveryDelay;
    toDecode->fastFetchStopReason = FastFetchStopReason::None;
    toDecode->fastFetchBlockComplete = false;

    // Reset the number of instructions we've fetched
    numInst = 0;

    bool any_thread_active = false;
    for (int i = 0; i < numThreads; i++) {
        if (!enableFastFetchMaskRouting && fastFetchContinuing[i] &&
            (stallSig->blockFetch[i] || stallSig->blockDecode[i] ||
             !cpu->getDecode()->fastFetchBufferEmpty(i))) {
            DPRINTF(FastFetch,
                    "stop tid=%u reason=continuation-unavailable "
                    "fetch_blocked=%u decode_blocked=%u empty=%u\n",
                    i, stallSig->blockFetch[i], stallSig->blockDecode[i],
                    cpu->getDecode()->fastFetchBufferEmpty(i));
            clearFastFetchState(i);
        }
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

    for (ThreadID tid = 0; !enableFastFetchMaskRouting && tid < numThreads;
         ++tid) {
        if (fastFetchContinuing[tid]) {
            if (fetchQueue[tid].empty()) {
                continue;
            }
            if (fastFetchCandidates[tid].empty()) {
                if (fetchQueue[tid].front()->getFtqId() ==
                    fastFetchTargetId[tid]) {
                    DPRINTF(FastFetch,
                            "stop tid=%u reason=block-prefix-ended ftq=%llu\n",
                            tid, fastFetchTargetId[tid]);
                    clearFastFetchState(tid);
                    continue;
                }
                fastFetchReady[tid] = false;
                for (const auto &instruction : fetchQueue[tid]) {
                    collectFastFetchCandidate(instruction);
                    if (fastFetchReady[tid]) {
                        break;
                    }
                }
            }
            if (!fastFetchReady[tid] || fastFetchCandidates[tid].empty() ||
                fastFetchCandidates[tid].front() != fetchQueue[tid].front()) {
                DPRINTF(FastFetch,
                        "stop tid=%u reason=continuation-prefix ftq=%llu\n",
                        tid, fastFetchTargetId[tid]);
                clearFastFetchState(tid);
                continue;
            }
        }
        if (!fastFetchReady[tid] || stallSig->blockFetch[tid]) {
            continue;
        }
        const auto count = std::min<size_t>(fastFetchCandidates[tid].size(),
                                            decodeWidth);
        for (size_t i = 0; i < count; ++i) {
            toDecode->fastFetchInsts[i] = fastFetchCandidates[tid][i];
        }
        toDecode->fastFetchSize = count;
        toDecode->fastFetchTid = tid;
        toDecode->fastFetchContinuation = fastFetchContinuing[tid];
        fetchStats.fastFetchPublishedInsts += count;
        DPRINTF(FastFetch,
                "publish tid=%u ftq=%llu candidates=%u count=%u first=%llu "
                "continuation=%u\n",
                tid, fastFetchTargetId[tid], fastFetchCandidates[tid].size(),
                count, count ? fastFetchCandidates[tid].front()->seqNum : 0,
                fastFetchContinuing[tid]);
        if (count == 0 || !enableFastFetchContinuation) {
            clearFastFetchState(tid);
        } else {
            fastFetchCandidates[tid].erase(
                fastFetchCandidates[tid].begin(),
                fastFetchCandidates[tid].begin() + count);
            fastFetchContinuing[tid] = true;
        }
        break;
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

        if (enableFastFetch && enableFastFetchMaskRouting &&
            enableFastFetchOnEmpty && !fastFetchPending[tid] && !insts.empty() &&
            fetchStatus[tid] == Running && !redirectPending[tid] &&
            !cpu->isDraining() && cpu->getDecode()->canStartEmptyFastFetch(tid)) {
            armFastFetch(tid, true);
        }
        const bool first_fast = enableFastFetchMaskRouting && !insts.empty() &&
                                prepareFastFetchMask(insts.front());
        const bool split_block = first_fast;
        const auto packet_block = insts.empty() ? 0 : insts.front()->getFtqId();
        if (enableFastFetchMaskRouting) {
            toDecode->fastFetchEpoch = fastFetchEpoch[tid];
            toDecode->fastFetchTid = tid;
            toDecode->fastFetchContinuation = fastFetchContinuing[tid];
        }
        while (!insts.empty() && thread_insts < decodeWidth &&
               (!split_block || insts.front()->getFtqId() == packet_block)) {
            assert(toDecode->size < MaxWidth);
            const auto &inst = insts.front();
            if (enableFastFetchMaskRouting &&
                (thread_insts == 0 ? first_fast : prepareFastFetchMask(inst))) {
                toDecode->fastFetchMask.set(toDecode->size);
                ++toDecode->fastFetchSize;
                ++fetchStats.fastFetchPublishedInsts;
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
        if (enableFastFetchMaskRouting && thread_insts) {
            const auto &last = toDecode->insts[toDecode->size - 1];
            toDecode->fastFetchBlockComplete =
                last->pcState().getFallThruPC() >= last->getFetchBlockEndPC() ||
                (last->isControl() && last->readPredTaken()) ||
                (!insts.empty() && insts.front()->getFtqId() != packet_block);
            DPRINTF(FastFetch,
                    "packet tid=%u epoch=%llu ftq=%llu size=%u mask=%#llx "
                    "ready=%llu complete=%u reason=%u continuation=%u\n",
                    tid, toDecode->fastFetchEpoch, packet_block, thread_insts,
                    toDecode->fastFetchMask.to_ullong(),
                    static_cast<uint64_t>(toDecode->normalReadyCycle),
                    toDecode->fastFetchBlockComplete,
                    static_cast<unsigned>(toDecode->fastFetchStopReason),
                    toDecode->fastFetchContinuation);
            if (toDecode->fastFetchSize) {
                fastFetchContinuing[tid] = true;
                if (!enableFastFetchContinuation) {
                    fastFetchPending[tid] = false;
                }
            }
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
            DPRINTF(FastFetch,
                    "resolve-input tid=%u seq=%llu pc=%#lx ftq=%llu "
                    "taken=%u target=%#lx early_redirect=%u cutoff=%llu "
                    "commit_squash=%u commit_cutoff=%llu\n",
                    tid, resolved.seqNum, resolved.branch.pc, resolved.ftqId,
                    resolved.taken, resolved.branch.target,
                    iewInfo.redirectPending,
                    iewInfo.redirectLastValidSeqNum,
                    fromCommit->commitInfo[tid].squash,
                    fromCommit->commitInfo[tid].doneSeqNum);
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
        DPRINTF(FastFetch, "resolve-update tid=%u ftq=%llu count=%u success=%u\n",
                tid, entry.ftqId, entry.events.size(), success);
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
    DPRINTF(FastFetch, "resolve-cutoff tid=%u seq=%llu queued=%u\n",
            tid, squashSeqNum, resolveQueue.size());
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

    const bool arm_fast_fetch =
        commit_info.squashCause == SquashCause::BranchMispredict ||
        commit_info.squashCause == SquashCause::MemOrderViolation ||
        commit_info.squashCause == SquashCause::ValuePrediction ||
        commit_info.squashCause == SquashCause::LongLatencyFlush;

    DPRINTF(FastFetch,
            "recovery tid=%u cause=%u seq=%llu pc=%#lx arm=%u\n",
            tid, static_cast<unsigned>(commit_info.squashCause),
            commit_info.doneSeqNum, commit_info.pc->instAddr(),
            enableFastFetch && arm_fast_fetch && !commit_info.isTrapSquash);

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
            dbpbtb->nonControlSquash(fromCommit->commitInfo[tid].squashedTargetId, nc_pc,
                                     0, tid, fromCommit->commitInfo[tid].squashedLoopIter);
        } else {
            DPRINTF(Fetch, "Dont squash dbq because no meaningful stream\n");
        }
    }

    if (arm_fast_fetch && !commit_info.isTrapSquash) {
        armFastFetch(tid);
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
                "clear tid=%u ftq=%llu ready=%u candidates=%u\n",
                tid, fastFetchTargetId[tid], fastFetchReady[tid],
                fastFetchCandidates[tid].size());
    }
    fastFetchPending[tid] = false;
    fastFetchEmptyEpoch[tid] = false;
    fastFetchReady[tid] = false;
    fastFetchContinuing[tid] = false;
    fastFetchTargetId[tid] = 0;
    fastFetchCandidates[tid].clear();
    fastFetchBlockInsts[tid] = 0;
    fastFetchBlockValid[tid] = false;
    fastFetchBlockStopped[tid] = false;
}

void
Fetch::armFastFetch(ThreadID tid, bool on_empty)
{
    if (on_empty) {
        fastFetchContinuing[tid] = false;
    } else {
        clearFastFetchState(tid);
    }
    if (enableFastFetchMaskRouting) {
        ++fastFetchEpoch[tid];
        panic_if(fastFetchEpoch[tid] == 0, "Fast fetch epoch overflow");
    }
    fastFetchPending[tid] = enableFastFetch;
    fastFetchEmptyEpoch[tid] = on_empty;
    if (on_empty) {
        ++fetchStats.fastFetchEmptyRearms;
        DPRINTF(FastFetch,
                "rearm-empty tid=%u epoch=%llu block=%llu block_valid=%u "
                "block_insts=%u stopped=%u\n",
                tid, fastFetchEpoch[tid], fastFetchMaskBlockId[tid],
                fastFetchBlockValid[tid], fastFetchBlockInsts[tid],
                fastFetchBlockStopped[tid]);
    } else {
        DPRINTF(FastFetch, "arm tid=%u enabled=%u bytes=%u epoch=%llu\n",
                tid, fastFetchPending[tid], fastFetchBytes, fastFetchEpoch[tid]);
    }
}

void
Fetch::collectFastFetchCandidate(const DynInstPtr &instruction)
{
    if (enableFastFetchMaskRouting || !enableFastFetch ||
        !fastFetchPending[instruction->threadNumber] ||
        fastFetchReady[instruction->threadNumber]) {
        return;
    }

    const ThreadID tid = instruction->threadNumber;
    const auto ftq_id = instruction->getFtqId();
    if (fastFetchCandidates[tid].empty()) {
        fastFetchTargetId[tid] = ftq_id;
    } else if (fastFetchTargetId[tid] != ftq_id) {
        fastFetchReady[tid] = true;
        DPRINTF(FastFetch, "stop tid=%u reason=next-block ftq=%llu next=%llu\n",
                tid, fastFetchTargetId[tid], ftq_id);
        return;
    }

    const Addr block_start = instruction->getFetchBlockStartPC();
    const Addr block_end = instruction->getFetchBlockEndPC();
    const Addr read_end = std::min(block_end, block_start + fastFetchBytes);
    const Addr inst_start = instruction->pcState().instAddr();
    const Addr inst_end = instruction->pcState().getFallThruPC();
    bool stop = instruction->faulted() || instruction->isVector() ||
                instruction->staticInst->isVectorConfig();
    const char *stop_reason = stop ? "fault-or-vector" : "none";

    if (!stop && (inst_start < block_start || inst_end > block_end ||
                  inst_end > read_end)) {
        stop = true;
        stop_reason = "window-boundary";
    }

    const Addr inst_bytes = inst_end - inst_start;
    if (!stop && instruction->readPredTaken() &&
        (!instruction->isControl() || inst_bytes == 4)) {
        stop = true;
        stop_reason = "predicted-taken";
    }

    if (!stop) {
        fastFetchCandidates[tid].push_back(instruction);
        ++fetchStats.fastFetchCandidateInsts;
        if ((instruction->isDirectCtrl() || instruction->isIndirectCtrl()) &&
            (!instruction->isCondCtrl() || instruction->readPredTaken())) {
            stop = true;
            stop_reason = "control";
        }
    }

    if (stop || inst_end >= read_end || inst_end >= block_end ||
        fastFetchCandidates[tid].size() >= MaxWidth) {
        fastFetchReady[tid] = true;
    }
    DPRINTF(FastFetch,
            "candidate tid=%u seq=%llu pc=%#lx end=%#lx ftq=%llu "
            "block=[%#lx,%#lx) window_end=%#lx taken=%u count=%u "
            "ready=%u stop=%s\n",
            tid, instruction->seqNum, inst_start, inst_end, ftq_id,
            block_start, block_end, read_end, instruction->readPredTaken(),
            fastFetchCandidates[tid].size(), fastFetchReady[tid], stop_reason);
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
    ++fetchStats.fastFetchCandidateInsts;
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
    predecodeStage0[tid].clear();
    predecodeStage1[tid].clear();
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
            instruction->seqNum, tid, instruction->getLoopIteration());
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
    fetchStats.fetchLineRequestsCreatedPerCycle.sample(
        2 * fetch_targets_started);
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

    Addr fetch_pc = this_pc.instAddr();

    // Check if fetch buffer is valid and contains this PC
    if (!threads[tid].valid) {
        DPRINTF(Fetch, "[tid:%i] Fetch buffer invalid, stalling on ICache\n", tid);
        return StallReason::IcacheStall;
    }

    // Check if the fetch buffer contains enough bytes for this instruction
    // We need at least 4 bytes to decode any RISC-V instruction (including compressed)
    if (fetch_pc < threads[tid].startPC ||
        fetch_pc + 4 > threads[tid].startPC + fetchBufferSize) {
        DPRINTF(Fetch, "[tid:%i] PC %#x outside fetch buffer range [%#x, %#x), stalling on ICache\n",
                tid, fetch_pc, threads[tid].startPC, threads[tid].startPC + fetchBufferSize);
        return StallReason::IcacheStall;
    }

    // Supply bytes to decoder - always provide 4 bytes for RISC-V
    auto *dec_ptr = decoder[tid];
    Addr offset_in_buffer = fetch_pc - threads[tid].startPC;
    memcpy(dec_ptr->moreBytesPtr(), threads[tid].data + offset_in_buffer, 4);

    DPRINTF(Fetch, "[tid:%i] Supplying 4 bytes from fetchBuffer at PC %#x (offset %d)\n",
            tid, fetch_pc, offset_in_buffer);

    // Call decoder with the actual instruction PC
    decoder[tid]->moreBytes(this_pc, fetch_pc);

    return StallReason::NoStall;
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
        staticInst = dec_ptr->decode(pc);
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

    o3::TraceInstruction traceForThisInst;
    if (isTraceMode()) {
        assert(traceFetch);
        traceFetch->bindPendingTraceMetadata(tid, instruction, pc, traceForThisInst);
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

    if (!fastFetchContinuing[tid]) {
        collectFastFetchCandidate(instruction);
    }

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
    DPRINTF(FetchVerbose, "FetchQue start dumping\n");
    for (auto it : fetchQueue[tid]) {
        DPRINTF(FetchVerbose, "inst: %s\n", it->staticInst->disassemble(it->pcState().instAddr()));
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
Fetch::traceInstructionBytesReady(
    ThreadID tid, Addr instruction_pc, unsigned instruction_size) const
{
    const auto &buffer = threads[tid];
    const auto &cache_req = buffer.cacheReq;
    if (!buffer.valid || instruction_size == 0 ||
        instruction_size > fetchBufferSize ||
        cache_req.getOverallStatus() != AccessComplete ||
        instruction_pc < buffer.startPC ||
        instruction_pc - buffer.startPC > fetchBufferSize - instruction_size) {
        return false;
    }

    // Require completed demand responses for every instruction byte, including
    // an instruction spanning two cache lines. Synthetic decoder bytes carry
    // instruction semantics, but must not manufacture cache supply readiness.
    for (unsigned offset = 0; offset < instruction_size; ++offset) {
        const Addr byte = instruction_pc + offset;
        bool covered = false;
        for (size_t index = 0; index < cache_req.requests.size(); ++index) {
            const auto &req = cache_req.requests[index];
            if (!req || !req->hasVaddr() ||
                index >= cache_req.requestStatus.size() ||
                cache_req.requestStatus[index] != AccessComplete) {
                continue;
            }
            const Addr begin = req->getVaddr();
            if (byte >= begin && byte - begin < req->getSize()) {
                covered = true;
                break;
            }
        }
        if (!covered) {
            return false;
        }
    }
    return true;
}

bool
Fetch::sendNextCacheRequest(ThreadID tid, const PCStateBase &pc_state) {
    if (threads[tid].valid) {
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
    const auto prediction = dbpbtb->ftqFetchBlock(tid);
    const Addr start_pc = prediction.startPC;
    const Addr current_pc = pc_state.instAddr();
    if (isTraceMode()) {
        panic_if(pendingTraceInstructionPc[tid] < prediction.startPC ||
                     pendingTraceInstructionPc[tid] >= prediction.endPC,
                 "Trace supply PC %#llx is outside FTQ range [%#llx, %#llx)",
                 static_cast<unsigned long long>(pendingTraceInstructionPc[tid]),
                 static_cast<unsigned long long>(prediction.startPC),
                 static_cast<unsigned long long>(prediction.endPC));
    }
    threads[tid].startPC = start_pc;

    if (current_pc < prediction.startPC ||
        current_pc >= prediction.endPC) {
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

    DPRINTF(Fetch, "[tid:%i] Issuing a pipelined I-cache access for new FSQ entry, "
                  "starting at PC %#x (endPC %#x; original PC %s)\n",
            tid, start_pc, prediction.endPC, pc_state);
    return fetchCacheLine(start_pc, tid, pc_state.instAddr());
}

void
Fetch::recvReqRetry()
{
    if (retryPkt.empty()) {
        // Access has been squashed since it was sent out.  Just clear
        // the cache being blocked.
        cacheBlocked = false;
        return;
    }
    assert(cacheBlocked);
    retryPendingIcacheRequests();
}

void
Fetch::retryPendingIcacheRequests()
{
    while (!retryPkt.empty()) {
        PacketPtr pkt = retryPkt.front();
        if (!icachePort.sendTimingReq(pkt)) {
            return;
        }

        const ThreadID tid = cpu->contextToThread(pkt->req->contextId());
        updateCacheRequestStatusByRequest(tid, pkt->req, CacheWaitResponse);
        ppFetchRequestSent->notify(pkt->req);
        retryPkt.erase(retryPkt.begin());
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
    return (cacheStatus == CacheIdle || cacheStatus == AccessComplete);
}

bool
Fetch::hasPendingCacheRequests(ThreadID tid) const
{
    // Check for any active cache operations (excluding terminal states)
    CacheRequestStatus overallStatus = threads[tid].cacheReq.getOverallStatus();
    return (overallStatus == TlbWait ||
            overallStatus == CacheWaitResponse ||
            overallStatus == CacheWaitRetry);
}

void
Fetch::setThreadStatus(ThreadID tid, ThreadStatus status)
{
    assert(tid < MaxThreads);

    ThreadStatus oldStatus = fetchStatus[tid];
    fetchStatus[tid] = status;
    DPRINTF(Fetch, "[tid:%d] setThreadStatus: %s -> %s\n", tid, fetchStatusStr[oldStatus], fetchStatusStr[status]);
}

void
Fetch::updateCacheRequestStatus(ThreadID tid, size_t reqIndex,
                               CacheRequestStatus status)
{
    assert(tid < MaxThreads);
    assert(reqIndex < threads[tid].cacheReq.requestStatus.size());

    DPRINTF(Fetch, "[tid:%d] updateCacheRequestStatus[%d]: %d -> %d\n",
            tid, reqIndex, threads[tid].cacheReq.requestStatus[reqIndex], status);

    threads[tid].cacheReq.requestStatus[reqIndex] = status;
}

void
Fetch::updateCacheRequestStatusByRequest(ThreadID tid, const RequestPtr& req,
                                        CacheRequestStatus status)
{
    assert(tid < MaxThreads);

    size_t reqIndex = threads[tid].cacheReq.findRequestIndex(req);
    if (reqIndex != SIZE_MAX) {
        updateCacheRequestStatus(tid, reqIndex, status);
    } else {
        warn("Cannot find req %#x for status update to %d\n", req->getVaddr(), status);
    }
}

void
Fetch::cancelAllCacheRequests(ThreadID tid)
{
    assert(tid < MaxThreads);

    DPRINTF(Fetch, "[tid:%d] cancelAllCacheRequests: status before cancel: %s\n",
            tid, threads[tid].cacheReq.getStatusSummary().c_str());

    // Cancel all cache requests
    threads[tid].cacheReq.cancelAllRequests();

    DPRINTF(Fetch, "[tid:%d] cancelAllCacheRequests: status after cancel: %s\n",
            tid, threads[tid].cacheReq.getStatusSummary().c_str());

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
