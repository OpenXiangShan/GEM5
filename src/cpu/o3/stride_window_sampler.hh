#ifndef __CPU_O3_STRIDE_WINDOW_SAMPLER_HH__
#define __CPU_O3_STRIDE_WINDOW_SAMPLER_HH__

#include <array>
#include <unordered_map>
#include <vector>

#include "cpu/o3/load_pattern_sampler.hh"

namespace gem5::o3
{

// The last equal-delta run also represents a constant run when delta is 0.
class StrideWindowSampler final : public LoadSampler
{
  public:
    StrideWindowSampler(unsigned window, Counter warmup,
                        const std::vector<Addr> &pcs,
                        const std::vector<unsigned> &windows);
    std::unique_ptr<Record> snapshot(Addr pc) const override;
    bool selected(const Record *record) const override;
    void commit(Addr pc, RegVal value, const Record *record) override;
    void reset() override;
    void dump() const override;

  private:
    static constexpr unsigned Constant = 512;
    static constexpr std::array<unsigned, 10> Windows{
        3, 4, 8, 16, 32, 64, 128, 256, 512, 1024};

    struct Snapshot : OracleRecord
    {
        RegVal last;
        RegVal delta;
        uint64_t commits;
        unsigned run;
        unsigned window;
    };

    struct Counts
    {
        uint64_t trials = 0;
        uint64_t inFlight = 0;
        uint64_t oneStepWrong = 0;
        uint64_t wrong = 0;
        uint64_t broken = 0;
    };

    struct Entry
    {
        explicit Entry(unsigned size) : window(size) {}
        unsigned window;
        RegVal last = 0;
        RegVal delta = 0;
        uint64_t commits = 0;
        unsigned run = 0;
        Counts base;
        std::array<Counts, Windows.size()> stride;
    };

    const unsigned defaultWindow;
    Counter warmupUntil;
    std::unordered_map<Addr, Entry> entries;
};

} // namespace gem5::o3
#endif
