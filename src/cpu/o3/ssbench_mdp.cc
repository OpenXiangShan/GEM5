/* Copyright (c) 2026. All rights reserved. */
#include "cpu/o3/ssbench_mdp.hh"

#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "params/SSBenchMDP.hh"

namespace gem5 { namespace o3 {

SSBenchMDP::SSBenchMDP(const SSBenchMDPParams &p)
    : SimObject(p), cpu(p.cpu), model(SSBenchMDPModel::parse(p.variant)),
      stats(this)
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
               "Loads entering MDP address replay")
{}

std::vector<InstSeqNum>
SSBenchMDP::predict(const DynInstPtr &inst, bool &strict)
{
    ++stats.lookups;
    auto &c = contexts[inst->seqNum];
    c.key = physicalIP() ? inst->mdpPhysicalIP : inst->pcState().instAddr();
    if (physicalIP()) {
        fatal_if(!inst->mdpPhysicalIPValid,
                 "Zen5 MDP requires the physical instruction address from fetch");
    }
    std::vector<InstSeqNum> producers;
    bool predicted = !model.pairs() && model.predict(c.key);
    const auto predictedPCs = model.pairs() ? model.producerPCs(c.key) :
                                            std::vector<uint64_t>{};
    // The virtual SQ is bounded (kmhv3: 128 entries). Keep address outcomes
    // separately from scheduling so training also covers squashed violations.
    if (inst->sqIt._cq) {
        for (auto it = inst->sqIt._cq->begin(); it != inst->sqIt; ++it) {
            if (!it->valid() || !it->instruction()) continue;
            const auto &st = it->instruction();
            if (st->seqNum >= inst->seqNum) break;
            const bool ready = it->addrReady();
            const bool pairPrediction = model.pairs() &&
                std::find(predictedPCs.begin(), predictedPCs.end(),
                          st->pcState().instAddr()) != predictedPCs.end();
            c.pendingStores += !ready;
            c.stores.push_back({st->seqNum, st->pcState().instAddr(),
                               st->physEffAddr, st->effSize, ready,
                               predicted || pairPrediction, false});
            if (!ready && (predicted || pairPrediction))
                producers.push_back(st->seqNum);
        }
    }
    strict = predicted; // Existing LSQ strict replay waits for every older STA.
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
    if (dependent) ++stats.dependentUpdates;
    else ++stats.independentUpdates;
}

void
SSBenchMDP::resolve(Context &c)
{
    if (!c.resolved || c.trained) return;
    if (c.pendingStores) return;
    // Aggregate all live instances per store PC. Apple store selection is
    // not recovered by SSBench: full store PC is an explicit assumption.
    std::map<Addr, bool> pairOutcomes;
    for (auto it = c.stores.rbegin(); it != c.stores.rend(); ++it) {
        const bool dep = overlap(c.address, c.size, it->address, it->size);
        c.dependent |= dep && (physicalIP() || model.pairs() || it->delayed);
        if (model.pairs()) pairOutcomes[it->pc] |= dep;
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
SSBenchMDP::violation(const DynInstPtr &inst, Addr store_pc)
{
    if (inst->memDepInfo.violationTrained) return;
    ++stats.violations;
    auto it = contexts.find(inst->seqNum);
    if (it != contexts.end() && !it->second.trained) {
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
    contexts.clear();
}

} } // namespace gem5::o3
