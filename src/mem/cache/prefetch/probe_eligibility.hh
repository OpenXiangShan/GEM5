// Bounded eligibility table for the v5.4 probe recovery bonus.
#ifndef __MEM_CACHE_PREFETCH_PROBE_ELIGIBILITY_HH__
#define __MEM_CACHE_PREFETCH_PROBE_ELIGIBILITY_HH__

#include <array>
#include <cstdint>

namespace gem5::prefetch::probe_eligibility
{

constexpr unsigned DefaultSlots = 8;
constexpr unsigned MaxOwnerSlots = 1024;
constexpr unsigned ConfidenceSets = 64;
constexpr unsigned ConfidenceWays = 4;
constexpr uint16_t InvalidOwnerSlot = 0xffff;

constexpr uint16_t
advanceOwnerSlot(uint16_t slot)
{
    return uint16_t((unsigned(slot) + 1U) % MaxOwnerSlots);
}

// The table stores only the bounded owner slot and the confidence identity.
// PC/context remain in the owner table; the confidence set is derived from
// the owner PC and stored here so wrap invalidation does not scan all owners.
struct Identity
{
    uint16_t ownerSlot{InvalidOwnerSlot};
    uint8_t confidenceSet{0};
    uint8_t confidenceWay{0};
    uint16_t confidenceGeneration{0};

    bool
    valid() const
    {
        return ownerSlot < MaxOwnerSlots &&
            confidenceSet < ConfidenceSets &&
            confidenceWay < ConfidenceWays;
    }

    bool
    operator==(const Identity &other) const
    {
        return ownerSlot == other.ownerSlot &&
            confidenceSet == other.confidenceSet &&
            confidenceWay == other.confidenceWay &&
            confidenceGeneration == other.confidenceGeneration;
    }
};

enum class AllocateResult : uint8_t
{
    Allocated,
    AlreadyPresent,
    Full,
    OwnerOccupied,
    Invalid,
};

enum class ResolveResult : uint8_t
{
    Miss,
    Hit,
};

struct Entry
{
    bool valid{false};
    uint16_t ownerSlot{0};
    uint8_t confidenceSet{0};
    uint8_t confidenceWay{0};
    uint16_t confidenceGeneration{0};

    bool
    matches(const Identity &identity) const
    {
        return valid && ownerSlot == identity.ownerSlot &&
            confidenceSet == identity.confidenceSet &&
            confidenceWay == identity.confidenceWay &&
            confidenceGeneration == identity.confidenceGeneration;
    }
};

struct Resolved
{
    ResolveResult result{ResolveResult::Miss};
    Entry entry;
};

// Allocation only happens after a real IssueProbe is admitted. A full table
// drops only the extra eligibility; existing entries are never overwritten.
// consumeByOwner() clears on the first terminal. The caller derives the PC's
// confidence set and checks it against the returned entry before using the
// saved way/generation, so a duplicate terminal or late send cannot reuse the
// entry.
template <unsigned Slots = DefaultSlots>
class Table
{
    static_assert(Slots > 0, "Probe eligibility table requires slots");

  public:
    AllocateResult
    allocate(const Identity &identity)
    {
        if (!identity.valid())
            return AllocateResult::Invalid;

        for (const auto &entry : entries) {
            if (!entry.valid || entry.ownerSlot != identity.ownerSlot)
                continue;
            return entry.matches(identity) ?
                AllocateResult::AlreadyPresent :
                AllocateResult::OwnerOccupied;
        }

        for (auto &entry : entries) {
            if (entry.valid)
                continue;
            entry.valid = true;
            entry.ownerSlot = identity.ownerSlot;
            entry.confidenceSet = identity.confidenceSet;
            entry.confidenceWay = identity.confidenceWay;
            entry.confidenceGeneration = identity.confidenceGeneration;
            const unsigned used = occupancy();
            if (used > peak)
                peak = used;
            return AllocateResult::Allocated;
        }
        return AllocateResult::Full;
    }

    Resolved
    consumeByOwner(uint16_t ownerSlot)
    {
        Resolved resolved;
        if (ownerSlot >= MaxOwnerSlots)
            return resolved;

        for (auto &entry : entries) {
            if (!entry.valid || entry.ownerSlot != ownerSlot)
                continue;
            resolved.result = ResolveResult::Hit;
            resolved.entry = entry;
            entry = {};
            return resolved;
        }
        return resolved;
    }

    bool
    invalidateOwner(uint16_t ownerSlot)
    {
        for (auto &entry : entries) {
            if (entry.valid && entry.ownerSlot == ownerSlot) {
                entry = {};
                return true;
            }
        }
        return false;
    }

    unsigned
    invalidateConfidence(uint8_t set, unsigned way)
    {
        if (set >= ConfidenceSets || way >= ConfidenceWays)
            return 0;
        unsigned cleared = 0;
        for (auto &entry : entries) {
            if (entry.valid && entry.confidenceSet == set &&
                entry.confidenceWay == way) {
                entry = {};
                ++cleared;
            }
        }
        return cleared;
    }

    bool
    contains(const Identity &identity) const
    {
        if (!identity.valid())
            return false;
        for (const auto &entry : entries)
            if (entry.matches(identity))
                return true;
        return false;
    }

    unsigned
    occupancy() const
    {
        unsigned count = 0;
        for (const auto &entry : entries)
            count += entry.valid;
        return count;
    }

    unsigned
    peakOccupancy() const
    {
        return peak;
    }

    void
    resetPeak()
    {
        peak = occupancy();
    }

    bool
    full() const
    {
        for (const auto &entry : entries)
            if (!entry.valid)
                return false;
        return true;
    }

    const std::array<Entry, Slots> &
    data() const
    {
        return entries;
    }

    void
    clear()
    {
        entries = {};
    }

  private:
    std::array<Entry, Slots> entries{};
    unsigned peak{0};
};

} // namespace gem5::prefetch::probe_eligibility

#endif // __MEM_CACHE_PREFETCH_PROBE_ELIGIBILITY_HH__
