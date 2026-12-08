// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_PG_MDP_HH__
#define __CPU_O3_PG_MDP_HH__

#include <algorithm>
#include <cstdint>
#include <deque>
#include <ostream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace gem5::o3
{

/** Warmup-only static labels with optional online violation revocation.
 * Audit observations never participate in either classifier or revocation.
 */
class PGMDP
{
  private:
    struct Range { uint64_t address; unsigned size; };
    struct Counts {
        uint64_t executions = 0, near = 0, near64 = 0, near128 = 0;
        uint64_t warmupViolations = 0;
        uint64_t roiExecutions = 0, roiNear = 0, roiNear64 = 0, roiNear128 = 0;
        uint64_t violations = 0, bypassViolations = 0, bypasses = 0;
    };
    unsigned distance;
    uint64_t minExecutions;
    unsigned maxNearPercent;
    // 0: paper's permanent bypass; 1: sticky hashed revocation; 2: SSIT valid.
    unsigned policy;
    unsigned revokeThreshold;
    bool excludeWarmupViolators;
    bool audit;
    bool frozen = false;
    std::vector<uint8_t> revoked;
    std::deque<Range> stores;
    std::unordered_map<uint64_t, Counts> profile;
    std::unordered_set<uint64_t> labels;
    uint64_t samples = 0, nearSamples = 0, staticPCs = 0;
    uint64_t warmupViolations = 0, revocations = 0;

    unsigned
    revokeIndex(uint64_t pc) const
    {
        // XOR folding, matching Store Sets when entries == SSITSize.
        unsigned width = 0;
        for (unsigned n = revoked.size(); n > 1; n >>= 1)
            ++width;
        unsigned index = 0;
        while (pc) {
            index ^= pc & (revoked.size() - 1);
            pc >>= width;
        }
        return index;
    }

  public:
    PGMDP(unsigned distance, uint64_t min_executions, unsigned max_near_percent,
          unsigned policy = 0, unsigned entries = 1024, unsigned threshold = 1,
          bool exclude_warmup_violators = false, bool audit = false)
        : distance(distance), minExecutions(min_executions),
          maxNearPercent(max_near_percent), policy(policy),
          revokeThreshold(threshold),
          excludeWarmupViolators(exclude_warmup_violators), audit(audit),
          revoked(policy == 1 ? entries : 0, 0)
    {}

    void
    recordStore(uint64_t address, unsigned size)
    {
        if (!size || (frozen && !audit))
            return;
        stores.push_front({address, size});
        if (stores.size() > (audit ? std::max(128u, distance) : distance))
            stores.pop_back();
    }

    void
    recordLoad(uint64_t pc, uint64_t address, unsigned size)
    {
        if (!size || (frozen && !audit))
            return;
        unsigned nearest = 0, index = 0;
        for (const auto &store : stores) {
            ++index;
            if (address <= store.address + store.size - 1 &&
                store.address <= address + size - 1) {
                nearest = index;
                break;
            }
        }
        auto &entry = profile[pc];
        const bool near = nearest && nearest <= distance;
        const bool near64 = nearest && nearest <= 64;
        const bool near128 = nearest && nearest <= 128;
        if (frozen) {
            ++entry.roiExecutions;
            entry.roiNear += near;
            entry.roiNear64 += near64;
            entry.roiNear128 += near128;
        } else {
            ++entry.executions;
            entry.near += near;
            entry.near64 += near64;
            entry.near128 += near128;
            ++samples;
            nearSamples += near;
        }
    }

    void
    freeze()
    {
        if (frozen)
            return;
        for (const auto &[pc, entry] : profile) {
            if (entry.executions >= minExecutions &&
                entry.near * 100 <= entry.executions * maxNearPercent &&
                (!excludeWarmupViolators || !entry.warmupViolations))
                labels.insert(pc);
        }
        staticPCs = profile.size();
        if (!audit) {
            profile.clear();
            profile.rehash(0);
        }
        stores.clear();
        frozen = true;
    }

    bool annotated(uint64_t pc) const { return frozen && labels.count(pc); }
    bool
    bypass(uint64_t pc, bool ssit_valid = false) const
    {
        if (!annotated(pc))
            return false;
        if (policy == 1)
            return revoked[revokeIndex(pc)] < revokeThreshold;
        return policy != 2 || !ssit_valid;
    }
    bool usesSSITValid() const { return policy == 2; }
    bool isFrozen() const { return frozen; }
    uint64_t annotatedPCs() const { return labels.size(); }
    uint64_t profiledPCs() const { return frozen ? staticPCs : profile.size(); }
    uint64_t loadSamples() const { return samples; }
    uint64_t nearLoadSamples() const { return nearSamples; }
    uint64_t warmupViolationCount() const { return warmupViolations; }
    uint64_t revocationCount() const { return revocations; }
    const std::unordered_set<uint64_t> &annotatedLoads() const { return labels; }
    void recordBypass(uint64_t pc) { if (audit) ++profile[pc].bypasses; }

    // Called once per dynamic violating load, before native training.
    void
    recordViolation(uint64_t pc)
    {
        if (!frozen) {
            ++warmupViolations;
            ++profile[pc].warmupViolations;
            return;
        }
        if (audit) {
            ++profile[pc].violations;
            profile[pc].bypassViolations += bypass(pc);
        }
        if (policy == 1 && annotated(pc)) {
            auto &count = revoked[revokeIndex(pc)];
            if (count < revokeThreshold && ++count == revokeThreshold)
                ++revocations;
        }
    }

    template<class Predictor>
    bool
    train(Predictor &predictor, uint64_t store_pc, uint64_t load_pc) const
    {
        if (policy == 0 && bypass(load_pc))
            return false;
        predictor.violation(store_pc, load_pc);
        return true;
    }

    void
    writeAudit(std::ostream &out) const
    {
        std::vector<uint64_t> pcs;
        for (const auto &[pc, entry] : profile)
            pcs.push_back(pc);
        std::sort(pcs.begin(), pcs.end());
        out << "pc,label,warmup_exec,warmup_near,warmup_near64,warmup_near128,"
               "warmup_violations,roi_exec,roi_near,roi_near64,roi_near128,"
               "roi_violations,bypass_violations,bypasses\n";
        for (auto pc : pcs) {
            const auto &e = profile.at(pc);
            out << "0x" << std::hex << pc << std::dec << ',' << annotated(pc)
                << ',' << e.executions << ',' << e.near << ',' << e.near64
                << ',' << e.near128 << ',' << e.warmupViolations
                << ',' << e.roiExecutions << ',' << e.roiNear
                << ',' << e.roiNear64 << ',' << e.roiNear128
                << ',' << e.violations << ',' << e.bypassViolations
                << ',' << e.bypasses << '\n';
        }
    }
};

} // namespace gem5::o3

#endif
