#include "cpu/pred/btb/decoupled_bpred.hh"

#include <algorithm>
#include <array>
#include <cassert>
#include <utility>

#include "cpu/o3/bpu_update.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/trace/TraceBranchTruth.hh"
#include "cpu/pred/btb/btb_tage_ub.hh"
#include "cpu/pred/btb/folded_hist.hh"
#include "cpu/thread_context.hh"
#include "debug/BTB.hh"
#include "debug/DecoupleBPHist.hh"
#include "debug/Override.hh"
#include "debug/Profiling.hh"
#include "sim/core.hh"

namespace gem5
{
namespace branch_prediction
{
namespace btb_pred
{

void
DecoupledBPUWithBTB::consumeFetchTarget(unsigned fetched_inst_num, ThreadID tid)
{
    auto &target = ftq.fetching(tid);
    target.fetchInstNum = fetched_inst_num;
    target.fetchTick = curTick();
    ftq.finishTarget(tid);
}

DecoupledBPUWithBTB::DecoupledBPUWithBTB(const DecoupledBPUWithBTBParams &p)
    : BPredUnit(p),

      numPredictingThreads(p.smtNumPredictingThreads),
      predictWidth(p.predictWidth),
      maxInstsNum(p.predictWidth / 2),
      historyBits(p.maxHistLen),
      ubtb(p.ubtb),
      abtb(p.abtb),
      mbtb(p.mbtb),
      microtage(p.microtage),
      pairtage(p.pairtage),
      tage(p.tage),
      ittage(p.ittage),
      mgsc(p.mgsc),
      ras(p.ras),
      bpDBSwitches(p.bpDBSwitches),
      numStages(p.numStages),
      ftqEntries(p.ftq_size),
      ftqMode(p.smtFTQMode),
      ftqPolicy(p.smtFTQPolicy),
      smtFTQThreshold(p.smtFTQThreshold),
      ftq(p.numThreads, p.ftq_size),
      resolveBlockThreshold(p.resolveBlockThreshold),
      enableH2PTable(p.enable_h2p_table),
      enableH2PWeakConfidence(p.enable_h2p_weak_confidence),
      enableH2PProviderFilter(p.enable_h2p_provider_filter),
      h2pMinProviderTable(p.h2p_min_provider_table),
      h2pAgeInsts(p.h2p_age_insts),
      h2pTable(p.h2p_table_entries, p.h2p_table_line_bytes, p.h2p_table_ways,
               p.h2p_branches_per_entry, p.h2p_counter_bits,
               p.h2p_counter_threshold),
      h2pAgeRemaining(p.h2p_age_insts),
      twoTakenMaxRunAhead(p.twoTakenMaxRunAhead),
      twoTakenFilterIndirectCallsAndReturns(
          p.twoTakenFilterIndirectCallsAndReturns),
      dbpBtbStats(this, p.numStages, p.ftq_size, p.predictWidth, maxInstsNum, p.numThreads),
      twoTakenStats(this),
      profiler(p.enableBpuProfiler
                   ? std::make_unique<BPUProfiler>(name(), maxInstsNum)
                   : nullptr)
{
    panic_if(enableH2PTable && h2pAgeInsts == 0,
             "H2P counter aging period must be non-zero when enabled");
    panic_if(numPredictingThreads == 0 ||
             numPredictingThreads > numThreads ||
             numPredictingThreads > 2,
             "smtNumPredictingThreads (%u) must be in [1, min(2, "
             "numThreads (%u))]",
             numPredictingThreads, numThreads);
    panic_if(numPredictingThreads > 1 && pairtage->isEnabled(),
             "PairTAGE does not support concurrent SMT predictions yet; "
             "disable PairTAGE or set smtNumPredictingThreads to one");
    panic_if(ftqMode == SMTFTQMode::Shared &&
             ftqPolicy == SMTFTQPolicy::Threshold &&
             smtFTQThreshold > ftqEntries,
             "SMT FTQ threshold (%u) exceeds total FTQ entries (%u)",
             smtFTQThreshold, ftqEntries);

    if (bpDBSwitches.size() > 0) {
        initDB();
    }
    bpType = DecoupledBTBType;
    // Only add enabled components to the list
    if (ubtb->isEnabled()) components.push_back(ubtb);
    if (abtb->isEnabled()) components.push_back(abtb);
    if (microtage->isEnabled()) components.push_back(microtage);
    if (pairtage->isEnabled()) components.push_back(pairtage);
    if (mbtb->isEnabled()) components.push_back(mbtb);
    if (tage->isEnabled()) components.push_back(tage);
    if (ras->isEnabled()) components.push_back(ras);
    if (ittage->isEnabled()) components.push_back(ittage);
    if (mgsc->isEnabled()) components.push_back(mgsc);
    numComponents = components.size();
    for (int i = 0; i < numComponents; i++) {
        components[i]->setComponentIdx(i);
        if (components[i]->hasDB) {
            bool enableDB = checkGivenSwitch(bpDBSwitches, components[i]->dbName);
            if (enableDB) {
                components[i]->enableDB = true;
                components[i]->setDB(&bpdb);
                components[i]->setTrace();
                removeGivenSwitch(bpDBSwitches, components[i]->dbName);
                someDBenabled = true;
            }
        }
    }
    if (microtage->isEnabled()) {
        microtage->setAbtbComponentIdx(abtb->isEnabled() ?
                                       abtb->getComponentIdx() : -1);
    }
    if (bpDBSwitches.size() > 0) {
        warn("bpDBSwitches contains unknown switches\n");
        printf("unknown switches: ");
        for (auto it = bpDBSwitches.begin(); it != bpDBSwitches.end(); it++) {
            printf("%s ", it->c_str());
        }
        printf("\n");
    }

    historyManagers.reserve(numThreads);
    resolveDequeueFailCounters.assign(numThreads, 0);
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        historyManagers.emplace_back(16);
    }

    for (int tid=0;tid<numThreads; tid++) {
        auto& thread = threads[tid];

        thread.s0PC = 0x80000000;
        thread.predsOfEachStage.resize(numStages);
        for (unsigned i = 0; i < numStages; i++) {
            thread.predsOfEachStage[i].predSource = i;
        }
        thread.s0History.resize(historyBits, 0);
        thread.s0PHistory.resize(historyBits, 0);
        thread.s0BwHistory.resize(historyBits, 0);
        // Leave the vector empty when no consumer needs speculative
        // local history. Fetch targets then copy an empty vector too.
        if (mgsc->isEnabled() && mgsc->needsLocalHistory()) {
            thread.s0LHistory.resize(mgsc->getNumEntriesFirstLocalHistories());
            for (auto &history : thread.s0LHistory)
                history.resize(historyBits, 0);
        }
        thread.commitHistory.resize(historyBits, 0);
        thread.squashing = true;
    }

    registerExitCallback([this]() {
        this->dumpStats();
    });
}

bool
DecoupledBPUWithBTB::sharedFTQMode() const
{
    return ftqMode == SMTFTQMode::Shared;
}

unsigned
DecoupledBPUWithBTB::activeFTQThreads() const
{
    if (!sharedFTQMode()) {
        return 1;
    }

    if (!cpu) {
        return std::max(1u, numThreads);
    }

    return std::max(1, cpu->numActiveThreads());
}

unsigned
DecoupledBPUWithBTB::totalFTQEntries() const
{
    unsigned total = 0;
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        total += ftq.size(tid);
    }
    return total;
}

unsigned
DecoupledBPUWithBTB::sharedFTQAllocation(unsigned entries) const
{
    const unsigned active_threads = activeFTQThreads();

    switch (ftqPolicy) {
      case SMTFTQPolicy::Dynamic:
        return entries;
      case SMTFTQPolicy::Partitioned:
        return entries / active_threads;
      case SMTFTQPolicy::Threshold:
        return active_threads == 1 ? entries : std::min(entries, smtFTQThreshold);
      default:
        panic("Invalid SMT FTQ sharing policy");
    }
}

unsigned
DecoupledBPUWithBTB::logicalMaxFTQEntries(ThreadID tid) const
{
    if (!sharedFTQMode()) {
        return ftqEntries;
    }

    return sharedFTQAllocation(ftqEntries);
}

unsigned
DecoupledBPUWithBTB::logicalFreeFTQEntries(ThreadID tid) const
{
    const unsigned local_max = logicalMaxFTQEntries(tid);
    const unsigned local_used = ftq.size(tid);
    const unsigned local_free = local_used >= local_max ? 0 : local_max - local_used;

    if (!sharedFTQMode()) {
        return local_free;
    }

    const unsigned total_used = totalFTQEntries();
    const unsigned shared_free = total_used >= ftqEntries ? 0 : ftqEntries - total_used;
    return std::min(local_free, shared_free);
}

bool
DecoupledBPUWithBTB::ftqFull(ThreadID tid) const
{
    return logicalFreeFTQEntries(tid) == 0;
}

bool
DecoupledBPUWithBTB::isThreadActive(ThreadID tid) const
{
    if (!cpu) {
        return true;
    }

    auto *tc = cpu->getContext(tid);
    return tc && tc->status() == gem5::ThreadContext::Active;
}

bool
DecoupledBPUWithBTB::canStartPrediction(ThreadID tid) const
{
    const auto &thread = threads[tid];
    return isThreadActive(tid) &&
           !thread.squashing &&
           !thread.redirectPending &&
           !thread.validprediction &&
           !ftqFull(tid);
}

std::vector<ThreadID>
DecoupledBPUWithBTB::scheduleThreads()
{
    std::vector<ThreadID> scheduled;
    scheduled.reserve(numPredictingThreads);

    for (ThreadID offset = 0; offset < numThreads; ++offset) {
        const ThreadID tid = (nextPredictTid + offset) % numThreads;

        if (!isThreadActive(tid)) {
            continue;
        }

        if (!canStartPrediction(tid)) {
            dbpBtbStats.scheduleIneligibleThreadSkips++;
            if (threads[tid].redirectPending) {
                dbpBtbStats.redirectPendingPredictionSkips++;
            }
            continue;
        }

        scheduled.push_back(tid);
        if (scheduled.size() == numPredictingThreads) {
            break;
        }
    }

    if (scheduled.empty()) {
        dbpBtbStats.scheduleNoEligibleThread++;
    } else {
        nextPredictTid = (scheduled.back() + 1) % numThreads;
    }

    return scheduled;
}


void
DecoupledBPUWithBTB::tick()
{
    DPRINTF(Override, "DecoupledBPUWithBTB::tick()\n");

    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        threads[tid].consumedOverrideBubbleThisTick = false;
        threads[tid].blockedForUpdateThisTick = false;
    }

    const auto scheduledTids = scheduleThreads();
    bool anyActiveThread = false;
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        if (isThreadActive(tid)) {
            anyActiveThread = true;
            break;
        }
    }
    if (!anyActiveThread) {
        return;
    }

    // On squash, reset state if there was a valid prediction.
    for (int tid = 0; tid < numThreads; tid++) {
        if (threads[tid].squashing) {
            threads[tid].validprediction = false;
            threads[tid].numOverrideBubbles = 0;
            threads[tid].nextPredictionAfterSquash = true;
            tage->dryRunCycle(threads[tid].s0PC);
            DPRINTF(Override, "Squashing, BPU state updated.\n");
            threads[tid].squashing = false;
        }
    }

    unsigned predictionsStarted = 0;
    for (const ThreadID tid : scheduledTids) {
        if (threads[tid].blockPredictionPending) {
            DPRINTF(Override, "Prediction blocked to prioritize resolve update\n");
            dbpBtbStats.predictionBlockedForUpdate++;
            threads[tid].blockedForUpdateThisTick = true;
            threads[tid].blockPredictionPending = false;
        } else {
            requestNewPrediction(tid);
            predictionsStarted++;
            dbpBtbStats.predictionsStartedByThread[tid]++;
        }
    }
    dbpBtbStats.predictionsStartedPerCycle.sample(predictionsStarted);

    for (int tid = 0; tid < numThreads; tid++) {
        processNewPrediction(tid);

        // Decrement override bubbles counter
        auto& numOverrideBubbles = threads[tid].numOverrideBubbles;
        if (numOverrideBubbles > 0) {
            numOverrideBubbles--;
            dbpBtbStats.overrideBubbleNum++;
            threads[tid].consumedOverrideBubbleThisTick = true;
            DPRINTF(Override, "Consuming override bubble, %d remaining\n", numOverrideBubbles);
        }
    }

    DPRINTF(Override, "Prediction cycle complete\n");
}

/**
 * @brief Requests new predictions from predictor components
 *
 * If no prediction is in progress and FSQ has space, requests new predictions
 * from each predictor component by sending the current PC and history
 */
void
DecoupledBPUWithBTB::requestNewPrediction(ThreadID tid)
{
    auto& thread = threads[tid];
    auto& predsOfEachStage = threads[tid].predsOfEachStage;

    DPRINTF(Override, "Requesting new prediction for PC %#lx\n", thread.s0PC);

    // Reset all stage-local prediction fields before components fill them.
    clearPreds(tid);
    for (int i = 0; i < numStages; i++) {
        predsOfEachStage[i].tid = tid;
        predsOfEachStage[i].bbStart = thread.s0PC;
        predsOfEachStage[i].predSource = i;
    }

    // S1 always has the default fallthrough, even if all BTBs are disabled.
    predsOfEachStage[0].valid = true;

    // Query each predictor component with current PC and history
    for (int i = 0; i < numComponents; i++) {
        const auto &lookupHistory =
            components[i] == abtb ? thread.s0PHistory : thread.s0History;
        components[i]->putPCHistory(thread.s0PC, lookupHistory,
                                    predsOfEachStage);
    }

    generateFinalPredAndCreateBubbles(tid);

    DPRINTF(Override, "Generating final prediction for PC %#lx\n", thread.s0PC);

    threads[tid].validprediction = true;
}

// Select a stage prediction and account for overrides of earlier stages.
void
DecoupledBPUWithBTB::generateFinalPredAndCreateBubbles(ThreadID tid)
{
    DPRINTF(Override, "In generateFinalPredAndCreateBubbles().\n");

    auto& predsOfEachStage = threads[tid].predsOfEachStage;
    auto& finalPred = threads[tid].finalPred;

    // 1. Debug output: dump predictions from all stages
    for (int i = 0; i < numStages; i++) {
        printFullBTBPrediction(predsOfEachStage[i]);
    }

    // 2. Select the most accurate prediction (prioritize later stages)
    // S1 supplies a valid fallthrough when no later stage has a result.
    FullBTBPrediction *chosenPrediction = &predsOfEachStage[0];

    // Search from last stage to first for valid predictions
    for (int i = (int)numStages - 1; i >= 0; i--) {
        if (predsOfEachStage[i].valid) {
            chosenPrediction = &predsOfEachStage[i];
            DPRINTF(Override, "Selected prediction from stage %d\n", i);
            break;
        }
    }

    // Store the chosen prediction as our final prediction
    finalPred = *chosenPrediction;

    setPredictionSources(tid);

    // 3. Calculate override bubbles needed for pipeline consistency
    // Override bubbles are needed when earlier stages predict differently from later stages
    unsigned first_hit_stage = 0;
    OverrideReason overrideReason = OverrideReason::NO_OVERRIDE;

    // Find first stage that matches the chosen prediction
    while (first_hit_stage < numStages - 1) {
        auto [matches, reason] = predsOfEachStage[first_hit_stage].match(*chosenPrediction, predictWidth);
        if (matches) {
            break;
        }
        first_hit_stage++;
        overrideReason = reason;
    }

    fastTrainPredictors(tid);

    // 4. Record override bubbles and update statistics
    if (first_hit_stage > 0) {
        dbpBtbStats.overrideCount++;
        if (finalPred.s1Source == ubtb->getComponentIdx()) {
            ubtb->recordS1OverrideDetail(overrideReason,
                                         abtb->lastPredHasEntries(tid),
                                         threads[tid].nextPredictionAfterSquash);
        }
    }

    // 5. Finalize prediction process
    finalPred.predSource = first_hit_stage;
    finalPred.overrideReason = overrideReason;

    // Debug output for final prediction
    printFullBTBPrediction(finalPred);
    dbpBtbStats.predsOfEachStage[first_hit_stage]++;

    // Clear stage predictions for next cycle
    clearPreds(tid);

    DPRINTF(Override, "Prediction complete: override bubbles=%d\n", first_hit_stage);
    threads[tid].numOverrideBubbles = first_hit_stage;
}

int
DecoupledBPUWithBTB::selectS3Source(
    ThreadID tid, const FullBTBPrediction &pred,
    bool use_live_dynamic_meta) const
{
    const auto taken_entry = pred.getTakenEntry();
    if (!taken_entry.valid)
        return -1;
    const auto &br = taken_entry.branch;
    if (br.isReturn && ras->isEnabled())
        return ras->getComponentIdx();
    if (use_live_dynamic_meta && br.isIndirect && !br.isReturn &&
        ittage->hitAtPc(tid, br.pc)) {
        return ittage->getComponentIdx();
    }
    if (br.isCond) {
        if (use_live_dynamic_meta && mgsc->usedSc(tid, br.pc))
            return mgsc->getComponentIdx();
        if (tage->isEnabled())
            return tage->getComponentIdx();
    }
    return mbtb->isEnabled() ? mbtb->getComponentIdx() : -1;
}

void
DecoupledBPUWithBTB::setPredictionSources(ThreadID tid)
{
    const auto &predsOfEachStage = threads[tid].predsOfEachStage;
    auto &finalPred = threads[tid].finalPred;

    // Source accounting uses saved base directions, not final taken bits.
    finalPred.s1Source = -1; // Fallthrough
    finalPred.s3Source = -1;

    if (predsOfEachStage[0].btbEntries.size() != 0) {
        for (const auto &entry : predsOfEachStage[0].btbEntries) {
            if (entry.branch.isIndirect || entry.branch.isDirect || entry.baseTaken) {
                finalPred.s1Source = entry.source;
                break;
            }
        }
    }

    finalPred.s3Source = selectS3Source(tid, finalPred, true);
}

void
DecoupledBPUWithBTB::fastTrainPredictors(ThreadID tid)
{
    auto &s3Pred = threads[tid].predsOfEachStage[numStages - 1];

    if (!s3Pred.valid) {
        return;
    }

    // Match RTL fastTrain: every valid S3 prediction is broadcast to the S1
    // predictors, even when the final result is fallthrough.
    if (ubtb->isEnabled()) {
        ubtb->updateUsingS3Pred(s3Pred);
    }
    if (abtb->isEnabled() && !ftq.empty(tid)) {
        auto previous_block_startpc = ftq.back(tid).startPC;
        abtb->updateUsingS3Pred(s3Pred, previous_block_startpc);
    } else if (abtb->isEnabled()) {
        abtb->updateUsingS3Pred(s3Pred, 0);
    }
    if (microtage->isEnabled()) {
        microtage->updateUsingS3Pred(s3Pred);
    }
    if (pairtage->isEnabled()) {
        pairtage->updateUsingS3Pred(s3Pred);
    }
}

// This function enqueues an FTQ entry and updates s0PC and s0History.
void
DecoupledBPUWithBTB::processNewPrediction(ThreadID tid)
{

    // Check if a prediction is available to enqueue
    if (!threads[tid].validprediction) {
        DPRINTF(Override, "No prediction available to enqueue into FTQ\n");
        return;
    }

    // Check for override bubbles
    // When higher stages override lower stages, bubbles are needed for pipeline consistency
    if (threads[tid].numOverrideBubbles > 0) {
        DPRINTF(Override, "Waiting for %u override bubbles before enqueuing\n", threads[tid].numOverrideBubbles);
        return;
    }

    // Monitor FTQ occupancy for statistics.
    dbpBtbStats.ftqEntryDist.sample(ftq.size(tid), 1);
    if (ftqFull(tid)) {
        dbpBtbStats.ftqFullCannotEnq++;
        DPRINTF(Override, "FTQ is full (%lu entries)\n", ftq.size(tid));
        return;
    }

    auto& s0PC = threads[tid].s0PC;

    // Validate PC value
    if (s0PC == MaxAddr) {
        DPRINTF(DecoupleBP, "Invalid PC value %#lx, cannot make prediction\n", s0PC);
        return;
    }

    DPRINTF(DecoupleBP, "Creating new prediction for PC %#lx\n", s0PC);

    enqueuePrediction(tid, threads[tid].finalPred);
    threads[tid].nextPredictionAfterSquash = false;
    threads[tid].validprediction = false;

    // Record the first block before attempting the second one.
    DPRINTF(DecoupleBP, "Inserted fetch target %lu starting at PC %#lx\n",
            ftq.backId(tid), ftq.back(tid).startPC);

    printTarget(ftq.back(tid));
    dbpBtbStats.ftqEntryEnqueued++;

    if (!pairtage->isEnabled()) {
        return;
    }
    if (pairtage->isFirstPhase(tid)) {
        twoTakenStats.firstblockEnqueued++;
        enqueueSecondBlock(tid);
    } else {
        recordTwoTakenBlockEnqueue(ftq.back(tid),
                                  TwoTakenBlockKind::OrdinarySecond);
    }
}

void
DecoupledBPUWithBTB::enqueueSecondBlock(ThreadID tid)
{
    auto &thread = threads[tid];

    // Only a first block the final prediction agrees with may carry a
    // second block: an overridden one drops it, as the RTL flushes both
    if (thread.finalPred.predSource != 0) {
        return;
    }

    FullBTBPrediction secondPred;
    secondPred.tid = tid;
    secondPred.bbStart = thread.s0PC;
    secondPred.predTick = thread.finalPred.predTick;
    secondPred.predSource = 0;
    secondPred.overrideReason = OverrideReason::NO_OVERRIDE;
    secondPred.s1Source = pairtage->getComponentIdx();
    secondPred.s3Source = -1;
    if (!pairtage->getSecondBlock(tid, secondPred)) {
        return;
    }

    // Enqueue the second block only if the FTQ needs it and has room.
    assert(ftq.fetchId(tid) <= ftq.backId(tid) + 1);
    const unsigned runAhead = ftq.backId(tid) + 1 - ftq.fetchId(tid);
    if ((twoTakenMaxRunAhead && runAhead > twoTakenMaxRunAhead) ||
        ftqFull(tid)) {
        twoTakenStats.secondBlockFtqBlocked++;
        return;
    }

    // Leave these target predictions to RAS and ITTAGE in the normal phase.
    if (twoTakenFilterIndirectCallsAndReturns && !secondPred.btbEntries.empty()) {
        const auto &branch = secondPred.btbEntries.front().branch;
        if (branch.isReturn || (branch.isIndirect && branch.isCall)) {
            twoTakenStats.secondBlockTypeFiltered++;
            return;
        }
    }

    secondPred.s3Source = selectS3Source(tid, secondPred, false);

    // Every component records the meta the second block recovers from
    for (int i = 0; i < numComponents; ++i) {
        const auto &lookupHistory =
            components[i] == abtb ? thread.s0PHistory : thread.s0History;
        components[i]->refreshPredictionMeta(thread.s0PC, lookupHistory,
                                             secondPred);
    }

    // TODO: Currently the ABTB's ahead history is not updated for the second
    // which maybe a expected behavior due to the physical timing constraints.
    recordTwoTakenBlockEnqueue(ftq.back(tid), TwoTakenBlockKind::TwoTakenFirst);
    enqueuePrediction(tid, secondPred);
    ftq.back(tid).isTwoTakenBlock = true;
    recordTwoTakenBlockEnqueue(ftq.back(tid), TwoTakenBlockKind::TwoTakenSecond);
    DPRINTF(DecoupleBP, "Inserted second block %lu starting at PC %#lx\n",
            ftq.backId(tid), ftq.back(tid).startPC);
    printTarget(ftq.back(tid));
    dbpBtbStats.ftqEntryEnqueued++;
    twoTakenStats.secondBlockEnqueued++;
}

/** Build branch identity, preferring trace facts over static decode. */
BranchInfo
DecoupledBPUWithBTB::makeBranchInfo(Addr control_pc, Addr target_pc,
                                    const DynInstPtr &inst,
                                    const StaticInstPtr &static_inst,
                                    unsigned inst_size) const
{
    assert(static_inst || inst);
    const auto &base_inst = static_inst ? static_inst : inst->staticInst;
    BranchInfo info(control_pc, target_pc, base_inst, inst_size);
    if (inst && inst->hasTraceBranchInfo()) {
        // Anchored rule (TraceBranchTruth.hh; guards the b5fefebcef
        // port-gap): trace metadata wins over static-decode classification.
        o3::TraceBranchTruth::applyTraceClassification(
            info, o3::TraceBranchTruth::factsFrom(*inst));
    }
    return info;
}

/**
 * Recover shared predictor state. A control branch is supplied only when the
 * caller has a static instruction; otherwise retain the FTQ prediction.
 */
void
DecoupledBPUWithBTB::handleSquash(
    ThreadID tid, unsigned target_id,
    SquashType squash_type,
    const PCStateBase &squash_pc,
    Addr redirect_pc,
    bool is_conditional,
    bool actually_taken,
    const BranchInfo *control_branch,
    const std::vector<BranchOutcome> *trap_committed_branches)
{
    // Set squashing state
    threads[tid].squashing = true;
    threads[tid].consumedOverrideBubbleThisTick = false;
    threads[tid].redirectPending = false;

    // Find the target being squashed
    if (!ftq.hasTarget(target_id, tid)) {
        DPRINTF(DecoupleBP,
                "Ignore squash for tid %u on missing FTQ target %u; "
                "recovering predictor state from redirect PC %#lx\n",
                tid, target_id, redirect_pc);
        traceFetchBlocks(tid, ftq.frontId(tid), ftq.backId(tid), true);
        ftq.clear(tid);
        clearPreds(tid);
        threads[tid].validprediction = false;
        threads[tid].s0PC = redirect_pc;
        return;
    }

    // Get reference to the target
    auto &target = ftq.get(target_id, tid);

    BranchInfo recovery_branch = target.predBranchInfo;
    if (squash_type == SQUASH_CTRL && control_branch) {
        recovery_branch = *control_branch;
    }

    // Remove targets after the squashed one
    traceFetchBlocks(tid, target_id + 1, ftq.backId(tid), true);
    ftq.squashAfter(target_id, tid);

    const auto &recovery_target = ftq.get(target_id, tid);
    DirectionHistoryUpdate ghist_update;
    DirectionHistoryUpdate bwhist_update;
    PathHistoryUpdate phist_update;
    bool recovery_taken = actually_taken;
    if (squash_type == SQUASH_TRAP) {
        // Replay only branches that actually committed in target_id before
        // the trap; never fold the trap handler redirect_pc into history.
        // DirectionFoldedHist::update() caps shifts at 16, so blocks with >16
        // committed RVC conditional branches clamp shamt to keep all folded
        // and architectural histories synchronized.
        constexpr int max_dir_shamt = 16;
        recovery_branch = BranchInfo();
        recovery_taken = false;
        if (trap_committed_branches) {
            for (const auto &outcome : *trap_committed_branches) {
                assert(outcome.tid == tid && outcome.ftqId == target_id);
                if (outcome.branch.isCond) {
                    if (ghist_update.shamt < max_dir_shamt) {
                        ghist_update.shamt++;
                    }
                    if (outcome.taken) {
                        ghist_update.taken = true;
                    }
                }
                if (outcome.taken) {
                    phist_update.taken = true;
                    phist_update.pc = outcome.branch.pc;
                    phist_update.target = outcome.branch.target;
                    recovery_branch = outcome.branch;
                    recovery_taken = true;
                    break;
                }
            }
        }
        bwhist_update = ghist_update;
        if (bwhist_update.taken) {
            bwhist_update.taken = recovery_branch.target < recovery_branch.pc;
        }
    } else {
        ghist_update = recovery_target.getGHistUpdateDuringSquash(
            squash_pc.instAddr(), is_conditional, actually_taken);
        bwhist_update = recovery_target.getBwHistUpdateDuringSquash(
            squash_pc.instAddr(), is_conditional, actually_taken, redirect_pc);
        phist_update.taken =
            actually_taken && recovery_branch.pc == squash_pc.instAddr();
        if (phist_update.taken) {
            phist_update.pc = squash_pc.instAddr();
            phist_update.target = redirect_pc;
        }
    }
    const HistoryRecoveryContext recovery_context(recovery_target);

    // Recover history using the extracted function
    recoverHistoryForSquash(
        recovery_context, target_id, ghist_update, bwhist_update,
        phist_update, recovery_branch, recovery_taken, squash_type);

    // Clear predictions for next cycle
    clearPreds(tid);

    // Update PC and target ID
    threads[tid].s0PC = redirect_pc;

    DPRINTF(DecoupleBP,
            "After squash, ftqId(next alloc)=%lu, fetchHeadFtqId=%lu, s0pc=%#lx\n",
            ftq.backId(tid) + 1, ftq.frontId(tid), redirect_pc);
}

DecoupledBPUWithBTB::BpuBlameSource
DecoupledBPUWithBTB::classifyControlRedirectBlame(
    const DynInstPtr &inst, bool actually_taken) const
{
    if (!inst || !inst->staticInst)
        return BpuBlameSource::BTB;
    const ThreadID tid = inst->threadNumber;
    const FetchTargetId target_id = inst->getFtqId();
    if (!ftq.hasTarget(target_id, tid))
        return BpuBlameSource::BTB;
    const auto &entry = ftq.get(target_id, tid);
    const BranchInfo actualBranch = makeBranchInfo(
        inst->pcState().instAddr(), 0, inst, inst->staticInst,
        inst->getInstBytes());
    return classifyS3WrongSource(entry, actualBranch, actually_taken);
}

void
DecoupledBPUWithBTB::controlSquash(unsigned target_id,
                            const PCStateBase &control_pc,
                            const PCStateBase &corr_target,
                            const DynInstPtr &inst,
                            const StaticInstPtr &static_inst,
                            unsigned control_inst_size, bool actually_taken,
                            const InstSeqNum &seq, ThreadID tid,
                            const unsigned &currentLoopIter, const bool fromCommit,
                            bool fromPredecode, const bool trustTargetPc)
{
    // Classify the recovery request before checking the FTQ target.  A
    // request without a target is still a request from the corresponding
    // recovery owner and must remain visible in the source statistics.
    if (fromPredecode) {
        dbpBtbStats.controlSquashFromPredecode++;
    } else if (fromCommit) {
        dbpBtbStats.controlSquashFromCommit++;
        auto branchClass = inst ? classifyBranch(inst) : classifyBranch(static_inst);
        addControlSquashCommitStat(branchClass);
    } else {
        dbpBtbStats.controlSquashFromDecode++;
    }

    // Get branch type information
    auto squashBranchInfo = makeBranchInfo(
        control_pc.instAddr(), corr_target.instAddr(), inst, static_inst,
        control_inst_size);
    bool is_conditional = squashBranchInfo.isCond;
    bool is_indirect = squashBranchInfo.isIndirect;
    if (!ftq.hasTarget(target_id, tid)) {
        threads[tid].redirectPending = false;
        DPRINTF(DecoupleBP, "The squashing target is insane, ignore squash on it");
        return;
    }
    auto &target = ftq.get(target_id, tid);
    if (pairtage->isEnabled()) {
        pairtage->handleControlSquash(target);
    }
    // Get target address
    Addr real_target = corr_target.instAddr();
    if (!fromCommit && squashBranchInfo.isReturn &&
        !static_inst->isNonSpeculative() && !trustTargetPc) {
        // get ret addr from ras meta
        real_target = ras->getTopAddrFromMetas(target);
        // TODO: set real target to dynamic inst
    }
    squashBranchInfo.target = real_target;

    // Detailed debugging for control squash
    DPRINTF(DecoupleBP,
            "Control squash: ftq_id=%d,"
            " control_pc=%#lx, real_target=%#lx, is_conditional=%u, "
            "is_indirect=%u, actually_taken=%u, branch seq: %lu\n",
            target_id, control_pc.instAddr(),
            real_target, is_conditional, is_indirect,
            actually_taken, seq);

    // Call shared squash handling logic
    handleSquash(tid, target_id, SQUASH_CTRL, control_pc,
                real_target, is_conditional, actually_taken,
                static_inst ? &squashBranchInfo : nullptr);
}

void
DecoupledBPUWithBTB::nonControlSquash(unsigned target_id,
                                    const PCStateBase &inst_pc,
                                    Addr redirect_pc, const InstSeqNum seq,
                                    ThreadID tid,
                                    const unsigned &currentLoopIter)
{
    dbpBtbStats.nonControlSquash++;
    DPRINTF(DecoupleBP,
            "non control squash: target id: %d, inst_pc: %#lx, "
            "seq: %lu\n",
            target_id, inst_pc.instAddr(), seq);

    // Call shared squash handling logic
    handleSquash(tid, target_id, SQUASH_OTHER, inst_pc, redirect_pc);
}

void
DecoupledBPUWithBTB::trapSquash(
    unsigned target_id, Addr last_committed_pc, const PCStateBase &inst_pc,
    ThreadID tid, const unsigned &currentLoopIter,
    const std::vector<BranchOutcome> &committed_branches)
{
    dbpBtbStats.trapSquash++;
    DPRINTF(DecoupleBP,
            "Trap squash: target id: %d, last_committed_pc: %#lx, "
            "inst_pc: %#lx, committed_branches: %zu\n",
            target_id, last_committed_pc, inst_pc.instAddr(),
            committed_branches.size());

    // Call shared squash handling logic
    handleSquash(tid, target_id, SQUASH_TRAP, inst_pc, inst_pc.instAddr(),
                 false, false, nullptr, &committed_branches);
}

void
DecoupledBPUWithBTB::notifyInstCommit(const DynInstPtr &inst)
{
    auto &target = ftq.get(inst->ftqId, inst->threadNumber);
    target.commitInstNum++;
    target.commitInstBytes += inst->getInstBytes();
    if (target.twoTakenBlockKind != TwoTakenBlockKind::None &&
        (!inst->isMicroop() || inst->isLastMicroop())) {
        target.committedEndPC = inst->getNPC();
    }

    if (enableH2PTable && --h2pAgeRemaining == 0) {
        h2pTable.age();
        h2pAgeRemaining = h2pAgeInsts;
    }

    DPRINTF(Profiling, "notifyInstCommit, inst=%s, commitInstNum=%d\n",
            inst->staticInst->disassemble(inst->pcState().instAddr()),
            target.commitInstNum);
    if (profiler) {
        profiler->recordInstructionCommit();
    }
}

void
DecoupledBPUWithBTB::commitBranch(const DynInstPtr &inst, bool mispred)
{
    // ---------- Update overall branch statistics ----------
    if (inst->isUncondCtrl()) {
        addCfi(UNCOND, mispred);
    }
    if (inst->isCondCtrl()) {
        addCfi(COND, mispred);
    }
    if (inst->isReturn()) {
        addCfi(RETURN, mispred);
    } else if (inst->isIndirectCtrl()) {
        addCfi(OTHER, mispred);
    }

    auto branchClass = classifyBranch(inst);
    addBranchClassStat(branchClass, mispred);

    // ---------- Find corresponding fetch target entry ----------
    const auto &entry = ftq.get(inst->ftqId, inst->threadNumber);

    // Record branch trace if enabled
    if (enableBranchTrace) {
        bptrace->write_record(BpTrace(inst->ftqId, entry, inst, mispred));
    }

    // ---------- Extract branch information ----------
    const auto outcome = o3::makeBranchOutcome(inst);
    trainH2P(outcome, entry);
    Addr branchAddr = inst->pcState().instAddr();
    const auto &rv_pc = inst->pcState().as<RiscvISA::PCState>();
    Addr targetAddr = rv_pc.npc();
    Addr fallThruPC = rv_pc.getFallThruPC();
    // Anchored rule (TraceBranchTruth.hh; guards the b5fefebcef port-gap):
    // trace metadata wins for target and taken; absent facts keep the
    // static-decode values.
    const auto trace_facts = inst->hasTraceBranchInfo()
                                 ? o3::TraceBranchTruth::factsFrom(*inst)
                                 : o3::TraceBranchTruth::TraceBranchFacts{};
    targetAddr = o3::TraceBranchTruth::effectiveTarget(targetAddr, trace_facts);
    BranchInfo info = makeBranchInfo(
        branchAddr, targetAddr, inst, inst->staticInst, fallThruPC - branchAddr);
    bool taken = o3::TraceBranchTruth::effectiveTaken(
        rv_pc.branching() || inst->isUncondCtrl(), trace_facts);

    // ---------- Process misprediction and update statistics ----------
    if (profiler &&
        profiler->recordBranch(entry, branchAddr, info, taken, mispred)) {
        dbpBtbStats.staticBranchNum++;
    }

    // ---------- Update predictor components ----------
    const PredictionUpdateContext context(entry);
    for (auto component : components) {
        component->commitBranch(context, outcome);
    }

    if (mispred) {
        commitPredWrongSource(entry, info, taken);
    }

}

void
DecoupledBPUWithBTB::commit(
    FetchTargetId target_id, ThreadID tid,
    const std::vector<CommittedFetchBlock> &committedBlocks)
{
    size_t block_idx = 0;
    FetchTargetId previous_block_id = 0;
    for (const auto &block : committedBlocks) {
        panic_if(block.tid != tid,
                 "Commit batch for tid %u contains block from tid %u",
                 tid, block.tid);
        panic_if(previous_block_id && block.ftqId <= previous_block_id,
                 "Commit batch contains non-monotonic FTQ IDs");
        panic_if(block.ftqId > target_id,
                 "Commit block FTQ %llu is newer than watermark %llu",
                 static_cast<unsigned long long>(block.ftqId),
                 static_cast<unsigned long long>(target_id));
        for (const auto &branch : block.branches) {
            panic_if(branch.tid != tid || branch.ftqId != block.ftqId,
                     "Commit block contains a branch with mismatched identity");
        }
        previous_block_id = block.ftqId;
    }

    // No need to dequeue when queue is empty
    if (ftq.empty(tid)) {
        return;
    }

    // Process all targets that have been committed (target_id >= head target id).
    while (!ftq.empty(tid) && target_id >= ftq.frontId(tid)) {
        const FetchTargetId committed_id = ftq.frontId(tid);
        auto &target = ftq.front(tid);

        DPRINTF(DecoupleBP,
                "Commit target start %#lx, pred br addr: %#lx, "
                "pred target: %#lx\n",
                target.startPC, target.predBranchInfo.pc,
                target.predBranchInfo.target);

        while (block_idx < committedBlocks.size() &&
               committedBlocks[block_idx].ftqId < committed_id) {
            block_idx++;
        }
        if (block_idx < committedBlocks.size() &&
            committedBlocks[block_idx].ftqId == committed_id) {
            const auto &block = committedBlocks[block_idx];

            if (enableH2PTable) {
                for (const auto &branch : block.branches) {
                    if (!branch.branch.isCond)
                        continue;
                    const bool marked = std::find(
                        target.h2pBranchPCs.begin(), target.h2pBranchPCs.end(),
                        branch.branch.pc) != target.h2pBranchPCs.end();
                    dbpBtbStats.h2pTruePositive += marked && branch.mispredicted;
                    dbpBtbStats.h2pFalsePositive += marked && !branch.mispredicted;
                    dbpBtbStats.h2pFalseNegative += !marked && branch.mispredicted;
                }
            }

            const PredictionUpdateContext context(target);
            const PreparedUpdate update(block.branches);

            // Training and retirement share a completion fact, not success.
            updateStatistics(target, update);
            updatePredictorComponents(context, update);
            block_idx++;
        }

        traceFetchBlocks(tid, committed_id, committed_id, false);
        ftq.commitTarget(tid);
        dbpBtbStats.ftqEntryCommitted++;
    }

    DPRINTF(DecoupleBP, "after commit target, fetchTargetQueue size: %lu\n", ftq.size(tid));

    if (!ftq.empty(tid))
        printTarget(ftq.front(tid));

    historyManagers[tid].commit(target_id);
}

bool
DecoupledBPUWithBTB::resolveUpdate(const std::vector<BranchOutcome> &events)
{
    if (events.empty()) {
        return true;
    }

    const ThreadID tid = events.front().tid;
    const FetchTargetId target_id = events.front().ftqId;
    for (const auto &event : events) {
        panic_if(event.tid != tid || event.ftqId != target_id,
                 "Resolve event group mixes thread or FTQ identities");
    }

    if (!ftq.hasTarget(target_id, tid)) {
        DPRINTF(DecoupleBP,
                "Drop resolve update for tid %u FTQ %llu because its "
                "prediction context is no longer available\n",
                tid, static_cast<unsigned long long>(target_id));
        return true;
    }

    const auto &target = ftq.get(target_id, tid);
    const PredictionUpdateContext context(target);
    const PreparedUpdate update(events);

    // Phase 1: probe all resolved-update components to ensure no blocker
    for (int i = 0; i < numComponents; ++i) {
        if (components[i]->trainsAtResolve()) {
            if (!components[i]->canResolveUpdate(context, update)) {
                return false;
            }
        }
    }

    // Phase 2: all clear, perform updates once
    for (int i = 0; i < numComponents; ++i) {
        if (components[i]->trainsAtResolve()) {
            components[i]->doResolveUpdate(context, update);
        }
    }

    return true;
}

void
DecoupledBPUWithBTB::notifyResolveSuccess(ThreadID tid)
{
    resolveDequeueFailCounters[tid] = 0;
}

void
DecoupledBPUWithBTB::notifyResolveFailure(ThreadID tid)
{
    auto &failCounter = resolveDequeueFailCounters[tid];
    failCounter++;
    if (failCounter >= resolveBlockThreshold) {
        blockPredictionOnce(tid);
        failCounter = 0;
    }
}

void
DecoupledBPUWithBTB::blockPredictionOnce(ThreadID tid)
{
    threads[tid].blockPredictionPending = true;
}

void
DecoupledBPUWithBTB::setRedirectPending(ThreadID tid, bool pending)
{
    threads[tid].redirectPending = pending;
}

void
DecoupledBPUWithBTB::updatePredictorComponents(
    const PredictionUpdateContext &context, const PreparedUpdate &update)
{
    for (int i = 0; i < numComponents; ++i) {
        if (components[i]->trainsAtCommit()) {
            components[i]->update(context, update);
        }
    }
}


void
DecoupledBPUWithBTB::histShiftIn(int shamt, bool taken, boost::dynamic_bitset<> &history)
{
    if (shamt == 0) {
        return;
    }
    history <<= shamt;
    history[0] = taken;
}

void
DecoupledBPUWithBTB::pHistShiftIn(int shamt, bool taken, boost::dynamic_bitset<> &history, Addr pc, Addr target)
{
    if (shamt == 0) {
        return;
    }
    if (taken) {
        // Calculate path hash
        uint64_t hash = pathHash(pc, target);

        history <<= shamt;
        for (auto i = 0; i < pathHashLength && i < history.size(); i++) {
            history[i] = (hash & 1) ^ history[i];
            hash >>= 1;
        }
    }
}

void
DecoupledBPUWithBTB::enqueuePrediction(ThreadID tid, FullBTBPrediction &pred)
{
    // Capture recovery state before advancing PC and speculative history.
    FetchTarget entry = createFetchTargetEntry(tid, threads[tid].s0PC, pred);
    threads[tid].s0PC = pred.getTarget(predictWidth);
    updateHistoryForPrediction(entry, pred);
    fillAheadPipeline(entry);
    entry.enqTick = curTick();

    if (enablePredFSQTrace) {
        predTraceManager->write_record(PredictionTrace(ftq.backId(tid), entry));
    }

    ftq.insert(std::move(entry));
}

FetchTarget
DecoupledBPUWithBTB::createFetchTargetEntry(
    ThreadID tid, Addr startPC, FullBTBPrediction &pred)
{
    auto& s0History = threads[tid].s0History;
    auto& s0PHistory = threads[tid].s0PHistory;
    auto& s0BwHistory = threads[tid].s0BwHistory;
    auto& s0LHistory = threads[tid].s0LHistory;

    // Create a new fetch target entry
    FetchTarget entry;
    entry.tid = tid;
    entry.startPC = startPC;

    // Extract branch prediction information
    bool taken = pred.isTaken();
    Addr fallThroughAddr = pred.getFallThrough(predictWidth);

    entry.isHit = !pred.btbEntries.empty();
    entry.falseHit = false;
    entry.setPredictedBranches(pred.btbEntries);
    classifyH2PBranches(entry, pred);
    entry.predTaken = taken;
    entry.predEndPC = fallThroughAddr;

    // Set branch info for taken predictions
    if (taken) {
        entry.predBranchInfo = pred.getTakenEntry().branch;
    }

    // Record current history and prediction metadata
    entry.history = s0History;
    entry.phistory = s0PHistory;
    entry.bwhistory = s0BwHistory;
    entry.lhistory = s0LHistory;
    entry.predTick = pred.predTick;
    entry.predSource = pred.predSource;
    entry.overrideReason = pred.overrideReason;

    entry.s1Source = pred.s1Source;
    entry.s3Source = pred.s3Source;

    // Save predictors' metadata
    for (int i = 0; i < numComponents; i++) {
        entry.predMetas[i] = components[i]->getPredictionMeta(tid);
    }

    return entry;
}

void
DecoupledBPUWithBTB::classifyH2PBranches(
    FetchTarget &target, FullBTBPrediction &pred)
{
    if (!enableH2PTable)
        return;

    const auto takenEntry = pred.getTakenEntry();
    for (const auto &prediction : pred.btbEntries) {
        const auto &branch = prediction.branch;
        // Aligned BTB lookups may include branches before this fetch target.
        if (!prediction.valid || branch.pc < target.startPC)
            continue;

        if (branch.isCond) {
            const auto info = pred.tageInfoForMgscs.find(branch.pc);
            const bool hasInfo = info != pred.tageInfoForMgscs.end();
            const int provider = hasInfo ?
                info->second.tage_final_provider_table : -1;
            if (!enableH2PProviderFilter ||
                (provider >= 0 && unsigned(provider) >= h2pMinProviderTable)) {
                target.h2pAllocateBranchPCs.push_back(branch.pc);
            }

            const auto result = h2pTable.lookup(branch.pc);
            if (result.h2p) {
                const bool accepted = !enableH2PWeakConfidence ||
                    (hasInfo && (info->second.tage_pred_conf_low ||
                                 info->second.tage_pred_conf_mid));
                if (accepted) {
                    target.h2pBranchPCs.push_back(branch.pc);
                }
            }
        }

        // Candidates end at the taken branch.
        if (takenEntry.valid && branch.pc == takenEntry.branch.pc)
            break;
    }
}

void
DecoupledBPUWithBTB::trainH2P(
    const BranchOutcome &branch, const FetchTarget &target)
{
    if (!enableH2PTable || !branch.branch.isCond || !branch.mispredicted)
        return;

    const bool allowAllocate = !enableH2PProviderFilter ||
        std::find(target.h2pAllocateBranchPCs.begin(),
                  target.h2pAllocateBranchPCs.end(), branch.branch.pc) !=
            target.h2pAllocateBranchPCs.end();
    const auto result = h2pTable.trainMispred(branch.branch.pc, allowAllocate);
    dbpBtbStats.h2pAllocations += result.allocated;
    dbpBtbStats.h2pAllocationDrops += result.dropped;
}

/**
 * @brief fill ahead pipeline entry.previousPCs
 */
void
DecoupledBPUWithBTB::fillAheadPipeline(FetchTarget &entry)
{
    ThreadID tid = entry.tid;
    // Handle ahead pipelined predictors
    unsigned max_ahead_pipeline_stages = 0;
    for (int i = 0; i < numComponents; i++) {
        max_ahead_pipeline_stages = std::max(max_ahead_pipeline_stages, components[i]->aheadPipelinedStages);
    }

    // Get previous PCs from fetchTargetQueue if needed
    if (max_ahead_pipeline_stages > 0) {
        for (int i = 0; i < max_ahead_pipeline_stages; i++) {
            auto id = ftq.backId(tid) + 1 - max_ahead_pipeline_stages + i;
            if (ftq.hasTarget(id, tid)) {
                // FIXME: it may not work well with jump ahead predictor
                entry.previousPCs.push(ftq.get(id, tid).getRealStartPC());
            }
        }
    }
}

void
DecoupledBPUWithBTB::checkHistories(const boost::dynamic_bitset<> &history,
                                    const boost::dynamic_bitset<> &phistory,
                                    ThreadID tid)
{
    DPRINTF(DecoupleBP, "Checking GHR/PHR speculative history replay\n");
    assert(historyManagers[tid].checkGHist(history, historyBits));
    assert(historyManagers[tid].checkPHist(phistory, historyBits));
}

void
DecoupledBPUWithBTB::resetPC(Addr new_pc)
{
    for (int i = 0; i < numThreads; i++) {
        threads[i].s0PC = new_pc;
        threads[i].redirectPending = false;
    }
}

void
DecoupledBPUWithBTB::resetPC(ThreadID tid, Addr new_pc)
{
    threads[tid].s0PC = new_pc;
    threads[tid].redirectPending = false;
}

Addr
DecoupledBPUWithBTB::getPreservedReturnAddr(const DynInstPtr &dynInst)
{
    DPRINTF(DecoupleBP, "acquiring reutrn address for inst pc %#lx from decode\n", dynInst->pcState().instAddr());
    auto ftqid = dynInst->getFtqId();
    auto retAddr = ras->getTopAddrFromMetas(ftq.get(ftqid, dynInst->threadNumber));
    DPRINTF(DecoupleBP, "get ret addr %#lx\n", retAddr);
    return retAddr;
}

/**
 * @brief Updates global history based on prediction results
 *
 * @param entry The fetch target entry to update history for
 */
void
DecoupledBPUWithBTB::updateHistoryForPrediction(FetchTarget &entry,
                                                FullBTBPrediction &pred)
{
    ThreadID tid = entry.tid;
    auto& s0History = threads[tid].s0History;
    auto& s0PHistory = threads[tid].s0PHistory;
    auto& s0BwHistory = threads[tid].s0BwHistory;
    auto& s0LHistory = threads[tid].s0LHistory;

    const auto ghist_update = pred.getGHistUpdate();
    const auto bwhist_update = pred.getBwHistUpdate();
    const auto phist_update = pred.getPHistUpdate();

    // RAS is part of the normal prediction path only.
    if (!alternateQuery && ras->isEnabled()) {
        ras->specUpdateState(pred);
    }

    // The alternate path uses only TAGE; the normal path updates all
    // predictor components.
    if (alternateQuery) {
        if (tage->isEnabled()) {
            tage->specUpdateGHist(s0History, pred, ghist_update);
            tage->specUpdatePHist(s0PHistory, pred, phist_update);
        }
    } else {
        for (auto *component : components) {
            component->specUpdateGHist(s0History, pred, ghist_update);
            component->specUpdatePHist(s0PHistory, pred, phist_update);
        }
    }
    if (!alternateQuery && mgsc->isEnabled()) {
        mgsc->specUpdateBwHist(s0BwHistory, pred, bwhist_update);
        mgsc->specUpdateIHist(pred, bwhist_update);
        mgsc->specUpdateLHist(s0LHistory, pred, ghist_update);
    }

    // Update global history
    histShiftIn(ghist_update.shamt, ghist_update.taken, s0History);

    // Update history manager and verify TAGE folded history
    if (!alternateQuery)
        historyManagers[tid].addSpeculativeHist(
            entry.startPC, entry.history, entry.phistory, ghist_update,
            phist_update, entry.predBranchInfo, ftq.backId(tid) + 1);

    // MGSC uses backward and local histories on the normal path only.
    if (!alternateQuery)
        histShiftIn(bwhist_update.shamt, bwhist_update.taken, s0BwHistory);

    // Update path history
    pHistShiftIn(phist_update.shamt, phist_update.taken, s0PHistory,
                 phist_update.pc, phist_update.target);

    // Update local history
    if (!alternateQuery && !s0LHistory.empty()) {
        const Addr localHistoryIndex =
            mgsc->getPcIndex(pred.bbStart,
                             log2(mgsc->getNumEntriesFirstLocalHistories()));
        histShiftIn(ghist_update.shamt, ghist_update.taken,
            s0LHistory[localHistoryIndex]);
    }

#ifndef NDEBUG
    checkFoldedHistories(tid, "speculative update");
#endif
}

/**
 * @brief Recovers branch history during a squash event
 *
 * The caller materializes the actual history updates before exposing the
 * prediction-time checkpoint to component recovery.
 */
void
DecoupledBPUWithBTB::recoverHistoryForSquash(
    const HistoryRecoveryContext &context,
    FetchTargetId targetId,
    const DirectionHistoryUpdate &ghistUpdate,
    const DirectionHistoryUpdate &bwhistUpdate,
    const PathHistoryUpdate &phistUpdate,
    const BranchInfo &recoveryBranch,
    bool actuallyTaken,
    SquashType squashType)
{
    ThreadID tid = context.tid;
    auto& s0History = threads[tid].s0History;
    auto& s0PHistory = threads[tid].s0PHistory;
    auto& s0BwHistory = threads[tid].s0BwHistory;
    auto& s0LHistory = threads[tid].s0LHistory;

    // Restore history from the target
    s0History = context.history;
    s0PHistory = context.phistory;
    if (!alternateQuery) {
        s0BwHistory = context.bwhistory;
        s0LHistory = context.lhistory;
    }

    // RAS recovery belongs to the normal squash path.
    if (!alternateQuery && ras->isEnabled()) {
        ras->recoverState(context, recoveryBranch, actuallyTaken);
    }
    if (!alternateQuery && abtb->isEnabled()) {
        abtb->recoverState(tid);
    }

    // The alternate path recovers only TAGE; the normal path recovers all
    // predictor components.
    if (alternateQuery) {
        if (tage->isEnabled()) {
            tage->recoverHist(s0History, context, ghistUpdate);
            tage->recoverPHist(s0PHistory, context, phistUpdate);
        }
    } else {
        for (auto *component : components) {
            component->recoverHist(s0History, context, ghistUpdate);
            component->recoverPHist(s0PHistory, context, phistUpdate);
        }
    }
    if (!alternateQuery && mgsc->isEnabled()) {
        mgsc->recoverBwHist(s0BwHistory, context, bwhistUpdate);
        mgsc->recoverIHist(context, bwhistUpdate);
        mgsc->recoverLHist(s0LHistory, context, ghistUpdate);
    }

    // Update global history with actual outcome
    histShiftIn(ghistUpdate.shamt, ghistUpdate.taken, s0History);

    // Update path history with actual outcome
    pHistShiftIn(phistUpdate.shamt, phistUpdate.taken, s0PHistory,
                 phistUpdate.pc, phistUpdate.target);

    if (!alternateQuery)
        histShiftIn(bwhistUpdate.shamt, bwhistUpdate.taken, s0BwHistory);

    // Update local history with actual outcome
    if (!alternateQuery && !s0LHistory.empty()) {
        const Addr localHistoryIndex =
            mgsc->getPcIndex(context.startPC,
                             log2(mgsc->getNumEntriesFirstLocalHistories()));
        histShiftIn(ghistUpdate.shamt, ghistUpdate.taken,
                    s0LHistory[localHistoryIndex]);
    }

    // Update history manager with appropriate branch info
    // Shadow work has no FTQ identity until promotion.
    if (!alternateQuery) {
        historyManagers[tid].squash(targetId, ghistUpdate, phistUpdate,
            (squashType == SQUASH_CTRL ||
             (squashType == SQUASH_TRAP && actuallyTaken))
                ? recoveryBranch : BranchInfo());
    }

    // Perform history consistency checks when not a fast build variant
#ifndef NDEBUG
    if (!alternateQuery)
        checkHistories(s0History, s0PHistory, tid);
    const char *reason = squashType == SQUASH_CTRL ? "control squash" :
                         squashType == SQUASH_OTHER ? "non control squash" :
                                                     "trap squash";
    checkFoldedHistories(tid, reason);
#endif
}

#ifndef NDEBUG
void
DecoupledBPUWithBTB::checkFoldedHistories(ThreadID tid, const char *reason)
{
    const auto &s0History = threads[tid].s0History;
    const auto &s0PHistory = threads[tid].s0PHistory;
    const auto &s0LHistory = threads[tid].s0LHistory;

    if (tage->isEnabled()) {
        tage->checkFoldedHist(
            tage->usesPathHistory() ? s0PHistory : s0History, tid,
            reason);
    }
    if (!alternateQuery && ittage->isEnabled()) {
        ittage->checkFoldedHist(s0PHistory, tid, reason);
    }
    if (!alternateQuery && microtage->isEnabled()) {
        microtage->checkFoldedHist(s0PHistory, tid, reason);
    }
    if (!alternateQuery && pairtage->isEnabled()) {
        pairtage->checkFoldedHist(s0PHistory, tid, reason);
    }
    if (!alternateQuery && mgsc->isEnabled()) {
        mgsc->checkFoldedHist(s0History, s0PHistory, s0LHistory, tid,
                              reason);
    }
}
#endif


DecoupledBPUWithBTB::AlternateCheckpoint
DecoupledBPUWithBTB::checkpointAlternateState()
{
    // Shadow queries consume histories, not the main prediction pipeline.
    auto &thread = threads[0];
    const std::array<TimedBaseBTBPredictor::SpeculativeCheckpoint, 3> states{
        TimedBaseBTBPredictor::checkpointState(thread.s0History,
            thread.s0PHistory),
        mbtb->saveSpeculativeState(0),
        tage->saveSpeculativeState(0)};
    return {this, [states] {
        for (const auto &restore : states)
            restore();
    }};
}

TimedBaseBTBPredictor::SpeculativeCheckpoint
DecoupledBPUWithBTB::enterAlternate(const AlternateCheckpoint &state)
{
    panic_if(state && state.owner != this,
             "Alternate checkpoint belongs to another BPU");
    auto restore = checkpointAlternateState();
    if (state)
        state.restore();
    alternateQuery = true;
    return [this, restore] {
        restore.restore();
        alternateQuery = false;
    };
}

DecoupledBPUWithBTB::AlternateCheckpoint
DecoupledBPUWithBTB::startAlternate(
    FetchTargetId targetId, const std::shared_ptr<void> &sourceTageMeta,
    const BranchInfo &branch, bool predictedTaken)
{
    fatal_if(numThreads != 1 || !mbtb->isEnabled() || !tage->isEnabled() ||
             dynamic_cast<BTBTAGEUpperBound *>(tage),
             "Alternate prediction requires one thread, MBTB and standard TAGE");
    if (!sourceTageMeta || !ftq.hasTarget(targetId, 0))
        return {};
    const auto &target = ftq.get(targetId, 0);
    if (target.predMetas[tage->getComponentIdx()] != sourceTageMeta)
        return {};
    auto restore = enterAlternate();
    const bool taken = !predictedTaken;
    const Addr next = taken ? branch.target : branch.pc + branch.size;
    PathHistoryUpdate phist;
    phist.taken = taken;
    phist.pc = branch.pc;
    phist.target = next;
    // Reuse squash recovery to fork the alternate history. The checkpoint
    // restores the live main-path context after this temporary switch.
    recoverHistoryForSquash(HistoryRecoveryContext(target), targetId,
        target.getGHistUpdateDuringSquash(branch.pc, true, taken),
        target.getBwHistUpdateDuringSquash(branch.pc, true, taken, next),
        phist, branch, taken, SQUASH_CTRL);
    auto shadow = checkpointAlternateState();
    restore();
    return shadow;
}

FullBTBPrediction
DecoupledBPUWithBTB::predictAlternate(const AlternateCheckpoint &state,
                                      Addr pc)
{
    panic_if(!state, "Alternate prediction requires a valid fork checkpoint");
    FullBTBPrediction pred;
    auto restore = enterAlternate(state);
    pred.bbStart = pc;
    pred.tid = 0;
    pred.predTick = curTick();
    pred.predSource = numStages - 1;
    // Ideal final-stage query: bypass early-stage timing/teacher updates.
    if (mbtb->isEnabled())
        mbtb->predictShadow(pc, threads[0].s0History, pred);
    if (tage->isEnabled())
        tage->predictShadow(pc, threads[0].s0History, pred);
    pred.valid = true;
    restore();
    return pred;
}

void
DecoupledBPUWithBTB::advanceAlternate(AlternateCheckpoint &state,
                                     FullBTBPrediction &prediction)
{
    panic_if(!state, "Alternate history requires a valid fork checkpoint");
    auto restore = enterAlternate(state);
    FetchTarget target;
    updateHistoryForPrediction(target, prediction);
    state = checkpointAlternateState();
    restore();
}

}  // namespace btb_pred

}  // namespace branch_prediction

}  // namespace gem5
