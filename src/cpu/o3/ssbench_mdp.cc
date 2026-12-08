/* Copyright (c) 2026. All rights reserved. */
#include "cpu/o3/ssbench_mdp.hh"

#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "params/SSBenchMDP.hh"

namespace gem5 { namespace o3 {

SSBenchMDP::SSBenchMDP(const SSBenchMDPParams &p)
    : SimObject(p), cpu(p.cpu), model(p.variant.find("hybrid_") == 0 ? SSBenchMDPModel::Kind::Off :
            SSBenchMDPModel::parse(p.variant),
            p.variant.find("hybrid_") == 0 ? 0 : p.entries,
            p.threshold, p.decay, p.index_shift, p.ways),
      isHybrid(p.variant.find("hybrid_") == 0),
      useHistory(p.variant == "hybrid_history"),
      useDistance(p.variant == "hybrid_distance"),
      delayedOnly(p.delayed_only), nearestOnly(p.nearest_only), stateless(p.stateless),
      baseTable(useHistory ? 128 : 256), historyTable(128), stats(this)
{}

void
SSBenchMDP::init()
{
    SimObject::init();
    fatal_if(cpu->numThreads != 1, "SSBench MDP requires single-thread kmhv3");
    cpu->ssbenchMDP = this;
    cpu->getIEW()->instQueue.setSSBenchMDP(this);
}

SSBenchMDP::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(lookups, statistics::units::Count::get(), "Load lookups"),
      ADD_STAT(predictions, statistics::units::Count::get(),
               "Dependent predictions"),
      ADD_STAT(mappedStores, statistics::units::Count::get(),
               "Mapped older stores"),
      ADD_STAT(violations, statistics::units::Count::get(),
               "Unique RAW training events"),
      ADD_STAT(allocations, statistics::units::Count::get(),
               "Prediction allocations"),
      ADD_STAT(evictions, statistics::units::Count::get(),
               "Valid entry replacements"),
      ADD_STAT(dependentUpdates, statistics::units::Count::get(),
               "Dependent feedback"),
      ADD_STAT(independentUpdates, statistics::units::Count::get(),
               "Independent feedback"),
      ADD_STAT(falseWaits, statistics::units::Count::get(),
               "Predicted loads with no overlapping older store"),
      ADD_STAT(waitCycles, statistics::units::Cycle::get(),
               "Observed MDP replay registration to final predicted store address"),
      ADD_STAT(replayWaits, statistics::units::Count::get(),
               "Loads entering MDP address replay"),
      ADD_STAT(activeEvictions, statistics::units::Count::get(), "Active victims"),
      ADD_STAT(sameLoadEvictions, statistics::units::Count::get(), "Same load tag victims"),
      ADD_STAT(activations, statistics::units::Count::get(), "Confidence activation"),
      ADD_STAT(demotions, statistics::units::Count::get(), "Confidence demotion"),
      ADD_STAT(readyDependentUpdates, statistics::units::Count::get(), "No-delay positive feedback"),
      ADD_STAT(delayedDependentUpdates, statistics::units::Count::get(), "Delayed positive feedback"),
      ADD_STAT(readyAllocations, statistics::units::Count::get(), "Allocations with no delayed store"),
      ADD_STAT(delayedAllocations, statistics::units::Count::get(), "Allocations with a delayed store"),
      ADD_STAT(violationMisses, statistics::units::Count::get(), "Violation pair not resident at feedback"),
      ADD_STAT(violationLowConfidence, statistics::units::Count::get(), "Violation resident but inactive at feedback"),
      ADD_STAT(violationCovered, statistics::units::Count::get(), "Violation active at feedback"),
      ADD_STAT(violationAfterFeedback, statistics::units::Count::get(), "Violation after context already trained"),
      ADD_STAT(multiInstanceLoads, statistics::units::Count::get(), "Loads with repeated predicted store PC"),
      ADD_STAT(extraInstances, statistics::units::Count::get(), "Additional predicted same-PC instances"),
      ADD_STAT(hybridOverrides, statistics::units::Count::get(), "Exact override selections"),
      ADD_STAT(hybridFallbacks, statistics::units::Count::get(), "Store Sets fallback selections"),
      ADD_STAT(hybridComplexLoads, statistics::units::Count::get(), "Fallback due to multiple store PCs"),
      ADD_STAT(hybridDistanceMisses, statistics::units::Count::get(), "Fallback for unmatched SQ distance"),
      ADD_STAT(hybridDistanceCovered, statistics::units::Count::get(), "Matched exact store distance")
{}

std::vector<InstSeqNum>
SSBenchMDP::predict(const DynInstPtr &inst, bool &strict,
    const BranchHistory &history, const std::vector<InstSeqNum> &fallback)
{
    ++stats.lookups;
    auto &c = contexts[inst->seqNum];
    c.key = physicalIP() ? inst->mdpPhysicalIP : inst->pcState().instAddr();
    if (physicalIP()) {
        fatal_if(!inst->mdpPhysicalIPValid,
                 "Zen5 MDP requires the physical instruction address from fetch");
    }
    if (useHistory) {
        unsigned count = 0;
        for (const auto &branch : history) {
            if (branch.seqNum >= inst->seqNum) continue;
            c.history = (c.history << 3) ^ (branch.pc >> 1) ^
                        (branch.target >> 2) ^ unsigned(branch.taken);
            if (++count == 4) break;
        }
    }
    std::vector<InstSeqNum> producers;
    bool predicted = !isHybrid && !model.pairs() && model.predict(c.key);
    const auto predictedPCs = model.pairs() ? model.producerPCs(c.key) :
                                            std::vector<uint64_t>{};
    SSBenchHybridTable::Entry *exact = nullptr;
    if (isHybrid) {
        if (useHistory) exact = historyTable.find(c.key, c.history);
        if (!exact || !exact->usable()) exact = baseTable.find(c.key);
        if (exact && !exact->usable()) {
            if (exact->complex) ++stats.hybridComplexLoads;
            exact = nullptr;
        }
    }
    // Keep the original dispatch snapshot for controlled legacy ablations.
    if (inst->sqIt._cq) {
        for (auto it = inst->sqIt._cq->begin(); it != inst->sqIt; ++it) {
            if (!it->valid() || !it->instruction()) continue;
            const auto &st = it->instruction();
            if (st->seqNum >= inst->seqNum) break;
            const bool ready = it->addrReady();
            // Iterators carry the monotonic logical SQ index across ring wrap.
            const auto distance = static_cast<unsigned>(inst->sqIt - it - 1);
            const bool pairPrediction = model.pairs() &&
                std::find(predictedPCs.begin(), predictedPCs.end(),
                          st->pcState().instAddr()) != predictedPCs.end();
            bool selected = predicted || pairPrediction;
            if (isHybrid) {
                selected = exact ? st->pcState().instAddr() == exact->store &&
                    (!useDistance || distance == exact->distance ||
                     (exact->distanceCount > 1 && distance == exact->distance2)) :
                    std::find(fallback.begin(), fallback.end(), st->seqNum) !=
                        fallback.end();
            }
            c.pendingStores += !ready;
            c.stores.push_back({st->seqNum, st->pcState().instAddr(),
                               st->physEffAddr, st->effSize, ready,
                               selected, false, distance});
            if (!ready && selected) producers.push_back(st->seqNum);
        }
    }
    if (exact && useDistance && std::none_of(c.stores.begin(), c.stores.end(),
            [](const Store &st) { return st.predicted; })) {
        ++stats.hybridDistanceMisses;
        exact = nullptr;
    } else if (exact && useDistance) {
        ++stats.hybridDistanceCovered;
    }
    if (isHybrid) {
        if (exact) {
            strict = false;
            ++stats.hybridOverrides;
        } else {
            producers = fallback;
            for (auto &st : c.stores)
                st.predicted = std::find(fallback.begin(), fallback.end(), st.seq)
                               != fallback.end();
            ++stats.hybridFallbacks;
        }
    } else {
        strict = predicted;
    }
    std::vector<Addr> seen;
    unsigned extra = 0;
    // Diagnose how much all-instance SL-S synchronization adds.
    for (auto it = c.stores.rbegin(); it != c.stores.rend(); ++it) {
        if (!it->predicted) continue;
        if (std::find(seen.begin(), seen.end(), it->pc) != seen.end()) {
            ++extra;
            if (nearestOnly) {
                it->predicted = false;
                producers.erase(std::remove(producers.begin(), producers.end(),
                                            it->seq), producers.end());
            }
        } else seen.push_back(it->pc);
    }
    if (extra) { ++stats.multiInstanceLoads; stats.extraInstances += extra; }
    c.waited = !producers.empty();
    if (predicted || c.waited) ++stats.predictions;
    stats.mappedStores += producers.size();
    return producers;
}

bool
SSBenchMDP::overlap(Addr a, unsigned as, Addr b, unsigned bs) const
{
    return as && bs && a <= b + bs - 1 && b <= a + as - 1;
}

void
SSBenchMDP::feedback(Context &c, Addr store_pc, bool dependent)
{
    auto update = model.train(c.key, store_pc, dependent);
    if (update.allocated) ++stats.allocations;
    if (update.evicted) ++stats.evictions;
    if (update.activeVictim) ++stats.activeEvictions;
    if (update.sameLoadVictim) ++stats.sameLoadEvictions;
    if (update.activated) ++stats.activations;
    if (update.demoted) ++stats.demotions;
    if (update.allocated) {
        if (c.delayed) ++stats.delayedAllocations;
        else ++stats.readyAllocations;
    }
    if (dependent) ++stats.dependentUpdates;
    else ++stats.independentUpdates;
    if (dependent && !c.delayed) ++stats.readyDependentUpdates;
    if (dependent && c.delayed) ++stats.delayedDependentUpdates;
}

void
SSBenchMDP::resolve(Context &c)
{
    if (!c.resolved || c.trained) return;
    if (c.pendingStores) return;
    // Aggregate all live instances per store PC. Apple store selection is
    // not recovered by SSBench: full store PC is an explicit assumption.
    std::map<Addr, bool> pairOutcomes;
    if (isHybrid) {
        auto update = [&](SSBenchHybridTable &table, uint16_t history) {
            auto *entry = table.find(c.key, history);
            if (!entry) return;
            bool seen = false, dependent = false;
            for (const auto &store : c.stores) {
                if (store.pc != entry->store) continue;
                seen = true;
                dependent |= overlap(c.address, c.size, store.address, store.size);
            }
            if (seen) table.feedback(c.key, dependent, history, !stateless);
        };
        update(baseTable, 0);
        if (useHistory) update(historyTable, c.history);
        c.trained = true;
        return;
    }
    for (auto it = c.stores.rbegin(); it != c.stores.rend(); ++it) {
        const bool dep = overlap(c.address, c.size, it->address, it->size);
        c.dependent |= dep && (physicalIP() || model.pairs() || it->delayed);
        if (model.pairs()) {
            if (dep) {
                if (it->delayed) ++stats.delayedDependentUpdates;
                else ++stats.readyDependentUpdates;
            }
            if (!delayedOnly || it->delayed)
                pairOutcomes[it->pc] |= dep;
        }
    }
    for (const auto &[pc, dependent] : pairOutcomes)
        feedback(c, pc, dependent);
    // Intel only updates when a preceding delayed store exists; AMD also
    // updates lone loads. The exact commercial feedback cycle is unknown.
    if (!model.pairs() && (physicalIP() || c.delayed))
        feedback(c, 0, c.dependent);
    if (c.waited && !c.dependent) ++stats.falseWaits;
    c.trained = true;
}

void
SSBenchMDP::wait(const DynInstPtr &inst)
{
    auto it = contexts.find(inst->seqNum);
    if (it == contexts.end() || it->second.waitActive) return;
    auto &c = it->second;
    c.waitActive = true;
    c.waitStart = cpu->curCycle();
    ++stats.replayWaits;
    finishWait(c);
}

void
SSBenchMDP::finishWait(Context &c)
{
    if (c.waitActive && std::none_of(c.stores.begin(), c.stores.end(),
            [](const Store &s) { return s.predicted && !s.resolved; })) {
        stats.waitCycles += uint64_t(cpu->curCycle()) - c.waitStart;
        c.waitActive = false;
    }
}

void
SSBenchMDP::loadAddress(const DynInstPtr &inst)
{
    auto it = contexts.find(inst->seqNum);
    if (it == contexts.end() || it->second.resolved) return;
    auto &c = it->second;
    c.address = inst->physEffAddr;
    c.size = inst->effSize;
    c.resolved = true;
    for (auto &s : c.stores) {
        s.delayed = !s.resolved;
        c.delayed |= s.delayed;
    }
    resolve(c);
}

void
SSBenchMDP::storeAddress(const DynInstPtr &inst)
{
    if (!inst->effAddrValid() || inst->getFault() != NoFault) return;
    for (auto &[seq, c] : contexts) {
        if (seq <= inst->seqNum || (c.trained && !c.waitActive)) continue;
        auto store = std::lower_bound(c.stores.begin(), c.stores.end(),
            inst->seqNum, [](const Store &s, InstSeqNum seq) {
                return s.seq < seq;
            });
        if (store == c.stores.end() || store->seq != inst->seqNum ||
            store->resolved) continue;
        store->address = inst->physEffAddr;
        store->size = inst->effSize;
        store->resolved = true;
        --c.pendingStores;
        finishWait(c);
        resolve(c);
    }
}

void
SSBenchMDP::violation(const DynInstPtr &inst, InstSeqNum store_seq, Addr store_pc)
{
    if (inst->memDepInfo.violationTrained) return;
    ++stats.violations;
    auto it = contexts.find(inst->seqNum);
    if (it != contexts.end()) {
        const auto *entry = model.find(it->second.key, store_pc);
        if (!entry) ++stats.violationMisses;
        else if (!model.profile().predicts(entry->counter))
            ++stats.violationLowConfidence;
        else ++stats.violationCovered;
        if (it->second.trained) ++stats.violationAfterFeedback;
        if (isHybrid) {
            unsigned distance = 0;
            for (const auto &store : it->second.stores)
                if (store.seq == store_seq) distance = store.distance;
            baseTable.violation(it->second.key, store_pc, distance, 0, true);
            if (useHistory)
                historyTable.violation(it->second.key, store_pc, distance,
                                       it->second.history, true);
            it->second.trained = true;
        }
    }
    if (!isHybrid && it != contexts.end() && !it->second.trained) {
        // Train immediately before squash, even if another older STA remains
        // unresolved. Do not count the same dynamic violation at commit again.
        feedback(it->second, store_pc, true);
        it->second.trained = true;
    }
    inst->memDepInfo.violationTrained = true;
}

void
SSBenchMDP::commit(const DynInstPtr &inst)
{
    auto it = contexts.find(inst->seqNum);
    if (it == contexts.end()) return;
    resolve(it->second);
    contexts.erase(it);
}

void
SSBenchMDP::squash(InstSeqNum seq)
{
    contexts.erase(contexts.upper_bound(seq), contexts.end());
}

void
SSBenchMDP::clear()
{
    model.clear();
    baseTable.clear();
    historyTable.clear();
    contexts.clear();
}

} } // namespace gem5::o3
