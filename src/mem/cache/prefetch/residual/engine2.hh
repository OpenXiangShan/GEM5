#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

#include "subprefetcher.hh"

namespace residual_slot2 {
struct Predictor
{
    struct Row
    {
        std::uint64_t pc_tag = 0;
        std::uint64_t previous_line = 0;
        std::uint8_t toggle = 0;
        std::uint8_t confidence = 0;
        std::uint8_t valid = 0;
        std::uint8_t descending = 0;
        std::uint8_t issued_offset = 0;
        std::uint8_t issued_valid = 0;
        std::uint8_t skipped = 0;
    };

    std::array<Row, 128> rows{};
    std::uint64_t last_cycle = 0;
    std::uint8_t cycle_valid = 0;

    unsigned access(const prefetch_agent::Access& a,
                    prefetch_agent::Prediction* out,
                    unsigned capacity) {
        if (cycle_valid != 0 && a.cycle <= last_cycle) return 0;
        cycle_valid = 1;
        last_cycle = a.cycle;

        const std::uint64_t hash =
            (a.pc >> 1) ^ (a.pc >> 8) ^ (a.pc >> 15);
        const std::size_t index = static_cast<std::size_t>(hash & 127U);
        Row r = rows[index];
        if (r.valid == 0 || r.pc_tag != a.pc) {
            r = Row{};
            r.pc_tag = a.pc;
            r.previous_line = a.line;
            r.valid = 1;
            rows[index] = r;
            return 0;
        }

        const bool same = a.line == r.previous_line;
        const bool new_page = (a.line >> 6) != (r.previous_line >> 6);
        const std::uint8_t direction =
            a.line < r.previous_line ? 1U : 0U;
        const std::uint64_t distance = a.line >= r.previous_line
            ? a.line - r.previous_line : r.previous_line - a.line;
        const unsigned folded =
            static_cast<unsigned>((a.line ^ r.previous_line) & 63U);
        const bool local_match = !same && distance <= 63U &&
            folded == r.toggle && direction == r.descending;
        const bool skipped_match = !same && distance > 63U &&
            distance <= 4095U && r.confidence != 0 &&
            direction == r.descending && r.skipped < 3U &&
            (folded == 0U || folded == r.toggle);

        unsigned count = 0;
        std::uint8_t sent_offset = 0;
        if (a.miss && !a.late && capacity != 0 && out != nullptr &&
            r.confidence >= 3U && r.toggle > 1U &&
            (same || local_match || skipped_match)) {
            const std::uint64_t target = a.line ^ r.toggle;
            const std::uint8_t offset =
                static_cast<std::uint8_t>(target & 63U);
            const bool ordered = r.descending != 0
                ? target < a.line : target > a.line;
            if (ordered && (target >> 6) == (a.line >> 6) &&
                (new_page || r.issued_valid == 0 ||
                 r.issued_offset != offset)) {
                out[0].line = target;
                sent_offset = offset;
                count = 1;
            }
        }

        // Learn only after prediction, using the previously read model.
        if (!same) {
            if (distance <= 63U && folded > 1U) {
                if (r.confidence != 0 && folded == r.toggle &&
                    direction == r.descending) {
                    if (r.confidence < 3U) ++r.confidence;
                } else {
                    r.toggle = static_cast<std::uint8_t>(folded);
                    r.descending = direction;
                    r.confidence = 1;
                }
                r.skipped = 0;
            } else if (skipped_match) {
                ++r.skipped;
            } else {
                r.toggle = 0;
                r.confidence = 0;
                r.descending = 0;
                r.skipped = 0;
            }
        }
        if (new_page) r.issued_valid = 0;
        if (count != 0) {
            r.issued_offset = sent_offset;
            r.issued_valid = 1;
        }
        r.previous_line = a.line;
        rows[index] = r;
        return count;
    }
};
static_assert(sizeof(Predictor) <= 4096, "Predictor exceeds family budget");
}
