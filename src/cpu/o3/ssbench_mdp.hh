/* Copyright (c) 2026. All rights reserved. */
#ifndef __CPU_O3_SSBENCH_MDP_HH__
#define __CPU_O3_SSBENCH_MDP_HH__

#include <map>
#include <vector>

#include "base/statistics.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/ssbench_mdp_model.hh"
#include "sim/sim_object.hh"

namespace gem5 {
struct SSBenchMDPParams;
namespace o3 {
class CPU;

/** ON-only object: OFF registers no additional parameters, files or stats. */
class SSBenchMDP : public SimObject
{
  public:
    explicit SSBenchMDP(const SSBenchMDPParams &p);
    void init() override;
    bool physicalIP() const { return model.physicalIP(); }
    std::vector<InstSeqNum> predict(const DynInstPtr &inst, bool &strict);
    void wait(const DynInstPtr &inst);
    void loadAddress(const DynInstPtr &inst);
    void storeAddress(const DynInstPtr &inst);
    void violation(const DynInstPtr &inst, Addr store_pc);
    void commit(const DynInstPtr &inst);
    void squash(InstSeqNum seq);
    void clear();

  private:
    struct Store
    {
        InstSeqNum seq;
        Addr pc, address;
        unsigned size;
        bool resolved, predicted, delayed;
    };
    struct Context
    {
        Addr key = 0, address = 0;
        unsigned size = 0, pendingStores = 0;
        uint64_t waitStart = 0;
        bool resolved = false, trained = false, waited = false;
        bool waitActive = false, delayed = false;
        bool dependent = false;
        std::vector<Store> stores;
    };
    CPU *cpu;
    SSBenchMDPModel model;
    std::map<InstSeqNum, Context> contexts;
    void feedback(Context &context, Addr store_pc, bool dependent);
    void resolve(Context &context);
    void finishWait(Context &context);
    bool overlap(Addr a, unsigned as, Addr b, unsigned bs) const;
    struct Stats : statistics::Group
    {
        explicit Stats(statistics::Group *parent);
        statistics::Scalar lookups, predictions, mappedStores, violations;
        statistics::Scalar allocations, evictions, dependentUpdates;
        statistics::Scalar independentUpdates, falseWaits, waitCycles, replayWaits;
    } stats;
};
} } // namespace gem5::o3
#endif
