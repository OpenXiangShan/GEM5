/* Copyright (c) 2026. All rights reserved. */
#ifndef __CPU_O3_MASCOT_HH__
#define __CPU_O3_MASCOT_HH__

#include "base/statistics.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/mascot_tables.hh"
#include "params/Mascot.hh"
#include "sim/sim_object.hh"

namespace gem5::o3
{

class Mascot : public SimObject
{
  public:
    PARAMS(Mascot);
    explicit Mascot(const MascotParams &p);
    void init() override;
    MascotTables::Prediction predict(Addr pc, InstSeqNum seq,
                                     const BranchHistory &history);
    void update(MascotContext &context, bool violation);
    MascotTables tables;

    struct Stats : public statistics::Group
    {
        explicit Stats(statistics::Group *parent);
        statistics::Scalar lookups;
        statistics::Scalar dependentPredictions;
        statistics::Scalar nondependentHits;
        statistics::Scalar mappedPredictions;
        statistics::Scalar unmappedPredictions;
        statistics::Scalar commitUpdates;
        statistics::Scalar violationUpdates;
        statistics::Scalar falseDependencies;
        statistics::Scalar missedDependencies;
        statistics::Scalar wrongDistances;
        statistics::Scalar dependentAllocations;
        statistics::Scalar nondependentAllocations;
        statistics::Scalar replacements;
        statistics::Scalar allocationFailures;
        statistics::Scalar agingEvents;
        statistics::Scalar outOfRangeDistances;
        statistics::Scalar resolvedDependencies;
        statistics::Scalar correctPredictions;
    } stats;
};

} // namespace gem5::o3
#endif
