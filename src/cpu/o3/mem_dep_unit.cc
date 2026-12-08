/*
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

#include "cpu/o3/mem_dep_unit.hh"

#include <algorithm>
#include <cstddef>
#include <map>
#include <memory>
#include <vector>

#include "base/compiler.hh"
#include "base/debug.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/inst_queue.hh"
#include "cpu/o3/issue_queue.hh"
#include "cpu/o3/limits.hh"
#include "debug/MemDepUnit.hh"
#include "params/BaseO3CPU.hh"

namespace gem5
{

namespace o3
{

#ifdef DEBUG
int MemDepUnit::MemDepEntry::memdep_count = 0;
int MemDepUnit::MemDepEntry::memdep_insert = 0;
int MemDepUnit::MemDepEntry::memdep_erase = 0;
#endif

MemDepUnit::MemDepUnit() : iqPtr(NULL), stats(nullptr) {}

MemDepUnit::MemDepUnit(const BaseO3CPUParams &params)
    : _name(params.name + ".memdepunit"),
      depPred(params.store_set_clear_period, params.SSITSize,
              params.LFSTSize,params.store_set_clear_thres,params.LFSTEntrySize),
      phastPred(params),
      iqPtr(NULL),
      enableReplayBasedMDP(params.EnableReplayBasedMDP),
      enableMDPStrictWait(params.EnableMDPStrictWait),
      enablePHASTMDP(params.EnablePHASTMDP),
      depCheckShift(params.LSQDepCheckShift),
      stats(nullptr)
{
    DPRINTF(MemDepUnit, "Creating MemDepUnit object.\n");
}

MemDepUnit::~MemDepUnit()
{
    for (ThreadID tid = 0; tid < MaxThreads; tid++) {

        ListIt inst_list_it = instList[tid].begin();

        MemDepHashIt hash_it;

        while (!instList[tid].empty()) {
            hash_it = memDepHash.find((*inst_list_it)->seqNum);

            assert(hash_it != memDepHash.end());

            memDepHash.erase(hash_it);

            instList[tid].erase(inst_list_it++);
        }
    }

#ifdef DEBUG
    assert(MemDepEntry::memdep_count == 0);
#endif
}

void
MemDepUnit::init(const BaseO3CPUParams &params, ThreadID tid, CPU *cpu)
{
    DPRINTF(MemDepUnit, "Creating MemDepUnit %i object.\n",tid);

    _name = csprintf("%s.memDep%d", params.name, tid);
    id = tid;

    depPred.init(params.store_set_clear_period, params.store_set_clear_thres, params.SSITSize,
            params.LFSTSize, params.LFSTEntrySize);
    phastPred.init(params);

    depCheckShift = params.LSQDepCheckShift;
    enableReplayBasedMDP = params.EnableReplayBasedMDP;
    enableMDPStrictWait = params.EnableMDPStrictWait;
    enablePHASTMDP = params.EnablePHASTMDP;

    std::string stats_group_name = csprintf("MemDepUnit__%i", tid);
    cpu->addStatGroup(stats_group_name.c_str(), &stats);
    this->cpu = cpu;
}

MemDepUnit::MemDepUnitStats::MemDepUnitStats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(insertedLoads, statistics::units::Count::get(),
               "Number of loads inserted to the mem dependence unit."),
      ADD_STAT(insertedStores, statistics::units::Count::get(),
               "Number of stores inserted to the mem dependence unit."),
      ADD_STAT(conflictingLoads, statistics::units::Count::get(),
               "Number of conflicting loads."),
      ADD_STAT(conflictingStores, statistics::units::Count::get(),
               "Number of conflicting stores."),
      ADD_STAT(dependentLoads, statistics::units::Count::get(),
               "Number of  predicted conflicting loads."),
      ADD_STAT(phastPredictions, statistics::units::Count::get(),
               "Number of PHAST predictions mapped to in-flight stores."),
      ADD_STAT(phastMappedStores, statistics::units::Count::get(),
               "Number of in-flight stores mapped from PHAST distances."),
      ADD_STAT(phastTableHits, statistics::units::Count::get(),
               "Number of PHAST table hits returning a valid distance."),
      ADD_STAT(phastEffectivePreds, statistics::units::Count::get(),
               "Number of PHAST hits that mapped to an in-flight store."),
      ADD_STAT(phastDropInvalidSQDistance, statistics::units::Count::get(),
               "Number of PHAST hits dropped because the target store could not be located."),
      ADD_STAT(phastInvalidSQDistanceFeedback, statistics::units::Count::get(),
               "Number of PHAST confidence updates after an SQ distance mapping failure."),
      ADD_STAT(phastViolationUpdates, statistics::units::Count::get(),
               "Number of PHAST violation-driven updates."),
      ADD_STAT(phastCommitUpdates, statistics::units::Count::get(),
               "Number of PHAST commit-time confidence updates."),
      ADD_STAT(mdpUnpredictedViolations, statistics::units::Count::get(),
               "Number of RAW violations with no MDP prediction."),
      ADD_STAT(mdpPredictedViolations, statistics::units::Count::get(),
               "Number of RAW violations with an MDP prediction."),
      ADD_STAT(mdpFalseDepAtCommit, statistics::units::Count::get(),
               "Number of predicted loads that turned out not to conflict at commit.")
{
}

MemDepUnit::StoreSetStats::StoreSetStats(
    statistics::Group *parent, StoreSet::Observation &o)
    : statistics::Group(parent, "storeSets"),
      counts(o),
      ADD_STAT(queries, statistics::units::Count::get(),
               "Actual Store Sets load lookups excluding barrier paths"),
      ADD_STAT(ssitHits, statistics::units::Count::get(),
               "Lookups with a valid SSIT entry"),
      ADD_STAT(queryAliases, statistics::units::Count::get(),
               "Valid lookups whose PC differs from last training PC; alias proxy"),
      ADD_STAT(trainingCalls, statistics::units::Count::get(),
               "Store Sets violation training calls"),
      ADD_STAT(trainingAliases, statistics::units::Count::get(),
               "Training PCs differing from last training PC at a valid index; alias proxy"),
      ADD_STAT(allocatedEntries, statistics::units::Count::get(),
               "Invalid SSIT entries made valid by training"),
      ADD_STAT(peakValidEntries, statistics::units::Count::get(),
               "Peak valid SSIT entries since statistics reset"),
      ADD_STAT(lfstInsertions, statistics::units::Count::get(),
               "Stores inserted into LFST slots"),
      ADD_STAT(lfstOverwrites, statistics::units::Count::get(),
               "Insertions replacing a still valid LFST slot"),
      ADD_STAT(clears, statistics::units::Count::get(),
               "Actual cycle threshold predictor clears"),
      ADD_STAT(occupancy0, statistics::units::Count::get(),
               "Load lookups returning exactly 0 valid LFST producer slots"),
      ADD_STAT(occupancy1, statistics::units::Count::get(),
               "Load lookups returning exactly 1 valid LFST producer slots"),
      ADD_STAT(occupancy2, statistics::units::Count::get(),
               "Load lookups returning exactly 2 valid LFST producer slots"),
      ADD_STAT(occupancy3, statistics::units::Count::get(),
               "Load lookups returning exactly 3 valid LFST producer slots"),
      ADD_STAT(occupancy4, statistics::units::Count::get(),
               "Load lookups returning exactly 4 valid LFST producer slots")
{
    queries.functor([&o] { return o.queries; });
    ssitHits.functor([&o] { return o.ssitHits; });
    queryAliases.functor([&o] { return o.queryAliases; });
    trainingCalls.functor([&o] { return o.trainingCalls; });
    trainingAliases.functor([&o] { return o.trainingAliases; });
    allocatedEntries.functor([&o] { return o.allocatedEntries; });
    peakValidEntries.functor([&o] { return o.peakValidEntries; });
    lfstInsertions.functor([&o] { return o.lfstInsertions; });
    lfstOverwrites.functor([&o] { return o.lfstOverwrites; });
    clears.functor([&o] { return o.clears; });
    occupancy0.functor([&o] { return o.occupancy[0]; });
    occupancy1.functor([&o] { return o.occupancy[1]; });
    occupancy2.functor([&o] { return o.occupancy[2]; });
    occupancy3.functor([&o] { return o.occupancy[3]; });
    occupancy4.functor([&o] { return o.occupancy[4]; });
}

void
MemDepUnit::StoreSetStats::resetStats()
{
    statistics::Group::resetStats();
    counts.reset();
}

void
MemDepUnit::configureStoreSets(bool observe, bool two_chunk_hash)
{
    depPred.configure(observe, two_chunk_hash);
    if (observe)
        storeSetStats = std::make_unique<StoreSetStats>(
            &stats, *depPred.observations());
}

bool
MemDepUnit::isDrained() const
{
    bool drained = instsToReplay.empty()
                 && memDepHash.empty()
                 && instsToReplay.empty();
    for (int i = 0; i < MaxThreads; ++i)
        drained = drained && instList[i].empty();

    return drained;
}

void
MemDepUnit::drainSanityCheck() const
{
    assert(instsToReplay.empty());
    assert(memDepHash.empty());
    for (int i = 0; i < MaxThreads; ++i)
        assert(instList[i].empty());
    assert(instsToReplay.empty());
    assert(memDepHash.empty());
}

void
MemDepUnit::takeOverFrom()
{
    // Be sure to reset all state.
    loadBarrierSNs.clear();
    storeBarrierSNs.clear();
    depPred.clear();
    phastPred.clear();
}

void
MemDepUnit::setIQ(InstructionQueue *iq_ptr)
{
    iqPtr = iq_ptr;
}

void
MemDepUnit::insertBarrierSN(const DynInstPtr &barr_inst)
{
    InstSeqNum barr_sn = barr_inst->seqNum;

    if (barr_inst->isReadBarrier() || barr_inst->isHtmCmd())
        loadBarrierSNs.insert(barr_sn);
    if (barr_inst->isWriteBarrier() || barr_inst->isHtmCmd())
        storeBarrierSNs.insert(barr_sn);

    if (debug::MemDepUnit) {
        const char *barrier_type = nullptr;
        if (barr_inst->isReadBarrier() && barr_inst->isWriteBarrier())
            barrier_type = "memory";
        else if (barr_inst->isReadBarrier())
            barrier_type = "read";
        else if (barr_inst->isWriteBarrier())
            barrier_type = "write";

        if (barrier_type) {
            DPRINTF(MemDepUnit, "Inserted a %s barrier %s SN:%lli\n",
                    barrier_type, barr_inst->pcState(), barr_sn);
        }

        if (loadBarrierSNs.size() || storeBarrierSNs.size()) {
            DPRINTF(MemDepUnit, "Outstanding load barriers = %d; "
                                "store barriers = %d\n",
                    loadBarrierSNs.size(), storeBarrierSNs.size());
        }
    }
}

void
MemDepUnit::insert(const DynInstPtr &inst, const BranchHistory &branchHistory)
{
    ThreadID tid = inst->threadNumber;

    MemDepEntryPtr inst_entry = std::make_shared<MemDepEntry>(inst);

    // Add the MemDepEntry to the hash.
    memDepHash.insert(
        std::pair<InstSeqNum, MemDepEntryPtr>(inst->seqNum, inst_entry));
#ifdef DEBUG
    MemDepEntry::memdep_insert++;
#endif

    instList[tid].push_back(inst);
    inst_entry->listIt = --(instList[tid].end());

    std::vector<InstSeqNum> producing_stores;
    bool mdp_pred = false;
    bool strict_wait = false;
    bool phast_table_hit = false;
    bool phast_sq_mapping_failed = false;
    PHASTPredictionResult phast_pred;

    auto markPHASTMappingFailure = [&]() {
        phast_sq_mapping_failed = true;
        return false;
    };

    auto mapDistanceToStore = [&](std::ptrdiff_t distance) {
        if (distance < 0) {
            return false;
        }
        if (inst->sqIt._cq == nullptr) {
            return markPHASTMappingFailure();
        }

        const auto offset = static_cast<std::ptrdiff_t>(distance + 1);
        if (inst->sqIt.idx() < inst->sqIt._cq->head() +
                                   static_cast<size_t>(offset)) {
            return markPHASTMappingFailure();
        }

        auto sq_it = inst->sqIt - offset;
        if (!sq_it.dereferenceable() || !sq_it->valid() ||
            !sq_it->instruction()) {
            return markPHASTMappingFailure();
        }

        const auto &store_inst = sq_it->instruction();
        if (store_inst->seqNum >= inst->seqNum) {
            return markPHASTMappingFailure();
        }

        if (std::find(producing_stores.begin(), producing_stores.end(),
                      store_inst->seqNum) != producing_stores.end()) {
            return true;
        }

        producing_stores.push_back(store_inst->seqNum);
        ++stats.phastMappedStores;
        return true;
    };

    // Check any barriers and the dependence predictor for any producing
    // memrefs/stores.
    if ((inst->isLoad() || inst->isAtomic()) && hasLoadBarrier()) {
        DPRINTF(MemDepUnit, "%d load barriers in flight\n",
                loadBarrierSNs.size());
        producing_stores.insert(std::end(producing_stores),
                                std::begin(loadBarrierSNs),
                                std::end(loadBarrierSNs));
    } else if ((inst->isStore() || inst->isAtomic()) && hasStoreBarrier()) {
        DPRINTF(MemDepUnit, "%d store barriers in flight\n",
                storeBarrierSNs.size());
        producing_stores.insert(std::end(producing_stores),
                                std::begin(storeBarrierSNs),
                                std::end(storeBarrierSNs));
    } else if (inst->isLoad()) {
        if (enablePHASTMDP) {
            phast_pred = phastPred.checkInst(inst->pcState().instAddr(),
                                             inst->seqNum, branchHistory,
                                             inst->isLoad());
            phast_table_hit = phast_pred.storeQueueDistances.first >= 0 ||
                              phast_pred.storeQueueDistances.second >= 0;
            if (phast_table_hit) {
                ++stats.phastTableHits;
            }
            bool first_mapped =
                mapDistanceToStore(phast_pred.storeQueueDistances.first);
            bool second_mapped =
                mapDistanceToStore(phast_pred.storeQueueDistances.second);
            mdp_pred = first_mapped || second_mapped;
        } else {
            mdp_pred = true;
            producing_stores = depPred.checkInst(inst->pcState().instAddr());
            if (enableMDPStrictWait) {
                strict_wait = depPred.checkInstStrict(inst->pcState().instAddr());
            }
        }
    }

    if (enableReplayBasedMDP && inst->isLoad()) {
        if (mdp_pred) {
            inst->mdpProducingStores = producing_stores;
            inst->mdpPredStrictWait = strict_wait;
        } else {
            inst->mdpProducingStores.clear();
            inst->mdpPredStrictWait = false;
        }
    }

    std::vector<MemDepEntryPtr> store_entries;
    for (auto producing_store : producing_stores) {
        DPRINTF(MemDepUnit, "Searching for producer [sn:%lli]\n",
                            producing_store);
        MemDepHashIt hash_it = memDepHash.find(producing_store);

        if (hash_it != memDepHash.end()) {
            store_entries.push_back((*hash_it).second);
            DPRINTF(MemDepUnit, "Producer found\n");
        }
    }

    if (enablePHASTMDP && phast_table_hit &&
        (phast_sq_mapping_failed || store_entries.empty())) {
        phastPred.invalidSQDistance(inst->pcState().instAddr(),
                                    phast_pred.predBranchHistLength,
                                    phast_pred.predictorHash);
        ++stats.phastInvalidSQDistanceFeedback;
    }

    const bool concrete_prediction = inst->isLoad() && mdp_pred &&
        !producing_stores.empty() && !store_entries.empty();
    if (inst->isLoad()) {
        inst->memDepInfo.predicted = concrete_prediction;
        if (enablePHASTMDP && concrete_prediction) {
            inst->memDepInfo.predBranchHistLength =
                phast_pred.predBranchHistLength;
            inst->memDepInfo.predictorHash = phast_pred.predictorHash;
            ++stats.phastEffectivePreds;
            ++stats.phastPredictions;
        } else if (!concrete_prediction) {
            inst->memDepInfo.predBranchHistLength = 0;
            inst->memDepInfo.predictorHash = 0;
        }
    }

    if (store_entries.empty()) {
        if (enablePHASTMDP && phast_table_hit) {
            ++stats.phastDropInvalidSQDistance;
        }
        DPRINTF(MemDepUnit, "No dependency for inst PC "
                "%s [sn:%lli].\n", inst->pcState(), inst->seqNum);

        assert(inst_entry->memDeps == 0);

        inst->issueQue->markMemDepDone(inst);
    } else if (enableReplayBasedMDP && inst->isLoad() && mdp_pred) {
        DPRINTF(MemDepUnit, "Replay-based MDP: bypass IQ stall for load PC "
                "%s [sn:%lli], predicted producers: %lu, strict: %d\n",
                inst->pcState(), inst->seqNum, producing_stores.size(),
                strict_wait);

        inst->issueQue->markMemDepDone(inst);

        ++stats.conflictingLoads;
    } else {
        DPRINTF(MemDepUnit, "Adding to dependency list\n");
        for ([[maybe_unused]] auto producing_store : producing_stores)
            DPRINTF(MemDepUnit, "\tinst PC %s is dependent on [sn:%lli].\n",
                inst->pcState(), producing_store);

        for (auto store_entry : store_entries)
            store_entry->dependInsts.push_back(inst_entry);

        inst_entry->memDeps = store_entries.size();

        if (inst->isLoad()) {
            ++stats.conflictingLoads;
        } else {
            ++stats.conflictingStores;
        }
    }

    // for load-acquire store-release that could also be a barrier
    insertBarrierSN(inst);

    if (inst->isStore() || inst->isAtomic()) {
        DPRINTF(MemDepUnit, "Inserting store/atomic PC %s [sn:%lli].\n",
                inst->pcState(), inst->seqNum);

        if (enablePHASTMDP) {
            phastPred.insertStore(inst->pcState().instAddr(), inst->seqNum,
                                  inst->threadNumber);
        } else {
            depPred.insertStore(inst->pcState().instAddr(), inst->seqNum,
                    inst->threadNumber, cpu->curCycle());
        }

        ++stats.insertedStores;
    } else if (inst->isLoad()) {
        ++stats.insertedLoads;
    } else {
        panic("Unknown type! (most likely a barrier).");
    }
}

void
MemDepUnit::insertNonSpec(const DynInstPtr &inst)
{
    insertBarrier(inst);

    // Might want to turn this part into an inline function or something.
    // It's shared between both insert functions.
    if (inst->isStore() || inst->isAtomic()) {
        DPRINTF(MemDepUnit, "Inserting store/atomic PC %s [sn:%lli].\n",
                inst->pcState(), inst->seqNum);

        if (enablePHASTMDP) {
            phastPred.insertStore(inst->pcState().instAddr(), inst->seqNum,
                                  inst->threadNumber);
        } else {
            depPred.insertStore(inst->pcState().instAddr(), inst->seqNum,
                    inst->threadNumber, cpu->curCycle());
        }

        ++stats.insertedStores;
    } else if (inst->isLoad()) {
        ++stats.insertedLoads;
    } else {
        panic("Unknown type! (most likely a barrier).");
    }
}

void
MemDepUnit::insertBarrier(const DynInstPtr &barr_inst)
{
    ThreadID tid = barr_inst->threadNumber;

    MemDepEntryPtr inst_entry = std::make_shared<MemDepEntry>(barr_inst);

    // Add the MemDepEntry to the hash.
    memDepHash.insert(
        std::pair<InstSeqNum, MemDepEntryPtr>(barr_inst->seqNum, inst_entry));
#ifdef DEBUG
    MemDepEntry::memdep_insert++;
#endif

    // Add the instruction to the instruction list.
    instList[tid].push_back(barr_inst);

    inst_entry->listIt = --(instList[tid].end());

    insertBarrierSN(barr_inst);
}

void
MemDepUnit::regsReady(const DynInstPtr &inst)
{

}

void
MemDepUnit::nonSpecInstReady(const DynInstPtr &inst)
{

}

void
MemDepUnit::reschedule(const DynInstPtr &inst)
{
    instsToReplay.push_back(inst);
}

void
MemDepUnit::replay()
{
    DynInstPtr temp_inst;

    // For now this replay function replays all waiting memory ops.
    while (!instsToReplay.empty()) {
        temp_inst = instsToReplay.front();

        MemDepEntryPtr inst_entry = findInHash(temp_inst);

        DPRINTF(MemDepUnit, "Replaying mem instruction PC %s [sn:%lli].\n",
                temp_inst->pcState(), temp_inst->seqNum);

        inst_entry->inst->issueQue->retryMem(inst_entry->inst);

        instsToReplay.pop_front();
    }
}

void
MemDepUnit::completed(const DynInstPtr &inst)
{
    DPRINTF(MemDepUnit, "Completed mem instruction PC %s [sn:%lli].\n",
            inst->pcState(), inst->seqNum);

    ThreadID tid = inst->threadNumber;

    // Remove the instruction from the hash and the list.
    MemDepHashIt hash_it = memDepHash.find(inst->seqNum);

    assert(hash_it != memDepHash.end());

    instList[tid].erase((*hash_it).second->listIt);

    (*hash_it).second = NULL;

    memDepHash.erase(hash_it);
#ifdef DEBUG
    MemDepEntry::memdep_erase++;
#endif
}

void
MemDepUnit::completeInst(const DynInstPtr &inst)
{
    wakeDependents(inst);
    completed(inst);
    InstSeqNum barr_sn = inst->seqNum;

    if (inst->isWriteBarrier() || inst->isHtmCmd()) {
        assert(hasStoreBarrier());
        storeBarrierSNs.erase(barr_sn);
    }
    if (inst->isReadBarrier() || inst->isHtmCmd()) {
        assert(hasLoadBarrier());
        loadBarrierSNs.erase(barr_sn);
    }
    if (debug::MemDepUnit) {
        const char *barrier_type = nullptr;
        if (inst->isWriteBarrier() && inst->isReadBarrier())
            barrier_type = "Memory";
        else if (inst->isWriteBarrier())
            barrier_type = "Write";
        else if (inst->isReadBarrier())
            barrier_type = "Read";

        if (barrier_type) {
            DPRINTF(MemDepUnit, "%s barrier completed: %s SN:%lli\n",
                                barrier_type, inst->pcState(), inst->seqNum);
        }
    }
}

void
MemDepUnit::wakeDependents(const DynInstPtr &inst)
{
    // Only stores, atomics and barriers have dependents.
    if (!inst->isStore() && !inst->isAtomic() && !inst->isReadBarrier() &&
        !inst->isWriteBarrier() && !inst->isHtmCmd()) {
        return;
    }

    MemDepEntryPtr inst_entry = findInHash(inst);
    stats.dependentLoads += inst_entry->dependInsts.size();

    for (int i = 0; i < inst_entry->dependInsts.size(); ++i ) {
        MemDepEntryPtr woken_inst = inst_entry->dependInsts[i];

        if (!woken_inst->inst) {
            // Potentially removed mem dep entries could be on this list
            continue;
        }

        DPRINTF(MemDepUnit, "Waking up a dependent inst, "
                "[sn:%lli].\n",
                woken_inst->inst->seqNum);

        if (woken_inst->inst->memDepInfo.predicted && inst->isStore()) {
            auto &info = woken_inst->inst->memDepInfo;
            if (info.predStoreSizes.first == 0) {
                info.predStoreAddrs.first = inst->effAddr;
                info.predStoreSizes.first = inst->effSize;
            } else if (info.predStoreSizes.second == 0 &&
                       (info.predStoreAddrs.first != inst->effAddr ||
                        info.predStoreSizes.first != inst->effSize)) {
                info.predStoreAddrs.second = inst->effAddr;
                info.predStoreSizes.second = inst->effSize;
            }
        }

        assert(woken_inst->memDeps > 0);
        woken_inst->memDeps -= 1;

        if ((woken_inst->memDeps == 0) &&
            !woken_inst->squashed) {
            woken_inst->inst->issueQue->markMemDepDone(woken_inst->inst);
        }
    }

    inst_entry->dependInsts.clear();
}

MemDepUnit::MemDepEntry::MemDepEntry(const DynInstPtr &new_inst) :
    inst(new_inst)
{
#ifdef DEBUG
    ++memdep_count;

    DPRINTF(MemDepUnit,
            "Memory dependency entry created. memdep_count=%i %s\n",
            memdep_count, inst->pcState());
#endif
}

MemDepUnit::MemDepEntry::~MemDepEntry()
{
    for (int i = 0; i < dependInsts.size(); ++i) {
        dependInsts[i] = NULL;
    }
#ifdef DEBUG
    --memdep_count;

    DPRINTF(MemDepUnit,
            "Memory dependency entry deleted. memdep_count=%i %s\n",
            memdep_count, inst->pcState());
#endif
}

void
MemDepUnit::squash(const InstSeqNum &squashed_num, ThreadID tid)
{
    if (!instsToReplay.empty()) {
        ListIt replay_it = instsToReplay.begin();
        while (replay_it != instsToReplay.end()) {
            if ((*replay_it)->threadNumber == tid &&
                (*replay_it)->seqNum > squashed_num) {
                instsToReplay.erase(replay_it++);
            } else {
                ++replay_it;
            }
        }
    }

    ListIt squash_it = instList[tid].end();
    --squash_it;

    MemDepHashIt hash_it;

    while (!instList[tid].empty() &&
           (*squash_it)->seqNum > squashed_num) {

        DPRINTF(MemDepUnit, "Squashing inst [sn:%lli]\n",
                (*squash_it)->seqNum);

        loadBarrierSNs.erase((*squash_it)->seqNum);

        storeBarrierSNs.erase((*squash_it)->seqNum);

        hash_it = memDepHash.find((*squash_it)->seqNum);

        assert(hash_it != memDepHash.end());

        (*hash_it).second->squashed = true;

        (*hash_it).second = NULL;

        memDepHash.erase(hash_it);
#ifdef DEBUG
        MemDepEntry::memdep_erase++;
#endif

        instList[tid].erase(squash_it--);
    }

    // Tell the dependency predictor to squash as well.
    if (enablePHASTMDP) {
        phastPred.squash(squashed_num, tid);
    } else {
        depPred.squash(squashed_num, tid);
    }
}

void
MemDepUnit::violation(InstSeqNum store_seq_num, Addr store_pc,
        const DynInstPtr &violating_load, const BranchHistory &branchHistory)
{
    DPRINTF(MemDepUnit, "Passing violating PCs to mem dep predictor,"
            " load: %#x, store: %#x [sn:%lli]\n",
            violating_load->pcState().instAddr(), store_pc, store_seq_num);

    const bool had_mdp_prediction = violating_load->memDepInfo.predicted ||
                                    violating_load->mdpPredStrictWait ||
                                    !violating_load->mdpProducingStores.empty();
    if (!violating_load->memDepInfo.violationCounted) {
        if (had_mdp_prediction) {
            ++stats.mdpPredictedViolations;
        } else {
            ++stats.mdpUnpredictedViolations;
        }
        violating_load->memDepInfo.violationCounted = true;
    }

    if (enablePHASTMDP) {
        if (violating_load->memDepInfo.violationTrained ||
            violating_load->memDepInfo.storeQueueDistance < 0) {
            return;
        }
        phastPred.violation(violating_load->pcState().instAddr(),
                violating_load->seqNum, store_seq_num, store_pc,
                violating_load->memDepInfo.storeQueueDistance,
                violating_load->memDepInfo.predicted,
                violating_load->memDepInfo.predBranchHistLength,
                violating_load->memDepInfo.predictorHash, branchHistory);
        violating_load->memDepInfo.violationTrained = true;
        ++stats.phastViolationUpdates;
    } else {
        depPred.violation(store_pc, violating_load->pcState().instAddr());
    }
}

void
MemDepUnit::issue(const DynInstPtr &inst)
{
    DPRINTF(MemDepUnit, "Issuing instruction PC %#x [sn:%lli].\n",
            inst->pcState().instAddr(), inst->seqNum);

    if (enablePHASTMDP) {
        phastPred.issued(inst->pcState().instAddr(), inst->seqNum,
                         inst->isStore());
    } else {
        depPred.issued(inst->pcState().instAddr(), inst->seqNum,
                       inst->isStore());
    }
}

void
MemDepUnit::commit(const DynInstPtr &inst)
{
    if (!inst->isLoad() || !inst->memDepInfo.predicted) {
        return;
    }

    auto overlaps = [this](Addr a0, unsigned s0, Addr a1, unsigned s1) {
        if (s0 == 0 || s1 == 0) {
            return false;
        }
        const Addr l0 = a0 >> depCheckShift;
        const Addr l1 = (a0 + s0 - 1) >> depCheckShift;
        const Addr r0 = a1 >> depCheckShift;
        const Addr r1 = (a1 + s1 - 1) >> depCheckShift;
        return r1 >= l0 && r0 <= l1;
    };

    const bool has_predicted_store =
        inst->memDepInfo.predStoreSizes.first != 0 ||
        inst->memDepInfo.predStoreSizes.second != 0;
    const bool false_dep = has_predicted_store &&
        !overlaps(inst->effAddr, inst->effSize,
                  inst->memDepInfo.predStoreAddrs.first,
                  inst->memDepInfo.predStoreSizes.first) &&
        !overlaps(inst->effAddr, inst->effSize,
                  inst->memDepInfo.predStoreAddrs.second,
                  inst->memDepInfo.predStoreSizes.second);

    if (false_dep) {
        ++stats.mdpFalseDepAtCommit;
    }

    if (enablePHASTMDP) {
        phastPred.commit(inst->pcState().instAddr(), inst->effAddr,
                         inst->effSize, inst->memDepInfo.predStoreAddrs,
                         inst->memDepInfo.predStoreSizes,
                         inst->memDepInfo.predBranchHistLength,
                         inst->memDepInfo.predictorHash);
        ++stats.phastCommitUpdates;
    }
}

MemDepUnit::MemDepEntryPtr &
MemDepUnit::findInHash(const DynInstConstPtr &inst)
{
    MemDepHashIt hash_it = memDepHash.find(inst->seqNum);

    assert(hash_it != memDepHash.end());

    return (*hash_it).second;
}

void
MemDepUnit::dumpLists()
{
    for (ThreadID tid = 0; tid < MaxThreads; tid++) {
        cprintf("Instruction list %i size: %i\n",
                tid, instList[tid].size());

        ListIt inst_list_it = instList[tid].begin();
        int num = 0;

        while (inst_list_it != instList[tid].end()) {
            cprintf("Instruction:%i\nPC: %s\n[sn:%llu]\n[tid:%i]\nIssued:%i\n"
                    "Squashed:%i\n\n",
                    num, (*inst_list_it)->pcState(),
                    (*inst_list_it)->seqNum,
                    (*inst_list_it)->threadNumber,
                    (*inst_list_it)->isIssued(),
                    (*inst_list_it)->isSquashed());
            inst_list_it++;
            ++num;
        }
    }

    cprintf("Memory dependence hash size: %i\n", memDepHash.size());

#ifdef DEBUG
    cprintf("Memory dependence entries: %i\n", MemDepEntry::memdep_count);
#endif
}

} // namespace o3
} // namespace gem5
