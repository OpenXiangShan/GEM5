#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

#include "subprefetcher.hh"

namespace residual_slot1 {
struct Predictor
{
    struct Row
    {
        std::uint64_t pc_tag{};
        std::uint64_t last_line{};
        std::uint64_t blocked{};
        std::uint64_t trained_page[2]{};
        std::uint8_t source[2]{};
        std::uint8_t target[2]{};
        std::uint8_t confidence[2]{};
        std::uint8_t valid{};
    };

    std::array<Row, 64> rows{};
    std::uint64_t last_cycle{};
    std::uint8_t cycle_valid{};

    unsigned access(const prefetch_agent::Access& a,
                    prefetch_agent::Prediction* out,
                    unsigned capacity) {
        if (cycle_valid && a.cycle <= last_cycle) return 0;
        cycle_valid = 1;
        last_cycle = a.cycle;

        const unsigned index = static_cast<unsigned>(
            (a.pc ^ (a.pc >> 7) ^ (a.pc >> 17)) & 63);
        Row r = rows[index];
        const unsigned offset = static_cast<unsigned>(a.line & 63);
        const std::uint64_t demand_bit = std::uint64_t{1} << offset;

        if (!r.valid || r.pc_tag != a.pc) {
            r = Row{};
            r.pc_tag = a.pc;
            r.last_line = a.line;
            r.blocked = demand_bit;
            r.valid = 1;
            rows[index] = r;
            return 0;
        }

        const std::uint64_t page = a.line >> 6;
        const bool same_page = page == (r.last_line >> 6);
        std::uint64_t blocked = same_page ? r.blocked : 0;
        blocked |= demand_bit;
        unsigned emitted = 0;

        // Read the existing successor before learning this demand's transition.
        const unsigned lookup =
            (offset ^ (offset >> 2) ^ (offset >> 5)) & 1u;
        if (a.miss && !a.late && capacity != 0 && out != nullptr &&
            r.confidence[lookup] == 3 && r.source[lookup] == offset) {
            const unsigned next = r.target[lookup];
            const unsigned distance = next >= offset ? next - offset : offset - next;
            const std::uint64_t next_bit = std::uint64_t{1} << next;
            if (distance > 1 && (blocked & next_bit) == 0) {
                // Replacing only the six offset bits guarantees a same-page target.
                out[0].line = (a.line & ~std::uint64_t{63}) |
                              static_cast<std::uint64_t>(next);
                blocked |= next_bit;
                emitted = 1;
            }
        }

        // Only distinct, consecutive demands within one page define an edge.
        // Crossing a page preserves previously learned offset successors.
        if (same_page && a.line != r.last_line) {
            const unsigned previous = static_cast<unsigned>(r.last_line & 63);
            const unsigned train =
                (previous ^ (previous >> 2) ^ (previous >> 5)) & 1u;
            if (r.confidence[train] == 0 || r.source[train] != previous) {
                // A direct-mapped source conflict replaces the complete edge.
                r.source[train] = static_cast<std::uint8_t>(previous);
                r.target[train] = static_cast<std::uint8_t>(offset);
                r.confidence[train] = 1;
            } else if (r.target[train] == offset) {
                if (r.trained_page[train] != page && r.confidence[train] < 3) {
                    ++r.confidence[train];
                }
            } else if (r.confidence[train] > 1) {
                --r.confidence[train];
            } else {
                r.target[train] = static_cast<std::uint8_t>(offset);
                r.confidence[train] = 1;
            }
            r.trained_page[train] = page;
        }

        r.last_line = a.line;
        r.blocked = blocked;
        rows[index] = r;
        return emitted;
    }
};
static_assert(sizeof(Predictor) <= 4096, "Predictor exceeds family byte budget");
}
