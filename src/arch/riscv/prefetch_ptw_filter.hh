/*
 * Copyright (c) 2026 Institute of Computing Technology, CAS
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __ARCH_RISCV_PREFETCH_PTW_FILTER_HH__
#define __ARCH_RISCV_PREFETCH_PTW_FILTER_HH__

#include <array>
#include <cstdint>
#include <optional>

namespace gem5::RiscvISA::ptw_rtl
{

// Single-stage PTWFilterEntry in Repeater.scala. Each request port owns a
// disjoint allocation partition; lookup, issue and response matching span
// the whole group. This helper models a trailing clock edge, without the
// enclosing Filter's response register or L2 arbiter.
template<unsigned Entries, unsigned Ports>
class PtwFilter
{
  public:
    static constexpr unsigned Size = Entries;
    static constexpr unsigned Width = Ports;
    static_assert(Size <= 16 && Size >= Width && Width > 0 && Width <= 4 &&
                  (Size & (Size - 1)) == 0);

    struct Request
    {
        uint64_t vpn = 0;
    };

    struct Entry
    {
        bool valid = false;
        bool sent = false;
        Request request;
    };

    struct Response
    {
        uint64_t vpn = 0;
        unsigned level = 0;
        uint8_t validMask = 0;
        uint16_t asid = 0;
        bool global = false;

        bool matches(uint64_t request_vpn, uint16_t current_asid) const
        {
            if (!global && asid != current_asid)
                return false;
            const unsigned shift = level ? 9 * level : 3;
            return (vpn >> shift) == (request_vpn >> shift) &&
                (level || (validMask & (1U << (request_vpn & 7))));
        }
    };

    using Inputs = std::array<std::optional<Request>, Width>;

    struct PortResult
    {
        bool responseMatch = false;
        bool entryMatch = false;
        bool sameCycleMatch = false;
        bool canEnqueue = false;
        bool allocated = false;
        bool full = false;
        unsigned index = 0;
    };

    struct Issue
    {
        unsigned index;
        Request request;
    };

    struct Events
    {
        std::array<PortResult, Width> ports{};
        unsigned requests = 0;
        unsigned allocated = 0;
        unsigned full = 0;
        unsigned entryCycles = 0;
        unsigned sentEntryCycles = 0;
        bool issued = false;
        bool blocked = false;
        uint16_t released = 0;
    };

  private:
    std::array<Entry, Size> entries{};

  public:
    const std::array<Entry, Size> &inspect() const { return entries; }

    std::optional<Issue> issue() const
    {
        for (unsigned i = 0; i < Size; ++i) {
            if (entries[i].valid && !entries[i].sent)
                return Issue{i, entries[i].request};
        }
        return std::nullopt;
    }

    Events advance(const Inputs &inputs,
                   const std::optional<Response> &response,
                   uint16_t current_asid, bool ready, bool flush = false)
    {
        Events events;
        const auto output = issue();
        events.issued = output && ready;
        events.blocked = output && !ready;
        for (unsigned i = 0; i < Size; ++i) {
            const auto &entry = entries[i];
            events.entryCycles += entry.valid;
            events.sentEntryCycles += entry.valid && entry.sent;
            if (entry.valid && response &&
                response->matches(entry.request.vpn, current_asid)) {
                events.released |= 1U << i;
            }
        }

        // All allocation and lookup decisions read the old registers. A
        // matching response at this edge does not provide a free slot yet.
        for (unsigned port = 0; port < Width; ++port) {
            if (!inputs[port])
                continue;
            ++events.requests;
            const auto vpn = inputs[port]->vpn;
            auto &result = events.ports[port];
            result.responseMatch = response &&
                response->matches(vpn, current_asid);
            for (unsigned i = 0; i < Size; ++i) {
                if (entries[i].valid && entries[i].request.vpn == vpn &&
                    !result.entryMatch) {
                    result.entryMatch = true;
                    result.index = i;
                }
            }
            const unsigned start = port * (Size / Width);
            const unsigned end = port == Width - 1 ? Size :
                                 (port + 1) * (Size / Width);
            unsigned free = 0;
            for (unsigned i = start; i < end; ++i) {
                if (!entries[i].valid && !result.canEnqueue) {
                    result.canEnqueue = true;
                    free = i;
                }
            }
            result.allocated = !result.responseMatch && !result.entryMatch &&
                               result.canEnqueue;
            if (result.allocated)
                result.index = free;
            for (unsigned earlier = 0; earlier < port; ++earlier) {
                if (inputs[earlier] && inputs[earlier]->vpn == vpn) {
                    result.sameCycleMatch = true;
                    result.index = events.ports[earlier].index;
                    result.canEnqueue = events.ports[earlier].canEnqueue;
                    result.allocated = false;
                }
            }
            // RTL counts a full request even if it also matches an earlier
            // input whose allocation partition is full.
            result.full = !result.responseMatch && !result.entryMatch &&
                          !result.canEnqueue;
            events.full += result.full;
            events.allocated += result.allocated;
        }

        for (unsigned port = 0; port < Width; ++port) {
            const auto &result = events.ports[port];
            if (result.allocated)
                entries[result.index] = Entry{true, false, *inputs[port]};
        }
        if (events.issued)
            entries[output->index].sent = true;
        for (unsigned i = 0; i < Size; ++i) {
            if (flush || (events.released & (1U << i)))
                entries[i].valid = false;
        }
        return events;
    }
};

using PrefetchFilter = PtwFilter<16, 3>;
using LoadFilter = PtwFilter<16, 4>;
using StoreFilter = PtwFilter<8, 2>;

} // namespace gem5::RiscvISA::ptw_rtl

#endif // __ARCH_RISCV_PREFETCH_PTW_FILTER_HH__
