/*
 * Copyright (c) 2026 Institute of Computing Technology, CAS
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __MEM_CACHE_PREFETCH_BOP_REQ_BUFFER_HH__
#define __MEM_CACHE_PREFETCH_BOP_REQ_BUFFER_HH__

#include <array>
#include <cstdint>
#include <optional>

#include "mem/cache/prefetch/cdp_tables.hh"

namespace gem5::prefetch::bop_rtl
{

// PrefetchReqBuffer in XSCache BestOffsetPrefetch.scala. Simulation metadata
// follows its request but does not participate in hardware matching.
struct Request
{
    uint64_t vaddr = 0;
    uint64_t paddr = 0;
    bool physical = false;
    bool needT = false;
    uint8_t source = 0;
    uint32_t context = 0;
    uint64_t pc = 0;
    bool secure = false;
};

struct Response
{
    bool miss = false;
    bool fault = false;
    uint64_t paddr = 0;
};

class RequestBuffer
{
  public:
    struct Entry
    {
        bool valid = false;
        bool replay = false;
        unsigned countdown = 0;
        Request request;
    };
    struct TlbRequest
    {
        Request request;
        bool retry;
    };
    struct Events
    {
        bool input = false;
        bool conflict = false;
        bool duplicate = false;
        bool full = false;
        bool allocated = false;
        unsigned firstMiss = 0;
        unsigned missDrop = 0;
        unsigned faultDrop = 0;
    };

  private:
    struct Allocation
    {
        unsigned slot;
        Request request;
    };
    std::array<Entry, 16> entries{};
    cdp_rtl::SendArbiter tlbArbiter;
    cdp_rtl::SendArbiter pfArbiter;
    std::optional<Allocation> allocation;
    std::optional<uint64_t> previousInput;
    std::optional<TlbRequest> tlbStage;
    std::array<uint16_t, 3> tlbMasks{};
    std::optional<Response> responseStage;

    static uint64_t line(uint64_t addr)
    {
        return addr & ((uint64_t(1) << 50) - 64);
    }

    uint16_t tlbValid() const
    {
        uint16_t mask = 0;
        const auto inflight = tlbMasks[0] | tlbMasks[1] | tlbMasks[2];
        for (unsigned i = 0; i < entries.size(); ++i) {
            const auto &e = entries[i];
            if (e.valid && !e.request.physical && !e.countdown &&
                !(inflight & (1U << i)))
                mask |= 1U << i;
        }
        return mask;
    }

    uint16_t pfValid() const
    {
        uint16_t mask = 0;
        for (unsigned i = 0; i < entries.size(); ++i) {
            if (entries[i].valid && entries[i].request.physical)
                mask |= 1U << i;
        }
        return mask;
    }

  public:
    const std::optional<TlbRequest> &tlbRequest() const { return tlbStage; }

    std::optional<Request> output() const
    {
        const auto chosen = pfArbiter.select(pfValid());
        if (!chosen)
            return std::nullopt;
        return entries[__builtin_ctz(unsigned(chosen))].request;
    }

    bool active() const
    {
        if (allocation || previousInput || tlbStage || responseStage ||
            tlbMasks[0] || tlbMasks[1] || tlbMasks[2])
            return true;
        for (const auto &e : entries) {
            if (e.valid)
                return true;
        }
        return false;
    }

    // Apply the preceding cycle's port values at its trailing edge. Outputs
    // queried after this call are the next cycle's combinational port values.
    Events advance(const std::optional<Request> &input,
                   const std::optional<Response> &response,
                   bool output_fire)
    {
        Events events;
        events.input = bool(input);
        const auto tv = tlbValid();
        const auto pv = pfValid();
        const auto tq = tlbArbiter.select(tv);
        const auto pq = pfArbiter.select(pv);
        std::optional<Allocation> next_allocation;
        std::optional<TlbRequest> next_tlb;
        if (tq) {
            const auto &e = entries[__builtin_ctz(unsigned(tq))];
            next_tlb = TlbRequest{e.request, e.replay};
        }

        if (input) {
            const auto addr = line(input->vaddr);
            events.conflict = previousInput && *previousInput == addr;
            int free = -1;
            for (unsigned i = 0; i < entries.size(); ++i) {
                const auto &e = entries[i];
                if (e.valid && e.request.vaddr == addr &&
                    e.request.needT == input->needT &&
                    e.request.source == input->source)
                    events.duplicate = true;
                if (!e.valid && !(allocation && allocation->slot == i) &&
                    free < 0)
                    free = i;
            }
            events.full = free < 0;
            if (!events.conflict && !events.duplicate && !events.full) {
                auto request = *input;
                request.vaddr = addr;
                request.paddr = request.physical ?
                    request.paddr & ((uint64_t(1) << 48) - 64) : 0;
                next_allocation = Allocation{unsigned(free), request};
            }
        }

        for (unsigned i = 0; i < entries.size(); ++i) {
            auto &e = entries[i];
            if (e.valid && e.countdown)
                --e.countdown;
            if ((tlbMasks[2] & (1U << i)) && responseStage) {
                if (responseStage->miss) {
                    if (e.replay) {
                        e.valid = false;
                        ++events.missDrop;
                    } else {
                        e.replay = true;
                        e.countdown = 10;
                        ++events.firstMiss;
                    }
                } else if (responseStage->fault) {
                    e.valid = false;
                    ++events.faultDrop;
                } else {
                    e.request.physical = true;
                    e.request.paddr = responseStage->paddr &
                                      ((uint64_t(1) << 48) - 64);
                    e.replay = false;
                    e.countdown = 0;
                }
            }
        }
        if (output_fire && pq) {
            entries[__builtin_ctz(unsigned(pq))].valid = false;
            pfArbiter.accept(pv, pq);
        }
        // Allocation is the final assignment to the entry, overriding
        // retirement and response updates at this edge.
        if (allocation) {
            entries[allocation->slot] = Entry{true, false, 0,
                                               allocation->request};
            events.allocated = true;
        }
        if (tq)
            tlbArbiter.accept(tv, tq);
        tlbMasks = {tq, tlbMasks[0], tlbMasks[1]};
        tlbStage = next_tlb;
        responseStage = response;
        allocation = next_allocation;
        previousInput = input ? std::optional<uint64_t>(line(input->vaddr)) :
                                std::nullopt;
        return events;
    }
};

} // namespace gem5::prefetch::bop_rtl

#endif // __MEM_CACHE_PREFETCH_BOP_REQ_BUFFER_HH__
