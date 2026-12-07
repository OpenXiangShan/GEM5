// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_PG_MDP_HH__
#define __CPU_O3_PG_MDP_HH__

#include <cstdint>
#include <deque>
#include <unordered_map>
#include <unordered_set>

namespace gem5::o3
{

/** Simulator-side equivalent of static load opcode labels (PG-MDP III-B).
 * Train only on architectural warmup memory operations in program order.
 * After freeze(), neither new PCs nor ROI accesses can change labels.
 */
class PGMDP
{
  private:
    struct Range { uint64_t address; unsigned size; };
    struct Counts { uint64_t executions = 0; uint64_t near = 0; };
    unsigned distance;
    uint64_t minExecutions;
    unsigned maxNearPercent;
    bool frozen = false;
    std::deque<Range> stores;
    std::unordered_map<uint64_t, Counts> profile;
    std::unordered_set<uint64_t> labels;
    uint64_t samples = 0;
    uint64_t nearSamples = 0;
    uint64_t staticPCs = 0;

  public:
    PGMDP(unsigned distance, uint64_t min_executions, unsigned max_near_percent)
        : distance(distance), minExecutions(min_executions),
          maxNearPercent(max_near_percent)
    {}

    void
    recordStore(uint64_t address, unsigned size)
    {
        if (frozen || !size)
            return;
        stores.push_front({address, size});
        if (stores.size() > distance)
            stores.pop_back();
    }

    void
    recordLoad(uint64_t pc, uint64_t address, unsigned size)
    {
        if (frozen || !size)
            return;
        auto &entry = profile[pc];
        ++entry.executions;
        ++samples;
        // Byte overlap also catches differing access sizes and offsets.
        for (const auto &store : stores) {
            if (address <= store.address + store.size - 1 &&
                store.address <= address + size - 1) {
                ++entry.near;
                ++nearSamples;
                break;
            }
        }
    }

    void
    freeze()
    {
        if (frozen)
            return;
        for (const auto &[pc, entry] : profile) {
            if (entry.executions >= minExecutions &&
                entry.near * 100 <= entry.executions * maxNearPercent)
                labels.insert(pc);
        }
        staticPCs = profile.size();
        profile.clear();
        profile.rehash(0);
        stores.clear();
        frozen = true;
    }

    bool bypass(uint64_t pc) const { return frozen && labels.count(pc); }
    bool isFrozen() const { return frozen; }
    uint64_t annotatedPCs() const { return labels.size(); }
    uint64_t profiledPCs() const { return frozen ? staticPCs : profile.size(); }
    uint64_t loadSamples() const { return samples; }
    uint64_t nearLoadSamples() const { return nearSamples; }
    const std::unordered_set<uint64_t> &annotatedLoads() const { return labels; }

    /** The same frozen label guards SSIT/LFST training after a rollback. */
    template<class Predictor>
    bool
    train(Predictor &predictor, uint64_t store_pc, uint64_t load_pc) const
    {
        if (bypass(load_pc))
            return false;
        predictor.violation(store_pc, load_pc);
        return true;
    }
};

} // namespace gem5::o3

#endif
