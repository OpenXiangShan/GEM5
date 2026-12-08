/* Copyright (c) 2026. All rights reserved. */
#ifndef __CPU_O3_SSBENCH_MDP_HYBRID_HH__
#define __CPU_O3_SSBENCH_MDP_HYBRID_HH__

#include <algorithm>
#include <cstdint>
#include <vector>

namespace gem5 { namespace o3 {

/** Violation-trained exact override. Complex loads retain Store Sets. */
class SSBenchHybridTable
{
  public:
    struct Entry
    {
        uint64_t load = 0, store = 0;
        uint16_t history = 0;
        unsigned distance = 0, distance2 = 0, distanceCount = 0;
        unsigned confidence = 0, rank = 0;
        bool valid = false, complex = false;
        bool usable() const { return valid && !complex && confidence >= 2; }
    };
    explicit SSBenchHybridTable(unsigned count = 256) : entries(count) {}
    Entry *find(uint64_t load, uint16_t history = 0)
    {
        const unsigned base = index(load, history);
        for (unsigned w = 0; w < 4; ++w) {
            auto &e = entries[base + w];
            if (e.valid && e.load == load && e.history == history) {
                touch(base, w);
                return &e;
            }
        }
        return nullptr;
    }
    void violation(uint64_t load, uint64_t store, unsigned distance,
                   uint16_t history = 0, bool allocate_on_miss = true)
    {
        auto *e = find(load, history);
        if (!e) {
            const unsigned base = index(load, history);
            if (!allocate_on_miss) return;
            unsigned victim = 0;
            for (unsigned w = 0; w < 4; ++w) {
                if (!entries[base + w].valid) { victim = w; break; }
                if (entries[base + w].rank > entries[base + victim].rank)
                    victim = w;
            }
            e = &entries[base + victim];
            *e = {load, store, history, distance, 0, 1, 2, 0, true, false};
            touch(base, victim);
        } else if (e->store != store) {
            // A one-PC override cannot safely represent a many-store load.
            e->complex = true;
        } else {
            e->confidence = std::min(3U, e->confidence + 1);
            if (distance != e->distance &&
                (!e->distanceCount || distance != e->distance2)) {
                if (e->distanceCount == 1) {
                    e->distance2 = distance;
                    e->distanceCount = 2;
                } else {
                    e->complex = true;
                }
            }
        }
    }
    void feedback(uint64_t load, bool dependent, uint16_t history = 0,
                  bool stateful = true)
    {
        if (auto *e = find(load, history)) {
            if (dependent) e->confidence = std::min(3U, e->confidence + 1);
            else if (stateful && e->confidence) --e->confidence;
        }
    }
    void clear() { for (auto &e : entries) e = {}; }

  private:
    std::vector<Entry> entries;
    unsigned index(uint64_t load, uint16_t history) const
    {
        return (((load >> 1) ^ (load >> 7) ^ history) &
                (entries.size() / 4 - 1)) * 4;
    }
    void touch(unsigned base, unsigned way)
    {
        const unsigned old = entries[base + way].rank;
        for (unsigned w = 0; w < 4; ++w)
            if (w != way && entries[base + w].rank <= old)
                entries[base + w].rank = std::min(3U, entries[base + w].rank + 1);
        entries[base + way].rank = 0;
    }
};

} } // namespace gem5::o3
#endif
