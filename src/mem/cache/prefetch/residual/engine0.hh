#include <array>
#include <cstddef>
#include <cstdint>

#include "subprefetcher.hh"

namespace residual_slot0 {
struct Predictor
{
    std::array<std::uint64_t, 128> tags{};
    std::array<std::uint64_t, 128> previous{};
    std::array<std::uint64_t, 128> issued{};
    std::array<std::uint16_t, 128> metadata{};
    std::uint64_t last_cycle = 0;
    std::uint8_t cycle_valid = 0;

    unsigned access(const prefetch_agent::Access& a,
                    prefetch_agent::Prediction* out,
                    unsigned capacity) {
        if (cycle_valid != 0 && a.cycle <= last_cycle) return 0;
        cycle_valid = 1;
        last_cycle = a.cycle;

        const std::uint64_t key = ((a.line >> 12) << 3) | (a.line & 7u);
        const std::uint64_t hash = key ^ (key >> 7) ^ (key >> 19) ^ (key >> 37);
        const std::size_t index = static_cast<std::size_t>(hash & 127u);
        std::uint16_t meta = metadata[index];

        if ((meta & 512u) == 0 || tags[index] != key) {
            tags[index] = key;
            previous[index] = a.line;
            issued[index] = 0;
            metadata[index] = 512u;
            return 0;
        }

        const std::uint64_t prior = previous[index];
        std::uint64_t last_target = issued[index];
        unsigned step = meta & 63u;
        unsigned reverse = (meta >> 6) & 1u;
        unsigned support = (meta >> 7) & 3u;
        unsigned skipped = (meta >> 11) & 7u;
        const unsigned observed_reverse = a.line < prior ? 1u : 0u;
        const std::uint64_t gap = a.line >= prior ? a.line - prior : prior - a.line;
        const bool compatible = gap == 0 ||
            (step > 1u && observed_reverse == reverse &&
             gap <= (std::uint64_t(step) << 6) &&
             (gap & std::uint64_t(step - 1u)) == 0);
        unsigned count = 0;

        // Consult the previously learned state before training this transition.
        if (a.miss && !a.late && capacity != 0 &&
            step > 1u && support >= 2u && compatible) {
            const unsigned offset = static_cast<unsigned>(a.line & 63u);
            const bool fits = reverse != 0 ? step <= offset : step <= 63u - offset;
            if (fits) {
                const unsigned target_offset = reverse != 0 ? offset - step : offset + step;
                const std::uint64_t target =
                    (a.line & ~std::uint64_t(63u)) | std::uint64_t(target_offset);
                if ((meta & 1024u) == 0 || last_target != target) {
                    out[0].line = target;
                    count = 1;
                    last_target = target;
                    meta = static_cast<std::uint16_t>(meta | 1024u);
                }
            }
        }

        if (gap != 0) {
            bool retain = step > 1u && observed_reverse == reverse &&
                gap <= (std::uint64_t(step) << 6) &&
                (gap & std::uint64_t(step - 1u)) == 0;
            if (retain && gap != std::uint64_t(step) && skipped == 7u) {
                retain = false;
            }
            if (retain) {
                if (gap == std::uint64_t(step)) {
                    if (support < 3u) ++support;
                    skipped = 0;
                } else {
                    ++skipped;
                }
            } else {
                step = 0;
                support = 0;
                skipped = 0;
                reverse = observed_reverse;
                if (gap > 1u && gap < 64u && (gap & (gap - 1u)) == 0) {
                    step = static_cast<unsigned>(gap);
                    support = 1;
                }
            }
            meta = static_cast<std::uint16_t>(
                (meta & 1024u) | 512u | step | (reverse << 6) |
                (support << 7) | (skipped << 11));
        }

        tags[index] = key;
        previous[index] = a.line;
        issued[index] = last_target;
        metadata[index] = meta;
        return count;
    }
};
static_assert(sizeof(Predictor) <= 4096, "Predictor exceeds family byte budget");
}
