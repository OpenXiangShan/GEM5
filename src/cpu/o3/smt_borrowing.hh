// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_O3_SMT_BORROWING_HH__
#define __CPU_O3_SMT_BORROWING_HH__

#include <algorithm>
#include <optional>

#include "base/types.hh"
#include "cpu/o3/limits.hh"

namespace gem5
{
namespace o3
{

constexpr unsigned
saturatingSub(unsigned capacity, unsigned used)
{
    return capacity > used ? capacity - used : 0;
}

/** One resource's DynamicBorrowing policy, in ROB groups or queue entries. */
class SmtBorrowing
{
  private:
    const unsigned holdCycles;
    unsigned remaining[MaxThreads] = {};
    unsigned duration[MaxThreads] = {};

  public:
    const unsigned baseReserve;
    const unsigned donorReserve;

    SmtBorrowing(unsigned base, unsigned donor, unsigned hold)
        : holdCycles(hold), baseReserve(base), donorReserve(donor)
    {}

    bool isDonor(ThreadID tid) const { return remaining[tid] != 0; }

    // Charge the cycle at the owning stage's sampling point. ROB charges
    // before the update, LQ/SQ after all threads have been updated.
    void tick(ThreadID tid) { ++duration[tid]; }
    void clearDonor(ThreadID tid) { remaining[tid] = 0; }
    void reset(ThreadID tid) { remaining[tid] = duration[tid] = 0; }

    // Every configured peer keeps at least its current occupancy, even
    // when it is inactive or has already borrowed above its new limit.
    template<class Used>
    unsigned
    limit(ThreadID tid, ThreadID num_threads, unsigned capacity, Used used) const
    {
        if (tid < 0 || tid >= num_threads) {
            return 0;
        }
        const unsigned resume = std::min(baseReserve, donorReserve);
        unsigned reserved = 0;
        for (ThreadID other = 0; other < num_threads; ++other) {
            if (other != tid) {
                const unsigned floor = isDonor(other) ? resume : baseReserve;
                reserved += std::max<unsigned>(floor, used(other));
            }
        }
        return saturatingSub(capacity, reserved);
    }

    struct Transition
    {
        bool oldDonor;
        unsigned duration;
        unsigned used;
        unsigned free;
    };

    template<class Snapshot>
    std::optional<Transition>
    update(ThreadID tid, bool gated, bool stalled, Snapshot snapshot)
    {
        // The trigger cycle counts toward the hold. Zero disables donation.
        unsigned next = 0;
        if (!gated) {
            next = stalled ? holdCycles : saturatingSub(remaining[tid], 1);
        }
        const bool old = isDonor(tid);
        if (old == (next != 0)) {
            remaining[tid] = next;
            return std::nullopt;
        }

        // Read only on transitions, before publishing this TID's new state.
        // Later TIDs in the same cycle must already see this change.
        const auto [used, free] = snapshot();
        Transition change{old, duration[tid], used, free};
        remaining[tid] = next;
        duration[tid] = 0;
        return change;
    }
};

} // namespace o3
} // namespace gem5

#endif // __CPU_O3_SMT_BORROWING_HH__
