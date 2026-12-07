/* Copyright (c) 2026. All rights reserved. */
#include "cpu/o3/mascot.hh"

#include "cpu/o3/cpu.hh"
#include "cpu/o3/iew.hh"

namespace gem5::o3
{

Mascot::Mascot(const MascotParams &p)
    : SimObject(p), tables(true, p.compact), stats(this)
{}

void
Mascot::init()
{
    auto *cpu = static_cast<CPU *>(params().cpu);
    fatal_if(cpu->numThreads != 1, "MASCOT experiment requires one thread");
    cpu->getIEW()->instQueue.setMascot(this);
}

MascotTables::Prediction
Mascot::predict(Addr pc, InstSeqNum seq, const BranchHistory &history)
{
    std::array<uint64_t, MascotTables::Banks> hashes{};
    uint64_t hash = 0;
    unsigned count = 0;
    unsigned bank = 1;
    for (const auto &branch : history) {
        if (branch.seqNum >= seq)
            continue;
        // Rotate before mixing each direction; indirect target is folded to
        // five bits. Keys are saved at lookup, never recomputed at commit.
        hash = (hash << 1) | (hash >> 63);
        hash ^= branch.taken;
        if (branch.indirect) {
            uint64_t target = branch.target;
            while (target) {
                hash ^= target & 31;
                target >>= 5;
            }
        }
        ++count;
        if (bank < MascotTables::Banks &&
            count == MascotTables::Histories[bank])
            hashes[bank++] = hash;
        if (count == 128)
            break;
    }
    while (bank < MascotTables::Banks)
        hashes[bank++] = hash;
    auto p = tables.predict(pc, hashes);
    ++stats.lookups;
    if (p.distance)
        ++stats.dependentPredictions;
    else if (p.bank >= 0)
        ++stats.nondependentHits;
    return p;
}

void
Mascot::update(MascotContext &context, bool violation)
{
    if (context.trained)
        return;
    context.trained = true;
    if (context.actualDistance > 127) {
        ++stats.outOfRangeDistances;
        return;
    }
    if (violation)
        ++stats.violationUpdates;
    else
        ++stats.commitUpdates;
    const unsigned actual = context.actualDistance;
    const unsigned predicted = context.prediction.distance;
    if (actual)
        ++stats.resolvedDependencies;
    if (actual == predicted)
        ++stats.correctPredictions;
    else if (!actual)
        ++stats.falseDependencies;
    else if (!predicted)
        ++stats.missedDependencies;
    else
        ++stats.wrongDistances;
    auto result = tables.train(context.prediction, actual);
    if (result.allocatedBank >= 0) {
        if (actual)
            ++stats.dependentAllocations;
        else
            ++stats.nondependentAllocations;
    } else if (actual != predicted) {
        ++stats.allocationFailures;
    }
    if (result.replacement)
        ++stats.replacements;
    if (result.aged)
        ++stats.agingEvents;
}

Mascot::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(lookups, statistics::units::Count::get(), "Load lookups"),
      ADD_STAT(dependentPredictions, statistics::units::Count::get(),
               "Nonzero predicted store distances"),
      ADD_STAT(nondependentHits, statistics::units::Count::get(),
               "Explicit nondependence table hits"),
      ADD_STAT(mappedPredictions, statistics::units::Count::get(),
               "Predictions mapped to an outstanding producer"),
      ADD_STAT(unmappedPredictions, statistics::units::Count::get(),
               "Predicted store no longer outstanding"),
      ADD_STAT(commitUpdates, statistics::units::Count::get(),
               "Committed load updates"),
      ADD_STAT(violationUpdates, statistics::units::Count::get(),
               "Resolve-time updates before violating load squash"),
      ADD_STAT(falseDependencies, statistics::units::Count::get(),
               "Predicted dependence with observed distance zero"),
      ADD_STAT(missedDependencies, statistics::units::Count::get(),
               "Observed dependence with predicted distance zero"),
      ADD_STAT(wrongDistances, statistics::units::Count::get(),
               "Nonzero predicted distance differs from observed distance"),
      ADD_STAT(dependentAllocations, statistics::units::Count::get(),
               "New dependent entries"),
      ADD_STAT(nondependentAllocations, statistics::units::Count::get(),
               "New context-specific nondependent entries"),
      ADD_STAT(replacements, statistics::units::Count::get(),
               "Useful-zero valid entries replaced"),
      ADD_STAT(allocationFailures, statistics::units::Count::get(),
               "Mispredictions with no allocatable longer-history entry"),
      ADD_STAT(agingEvents, statistics::units::Count::get(),
               "First blocked sets aged after two failed attempts"),
      ADD_STAT(outOfRangeDistances, statistics::units::Count::get(),
               "Observed distances outside seven-bit range"),
      ADD_STAT(resolvedDependencies, statistics::units::Count::get(),
               "Training instances with nonzero observed distance"),
      ADD_STAT(correctPredictions, statistics::units::Count::get(),
               "Training instances with exact distance match")
{}

} // namespace gem5::o3
