#ifndef __MEM_CACHE_PREFETCH_BOP_DISCOVERY_HH__
#define __MEM_CACHE_PREFETCH_BOP_DISCOVERY_HH__

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

namespace gem5::prefetch
{

// Pair unlike source tags, charging missing tags against the candidate.
// A surviving balance of B implies at least (window + B) / 2 occurrences.
class BopMajority
{
  public:
    void
    observe(std::optional<uint8_t> source)
    {
        if (!balance) {
            tag = source;
            ++balance;
        } else if (tag == source && source) {
            ++balance;
        } else {
            --balance;
        }
    }

    std::optional<uint8_t>
    finish(unsigned minimum)
    {
        const auto winner = balance && balance >= minimum ? tag : std::nullopt;
        balance = 0;
        return winner;
    }

  private:
    std::optional<uint8_t> tag;
    unsigned balance = 0;
};

// Estimate how much of the last window belongs to a triggering PC.
// A collision consumes support instead of crediting the wrong tag.
class BopSourceCounts
{
  public:
    void
    observe(uint8_t pc)
    {
        auto &entry = entries[index(pc)];
        if (!entry.count) {
            entry.pc = pc;
        }
        if (entry.pc != pc) {
            --entry.count;
        } else if (entry.count < UINT8_MAX) {
            ++entry.count;
        }
    }

    uint8_t
    support(uint8_t pc) const
    {
        const auto &entry = entries[index(pc)];
        return entry.pc == pc ? entry.count : 0;
    }

    void clear() { entries.fill({}); }

  private:
    struct Entry
    {
        uint8_t pc = 0;
        uint8_t count = 0;
    };

    static size_t index(uint8_t pc) { return (pc ^ (pc >> 4)) & 15; }
    std::array<Entry, 16> entries{};
};

// The tag and offset are both taken from the low 16 bits of the line.
// Replacing an indexed entry never combines two different region tags.
class BopRegionHistory
{
  public:
    struct Source
    {
        uint16_t line;
        uint8_t pc;
    };

    explicit BopRegionHistory(unsigned bits) : bits(bits) {}

    void
    insert(uint16_t line, uint8_t pc)
    {
        entries[index(line)] = Source{line, pc};
    }

    std::optional<Source>
    lookup(uint16_t line) const
    {
        const auto &entry = entries[index(line)];
        if (entry && (entry->line >> bits) == (line >> bits)) {
            return entry;
        }
        return std::nullopt;
    }

  private:
    size_t index(uint16_t line) const { return (line >> bits) & 31; }
    const unsigned bits;
    std::array<std::optional<Source>, 32> entries{};
};

/**
 * Sample one delta per cycle against a periodically refreshed global anchor.
 * Direct-mapped counters use cancellation on aliasing. Keep the highest
 * observed support in the current phase, so no table scan is needed to vote.
 */
class BopDiscovery
{
  public:
    struct Vote
    {
        int16_t offset = 0;
        uint8_t count = 0;
        uint8_t source = 0;
    };

    BopDiscovery(unsigned hold, unsigned min_offset, unsigned max_offset,
                 const std::vector<int> &fixed)
        : hold(hold), minOffset(min_offset), maxOffset(max_offset)
    {
        // Model the static exclusion decoder only up to the last fixed offset.
        for (int64_t d : fixed) {
            if (d >= -int64_t(maxOffset) && d <= maxOffset) {
                const auto key = encode(d);
                excluded.resize(std::max(excluded.size(), key + 1));
                excluded[key] = true;
            }
        }
    }

    void
    observe(uint64_t cycle, uint64_t line, bool vote,
            std::optional<uint64_t> ready = std::nullopt, uint8_t source = 0)
    {
        if (cycle == lastCycle) {
            return;
        }
        lastCycle = cycle;
        const auto prev = ready.value_or(anchor);
        const bool have_anchor = ready || remaining != 0;
        if (!ready && (!remaining || --remaining == 0)) {
            anchor = line;
            remaining = hold;
        }
        if (!have_anchor || !vote) {
            return;
        }

        const uint64_t magnitude = line >= prev ? line - prev : prev - line;
        if (magnitude < minOffset || magnitude > maxOffset) {
            return;
        }
        const int delta = line >= prev ? int(magnitude) : -int(magnitude);
        const auto key = encode(delta);
        if (key < excluded.size() && excluded[key]) {
            return;
        }

        auto &slot = counters[(key ^ (key >> 5) ^ (key >> 10) ^
                               source ^ (source >> 5)) & 31];
        if (!slot.count) {
            slot.offset = delta;
            slot.source = source;
        }
        if (slot.offset != delta || slot.source != source) {
            --slot.count;
            return;
        }
        if (slot.count != std::numeric_limits<uint8_t>::max()) {
            ++slot.count;
        }
        if (slot.count > best.count) {
            best = slot;
        }
    }

    Vote
    finishPhase()
    {
        const Vote result = best;
        counters.fill({});
        best = {};
        remaining = 0;
        return result;
    }

  private:
    static std::size_t
    encode(int delta)
    {
        return delta < 0 ? std::size_t(-delta) * 2 + 1 : std::size_t(delta) * 2;
    }

    const unsigned hold;
    const unsigned minOffset;
    const unsigned maxOffset;
    std::vector<bool> excluded;
    std::array<Vote, 32> counters{};
    Vote best;
    uint64_t lastCycle = std::numeric_limits<uint64_t>::max();
    uint64_t anchor = 0;
    unsigned remaining = 0;
};

} // namespace gem5::prefetch

#endif // __MEM_CACHE_PREFETCH_BOP_DISCOVERY_HH__
