#ifndef __CPU_O3_SUCCESSOR_SAMPLER_HH__
#define __CPU_O3_SUCCESSOR_SAMPLER_HH__

#include <deque>
#include <map>
#include <vector>

#include "cpu/o3/load_pattern_sampler.hh"

namespace gem5::o3
{

// Ideal confidence for candidates computed solely from committed values.
class SuccessorSampler final : public LoadSampler
{
  public:
    SuccessorSampler(const std::string &mode, unsigned size, Counter warmup,
                     unsigned matches);
    std::unique_ptr<Record> snapshot(Addr pc) const override;
    void bind(Addr pc, Record *record, RegVal actual);
    void release(Addr pc);
    void clearPending() { pending.clear(); }
    bool selected(const Record *record) const override;
    void commit(Addr pc, RegVal value, const Record *record) override;
    void reset() override;
    void dump() const override;

  private:
    struct Snapshot : OracleRecord
    {
        bool base = false;
        bool valid = false;
        bool issue = false;
        bool changed = false;
        uint64_t commits = 0;
        unsigned distance = 0;
        RegVal candidate = 0;
    };

    struct Counts
    {
        uint64_t trials = 0;
        uint64_t hits = 0;
        uint64_t issued = 0;
    };

    using Key = std::pair<RegVal, RegVal>;
    struct Entry
    {
        std::deque<RegVal> history;
        // Only the latest occurrence of each pair is needed.
        std::map<Key, std::pair<uint64_t, RegVal>> successors;
        uint64_t commits = 0;
        unsigned run = 0;
        std::vector<uint64_t> streak;
        unsigned period = 0;
        uint64_t base = 0;
        Counts same, changed;
    };

    const bool stride;
    const bool changesOnly;
    const bool periodic;
    const bool pattern;
    const unsigned minMatches;
    const unsigned window;
    Counter warmupUntil;
    std::unordered_map<Addr, Entry> entries;
    std::unordered_map<Addr, unsigned> pending;
};

} // namespace gem5::o3
#endif
