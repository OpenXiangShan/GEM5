/*
 * Copyright (c) 2026 OpenXiangShan
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __CPU_O3_DEMAND_FETCH_REQUEST_HH__
#define __CPU_O3_DEMAND_FETCH_REQUEST_HH__

#include <algorithm>
#include <array>
#include <iterator>
#include <vector>

#include "arch/riscv/page_size.hh"
#include "base/types.hh"
#include "mem/request.hh"
#include "sim/faults.hh"

namespace gem5::o3
{

constexpr unsigned DemandFetchBankBytes = 8;

inline unsigned
fetchFragmentBytes(Addr start, Addr size, unsigned line_size)
{
    return std::min({size, line_size - start % line_size,
                     RiscvISA::PageBytes - start % RiscvISA::PageBytes});
}

inline std::array<unsigned, 2>
demandFetchRange(Addr start, Addr end, unsigned line_size, unsigned capacity)
{
    const Addr in_page = RiscvISA::PageBytes - start % RiscvISA::PageBytes;
    const Addr first_line = line_size - start % line_size;
    // A stale prediction may end before the instruction being refilled.
    const Addr needed = end > start ? end - start : 2;
    const Addr limit = std::min({in_page, first_line + line_size,
                                 Addr(capacity)});
    const Addr needed_bytes = std::min(needed, limit);
    const Addr bank_offset = (start + needed_bytes) % DemandFetchBankBytes;
    const Addr padding =
        (DemandFetchBankBytes - bank_offset) % DemandFetchBankBytes;
    const Addr size = std::min(needed_bytes + padding, limit);
    const unsigned first = std::min(size, first_line);
    return {first, unsigned(size - first)};
}

// Metadata supplies the instruction semantics. A mapped successor page
// need not be adjacent, so demand bytes only on the instruction's page.
inline unsigned
traceMetadataFetchBytes(Addr pc, unsigned size, unsigned capacity)
{
    return std::min({Addr(size), Addr(capacity),
                     RiscvISA::PageBytes - pc % RiscvISA::PageBytes});
}

inline unsigned
riscvInstructionBytes(uint8_t first_byte)
{
    return (first_byte & 3) == 3 ? 4 : 2;
}

inline bool
canStitchFetchHalfword(Addr low_pc, bool taken, Addr block_end)
{
    const Addr high_pc = low_pc + 2;
    return !taken && high_pc == block_end &&
           high_pc % DemandFetchBankBytes == 0;
}

struct PendingFetchHalfword
{
    Addr pc;
    uint64_t ftqId;
    std::array<uint8_t, 2> bytes;
    uint16_t teaPsv;

    Addr nextPC() const { return pc + bytes.size(); }

    bool
    matches(uint64_t source_id, uint64_t next_id, Addr next_start) const
    {
        return source_id == ftqId && next_id == ftqId + 1 &&
               next_start == nextPC();
    }

    std::array<uint8_t, 4>
    join(const uint8_t *high) const
    {
        return {bytes[0], bytes[1], high[0], high[1]};
    }
};


enum CacheRequestStatus
{
    CacheIdle,
    TlbWait,
    CacheWaitRetry,
    CacheWaitResponse,
    AccessComplete,
    AccessFailed
};

/** Ordered demand fragments. Responses are copied on arrival. */
struct DemandFetchRequest
{
    struct Line
    {
        RequestPtr req;
        CacheRequestStatus status = TlbWait;
        Fault fault = NoFault;
        uint16_t teaPsv = 0;
        Tick sentTick = MaxTick;

        void fail(const Fault &failure)
        {
            fault = failure;
            status = AccessFailed;
            sentTick = MaxTick;
        }
    };

    std::vector<Line> lines;
    unsigned totalSize = 0;

    void add(const RequestPtr &req)
    {
        lines.push_back({req});
        totalSize += req->getSize();
    }

    void reset()
    {
        lines.clear();
        totalSize = 0;
    }

    Line *find(const RequestPtr &req)
    {
        for (auto &line : lines) {
            if (line.req == req)
                return &line;
        }
        return nullptr;
    }

    CacheRequestStatus getOverallStatus() const
    {
        for (const auto &line : lines) {
            if (line.status != AccessComplete)
                return line.status;
        }
        return lines.empty() ? CacheIdle : AccessComplete;
    }

    bool hasPendingStatus(CacheRequestStatus target,
                          bool require_elapsed = false,
                          Tick now = MaxTick) const
    {
        for (const auto &line : lines) {
            if (line.status == AccessFailed)
                return false;
            if (line.status == target &&
                (!require_elapsed || line.sentTick < now))
                return true;
        }
        return false;
    }

    // KMHv3 models a 1-cycle parallel L1I hit that returns before the next
    // Fetch::tick(), so a request sent on curTick() (sentTick == now) is
    // still in flight on a hit path rather than an elapsed cache miss stall.
    bool hasElapsedCacheMiss(Tick now) const
    {
        return hasPendingStatus(CacheWaitResponse, true, now);
    }

    unsigned completedBytes() const
    {
        unsigned bytes = 0;
        for (const auto &line : lines) {
            if (line.status != AccessComplete)
                break;
            bytes += line.req->getSize();
        }
        return bytes;
    }

    void discardAfterFault()
    {
        auto failed = std::find_if(lines.begin(), lines.end(),
            [](const Line &line) { return line.status == AccessFailed; });
        assert(failed != lines.end());
        for (auto it = std::next(failed); it != lines.end(); ++it)
            totalSize -= it->req->getSize();
        lines.erase(std::next(failed), lines.end());
    }

    uint16_t takeTeaEvents(Addr pc, unsigned size)
    {
        uint16_t events = 0;
        for (auto &line : lines) {
            const Addr start = line.req->getVaddr();
            if (pc < start + line.req->getSize() && start < pc + size) {
                events |= line.teaPsv;
                line.teaPsv = 0;
            }
        }
        return events;
    }
};

} // namespace gem5::o3

#endif // __CPU_O3_DEMAND_FETCH_REQUEST_HH__
