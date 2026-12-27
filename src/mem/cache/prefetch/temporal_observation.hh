// Pure observation state for local Temporal PFQ residency.
#ifndef __MEM_CACHE_PREFETCH_TEMPORAL_OBSERVATION_HH__
#define __MEM_CACHE_PREFETCH_TEMPORAL_OBSERVATION_HH__

#include <array>
#include <cstdint>
#include <optional>

namespace gem5::prefetch::temporal_observation
{

constexpr unsigned PfqObservationSlots = 32;

struct PfqObservation
{
    uint64_t candidateId{0};
    uint64_t enqueueCycle{0};
    uint8_t source{0};
    bool valid{false};
};

// It never participates in admission, scheduling, or feedback decisions.
class PfqObservationTable
{
    std::array<PfqObservation, PfqObservationSlots> entries{};

  public:
    bool
    enqueue(uint64_t candidateId, uint8_t source, uint64_t cycle)
    {
        for (auto &entry : entries) {
            if (entry.valid && entry.candidateId == candidateId &&
                entry.source == source) {
                entry.enqueueCycle = cycle;
                return true;
            }
        }
        for (auto &entry : entries) {
            if (!entry.valid) {
                entry.candidateId = candidateId;
                entry.enqueueCycle = cycle;
                entry.source = source;
                entry.valid = true;
                return true;
            }
        }
        return false;
    }

    bool
    remove(uint64_t candidateId, uint8_t source)
    {
        for (auto &entry : entries) {
            if (entry.valid && entry.candidateId == candidateId &&
                entry.source == source) {
                entry.valid = false;
                return true;
            }
        }
        return false;
    }

    std::optional<uint64_t>
    dequeue(uint64_t candidateId, uint8_t source, uint64_t cycle)
    {
        for (auto &entry : entries) {
            if (!entry.valid || entry.candidateId != candidateId ||
                entry.source != source)
                continue;
            const uint64_t elapsed = cycle >= entry.enqueueCycle ?
                cycle - entry.enqueueCycle : 0;
            entry.valid = false;
            return elapsed;
        }
        return std::nullopt;
    }

    template <class Present>
    unsigned
    prune(Present present)
    {
        unsigned removed = 0;
        for (auto &entry : entries) {
            if (entry.valid && !present(entry)) {
                entry.valid = false;
                ++removed;
            }
        }
        return removed;
    }

    unsigned
    occupancy() const
    {
        unsigned count = 0;
        for (const auto &entry : entries)
            count += entry.valid;
        return count;
    }
};

} // namespace gem5::prefetch::temporal_observation
#endif
