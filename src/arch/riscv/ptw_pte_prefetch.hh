/*
 * Copyright (c) 2026 Institute of Computing Technology, CAS
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __ARCH_RISCV_PTW_PTE_PREFETCH_HH__
#define __ARCH_RISCV_PTW_PTE_PREFETCH_HH__

#include <array>
#include <cstdint>
#include <optional>

namespace gem5::RiscvISA::ptw_rtl
{

// L2TlbPrefetch: one overwriteable request and four fired-line records.
class PtePrefetch
{
  public:
    static constexpr uint64_t VpnMask = (uint64_t(1) << 38) - 1;
    struct Entry
    {
        bool valid = false;
        uint64_t vpn = 0;
    };

  private:
    std::array<Entry, 4> history{};
    unsigned next = 0;
    bool pending = false;
    uint64_t request = 0;

  public:
    bool valid() const { return pending; }
    uint64_t vpn() const { return request; }

    bool
    advance(std::optional<uint64_t> input, bool ready, bool flush)
    {
        const bool fire = pending && ready;
        const auto target = input ?
            std::make_optional((((*input >> 3) + 1) << 3) & VpnMask) :
            std::nullopt;
        bool duplicate = false;
        if (target) {
            for (const auto &entry : history)
                duplicate |= entry.valid && (entry.vpn >> 3) == (*target >> 3);
        }
        const bool accept = target && !flush && !duplicate;
        if (fire) {
            history[next] = Entry{true, request};
            next = (next + 1) & 3;
        }
        // RegEnable captures even an input suppressed by the history.
        if (target)
            request = *target;
        pending = !flush && (accept || (pending && !fire));
        if (flush) {
            for (auto &entry : history)
                entry.valid = false;
        }
        return accept;
    }
};

} // namespace gem5::RiscvISA::ptw_rtl

#endif // __ARCH_RISCV_PTW_PTE_PREFETCH_HH__
