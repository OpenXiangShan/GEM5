#ifndef __CPU_O3_CONSTANT_WINDOW_SAMPLER_HH__
#define __CPU_O3_CONSTANT_WINDOW_SAMPLER_HH__

#include <array>
#include <unordered_map>
#include <vector>

#include "cpu/o3/load_pattern_sampler.hh"

namespace gem5::o3
{

// A strict constant window is equivalent to a run of identical commits.
// Evaluate all cutoffs on the same Rename snapshots, but apply only one per PC.
class ConstantWindowSampler final : public LoadSampler
{
  public:
    ConstantWindowSampler(unsigned fallback, const std::vector<Addr> &pcs,
                          const std::vector<unsigned> &windows, Counter warmup);
    std::unique_ptr<Record> snapshot(Addr pc) const override;
    bool selected(const Record *record) const override;
    void commit(Addr pc, RegVal value, const Record *record) override;
    void reset() override;
    void dump() const override;

  private:
    static constexpr std::array<unsigned, 5> Windows{32, 64, 128, 256, 512};

    struct Snapshot : OracleRecord
    {
        RegVal last;
        unsigned run;
        unsigned window;
    };

    struct Counts
    {
        uint64_t trials = 0;
        uint64_t wrong = 0;
        uint64_t broken = 0;
    };

    struct Entry
    {
        explicit Entry(unsigned window) : window(window) {}
        unsigned window;
        unsigned run = 0;
        RegVal last = 0;
        std::array<Counts, Windows.size()> counts{};
    };

    const unsigned defaultWindow;
    Counter warmupUntil;
    std::unordered_map<Addr, Entry> entries;
};

} // namespace gem5::o3
#endif
