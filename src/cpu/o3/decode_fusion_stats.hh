// SPDX-License-Identifier: BSD-3-Clause

#ifndef __CPU_O3_DECODE_FUSION_STATS_HH__
#define __CPU_O3_DECODE_FUSION_STATS_HH__

#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>

#include "base/statistics.hh"

namespace gem5
{
namespace o3
{

/** Merge into Decode so the two statistics retain their original names. */
class DecodeFusionStats : public statistics::Group
{
  private:
    statistics::Scalar numFusedInsts;
    statistics::Vector fusedInsts;
    std::map<std::string, uint64_t> counts;

    // Fusion creators pass immutable string literals. Cache their lookups
    // only: different literals with the same text share a stable map node.
    std::unordered_map<const char *, uint64_t *> counterCache;

  public:
    explicit DecodeFusionStats(statistics::Group *parent)
        : statistics::Group(parent),
          ADD_STAT(numFusedInsts, statistics::units::Count::get(),
                   "Number of fused instructions handled by decode"),
          ADD_STAT(fusedInsts, statistics::units::Count::get(),
                   "Number of times decode fused instructions by type")
    {
        fusedInsts.init(128).flags(statistics::nozero);
    }

    /**
     * Nonempty mnemonics must stay valid and immutable until resetStats().
     * Reserve "__overflow__" for the combined tail of the vector.
     */
    void
    record(const char *mnemonic)
    {
        if (!mnemonic || !*mnemonic)
            mnemonic = "<unknown>";

        auto &counter = counterCache[mnemonic];
        if (!counter)
            counter = &counts[mnemonic];
        ++*counter;
        ++numFusedInsts;
    }

    void
    preDumpStats() override
    {
        statistics::Group::preDumpStats();
        // Dumps are cumulative until reset. Only combine the sorted tail
        // when the full set no longer fits in the vector.
        size_t slot = 0;
        uint64_t overflow = 0;
        for (const auto &[name, count] : counts) {
            if (counts.size() > fusedInsts.size() &&
                slot == fusedInsts.size() - 1) {
                overflow += count;
                continue;
            }
            fusedInsts.subname(slot, name);
            fusedInsts[slot++] = count;
        }
        if (overflow) {
            fusedInsts.subname(slot, "__overflow__");
            fusedInsts[slot] = overflow;
        }
    }

    void
    resetStats() override
    {
        statistics::Group::resetStats();
        // Vector reset clears values but retains the previous labels.
        for (size_t i = 0; i < fusedInsts.size(); ++i)
            fusedInsts.subname(i, "");
        counterCache.clear();
        counts.clear();
    }
};

} // namespace o3
} // namespace gem5

#endif // __CPU_O3_DECODE_FUSION_STATS_HH__
