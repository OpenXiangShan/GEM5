/*
 * Copyright (c) 2026 OpenXiangShan
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __CPU_O3_FDIP_TWO_PREFETCH_HH__
#define __CPU_O3_FDIP_TWO_PREFETCH_HH__

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>

#include "arch/riscv/page_size.hh"
#include "base/types.hh"
#include "cpu/o3/demand_fetch_request.hh"
#include "cpu/pred/btb/common.hh"
#include "mem/cache/prefetch/fdip_types.hh"

namespace gem5::o3
{

struct FdipTargetLines
{
    uint64_t ftqId = 0;
    Addr startPC = 0;
    Addr firstLine = 0;
    bool crossLine = false;
};

struct FdipLineSpec
{
    uint64_t ftqId = 0;
    Addr vaddr = 0;
    Addr pc = 0;
};

struct FdipBundlePlan
{
    prefetch::FDIPTwoPrefetchCase twoCase =
        prefetch::FDIPTwoPrefetchCase::Conflict;
    unsigned advance = 1;
    unsigned lineCount = 0;
    std::array<FdipLineSpec, 2> lines{};
};

/**
 * Derive the virtual cache-line footprint of an FTQ prediction using the
 * exact same 8B-bank, page-clipped coverage rule as demand fetch.
 */
inline FdipTargetLines
fdipTargetLines(uint64_t ftq_id, Addr start_pc, Addr demand_end_pc,
                unsigned line_size, unsigned buffer_capacity)
{
    const auto range = demandFetchRange(
        start_pc, demand_end_pc, line_size, buffer_capacity);
    const Addr line_mask = ~(Addr(line_size) - 1);
    return {ftq_id, start_pc, start_pc & line_mask, range[1] > 0};
}

inline Addr
fdipDemandEndPC(const branch_prediction::btb_pred::FetchBlockPrediction &pred,
                unsigned buffer_capacity, bool trace_mode)
{
    const Addr base_end = pred.demandEndPC();
    if (!trace_mode || !pred.taken || pred.controlPC < pred.startPC ||
        pred.controlPC >= pred.endPC || pred.controlBytes == 0) {
        return base_end;
    }

    // Cover both the initial fetch and any trace metadata byte refill.
    const Addr span = traceMetadataFetchBytes(
        pred.controlPC, pred.controlBytes, buffer_capacity);
    constexpr Addr max_addr = std::numeric_limits<Addr>::max();
    const Addr trace_end = span > max_addr - pred.controlPC
        ? max_addr : pred.controlPC + span;
    return std::max(base_end, trace_end);
}

inline FdipTargetLines
fdipTargetLines(const branch_prediction::btb_pred::FetchBlockPrediction &pred,
                unsigned line_size, unsigned buffer_capacity, bool trace_mode)
{
    return fdipTargetLines(
        pred.ftqId, pred.startPC,
        fdipDemandEndPC(pred, buffer_capacity, trace_mode),
        line_size, buffer_capacity);
}

/**
 * Plan a 1-target or 2-target FDIP bundle matching KMHv3 RTL TwoPrefetchCase
 * (TwoFetch.scala): SameLine, Overlap1, Overlap2, Interleave, or Conflict.
 */
inline FdipBundlePlan
planFdipBundle(const FdipTargetLines &first, const FdipTargetLines *second,
               unsigned line_size, Addr page_size = RiscvISA::PageBytes)
{
    using Case = prefetch::FDIPTwoPrefetchCase;
    FdipBundlePlan plan;

    if (second != nullptr &&
        (first.startPC / page_size) == (second->startPC / page_size)) {
        const Addr l0 = first.firstLine;
        const Addr l1 = second->firstLine;
        const bool c0 = first.crossLine;
        const bool c1 = second->crossLine;

        if (l0 == l1) {
            plan.twoCase = Case::SameLine;
            plan.advance = 2;
            plan.lines[plan.lineCount++] = {first.ftqId, l0, first.startPC};
            if (c0) {
                plan.lines[plan.lineCount++] = {
                    first.ftqId, l0 + line_size, first.startPC};
            } else if (c1) {
                plan.lines[plan.lineCount++] = {
                    second->ftqId, l1 + line_size, second->startPC};
            }
            return plan;
        }
        if (c0 && !c1 && l0 + line_size == l1) {
            plan.twoCase = Case::Overlap1;
            plan.advance = 2;
            plan.lines[plan.lineCount++] = {first.ftqId, l0, first.startPC};
            plan.lines[plan.lineCount++] = {
                first.ftqId, l0 + line_size, first.startPC};
            return plan;
        }
        if (!c0 && c1 && l1 + line_size == l0) {
            // Match KMHv3 RTL TwoFetch.scala / ICachePrefetchPipe.scala:
            // port 0 probes req1's start line (l1), port 1 probes l1 + line
            // (l0), and port 0 arbitrates first on dual misses.
            plan.twoCase = Case::Overlap2;
            plan.advance = 2;
            plan.lines[plan.lineCount++] = {second->ftqId, l1, second->startPC};
            plan.lines[plan.lineCount++] = {first.ftqId, l0, first.startPC};
            return plan;
        }
        if (!c0 && !c1 && (((l0 / line_size) & 1) != ((l1 / line_size) & 1))) {
            plan.twoCase = Case::Interleave;
            plan.advance = 2;
            plan.lines[plan.lineCount++] = {first.ftqId, l0, first.startPC};
            plan.lines[plan.lineCount++] = {second->ftqId, l1, second->startPC};
            return plan;
        }
    }

    plan.twoCase = second == nullptr ? Case::SingleTarget : Case::Conflict;
    plan.advance = 1;
    plan.lines[plan.lineCount++] = {
        first.ftqId, first.firstLine, first.startPC};
    if (first.crossLine) {
        plan.lines[plan.lineCount++] = {
            first.ftqId, first.firstLine + line_size, first.startPC};
    }
    return plan;
}

inline bool
fdipWithinLookahead(uint64_t candidate_id, uint64_t demand_id,
                    unsigned lookahead_entries)
{
    return lookahead_entries > 0 && candidate_id >= demand_id &&
        candidate_id - demand_id <= lookahead_entries;
}

} // namespace gem5::o3

#endif // __CPU_O3_FDIP_TWO_PREFETCH_HH__
