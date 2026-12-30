/*
 * Copyright (c) 2026 OpenXiangShan
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __CPU_O3_TWO_FETCH_HH__
#define __CPU_O3_TWO_FETCH_HH__

#include <array>
#include <cstdint>

#include "arch/riscv/page_size.hh"
#include "base/types.hh"
#include "cpu/o3/demand_fetch_request.hh"
#include "cpu/pred/btb/common.hh"

namespace gem5::o3
{

/**
 * Reason why a demand fetch could not be paired as an RTL-aligned two-fetch.
 * Ordering mirrors XiangShan KMHv3 Ftq.scala + ICacheMainPipe.scala priority.
 */
enum class TwoFetchFailReason : uint8_t
{
    NoNextTarget = 0,
    TargetMismatch,
    TotalSize,
    PageConflict,
    ItlbException,
    Mmio,
    DataConflict,
    NumReasons
};

inline constexpr const char *
twoFetchFailReasonName(TwoFetchFailReason reason)
{
    switch (reason) {
      case TwoFetchFailReason::NoNextTarget:
        return "NoNextTarget";
      case TwoFetchFailReason::TargetMismatch:
        return "TargetMismatch";
      case TwoFetchFailReason::TotalSize:
        return "TotalSize";
      case TwoFetchFailReason::PageConflict:
        return "PageConflict";
      case TwoFetchFailReason::ItlbException:
        return "ItlbException";
      case TwoFetchFailReason::Mmio:
        return "Mmio";
      case TwoFetchFailReason::DataConflict:
        return "DataConflict";
      case TwoFetchFailReason::NumReasons:
        break;
    }
    return "Unknown";
}

struct TwoFetchPlan
{
    bool paired = false;
    TwoFetchFailReason failReason = TwoFetchFailReason::NoNextTarget;
    std::array<unsigned, 2> firstRange{0, 0};
    std::array<unsigned, 2> secondRange{0, 0};
    Addr secondStartPC = 0;
    uint64_t secondFtqId = 0;
};

/**
 * Plan a 1-target or 2-target demand fetch matching XiangShan KMHv3 FTQ rules:
 *  - Second FTQ block exists and starts at first block's predicted next PC.
 *  - Combined effective instruction bytes fit within max_combined_bytes (64B).
 *  - Both blocks lie completely within the same virtual page (shared TLB/PMP).
 *
 * Unlike the legacy buffer-reuse two-fetch, this allows first to be either
 * taken or fall-through, and allows forward, backward, or non-contiguous
 * same-page targets. Post-TLB gates (ITLB fault, MMIO, ICache data bank
 * conflict) are applied after address translation.
 */
inline TwoFetchPlan
planTwoFetch(Addr first_start,
             const branch_prediction::btb_pred::FetchBlockPrediction &first,
             const branch_prediction::btb_pred::FetchBlockPrediction *second,
             unsigned line_size, unsigned buffer_capacity,
             unsigned max_combined_bytes,
             Addr page_size = RiscvISA::PageBytes)
{
    TwoFetchPlan plan;
    plan.firstRange = demandFetchRange(
        first_start, first.demandEndPC(), line_size, buffer_capacity);

    if (second == nullptr) {
        plan.failReason = TwoFetchFailReason::NoNextTarget;
        return plan;
    }

    const Addr first_end = first.demandEndPC();
    const Addr second_start = second->startPC;
    const Addr second_end = second->demandEndPC();
    const Addr expected_next = first.taken ? first.target : first.endPC;

    if (second_start != expected_next ||
        first_end <= first_start ||
        second_end <= second_start ||
        second->endPC <= second_start) {
        plan.failReason = TwoFetchFailReason::TargetMismatch;
        return plan;
    }

    const Addr first_bytes = first_end - first_start;
    const Addr second_bytes = second_end - second_start;
    if (first_bytes + second_bytes > max_combined_bytes) {
        plan.failReason = TwoFetchFailReason::TotalSize;
        return plan;
    }

    const Addr page = first_start / page_size;
    if ((first_end - 1) / page_size != page ||
        second_start / page_size != page ||
        (second_end - 1) / page_size != page) {
        plan.failReason = TwoFetchFailReason::PageConflict;
        return plan;
    }

    const auto second_range = demandFetchRange(
        second_start, second_end, line_size, buffer_capacity);
    if (second_range[0] + second_range[1] < second_bytes) {
        plan.failReason = TwoFetchFailReason::TotalSize;
        return plan;
    }

    plan.paired = true;
    plan.secondRange = second_range;
    plan.secondStartPC = second_start;
    plan.secondFtqId = second->ftqId;
    return plan;
}

/**
 * Whether a 4-byte RISC-V instruction starting at the last halfword of a
 * not-taken first block can be stitched directly with the already-fetched
 * second slot in the same two-fetch bundle.
 */
inline bool
canStitchInBundleHalfword(Addr low_pc, bool first_taken, Addr first_end,
                          Addr second_start, unsigned second_valid_bytes)
{
    return !first_taken && low_pc + 2 == first_end &&
           second_start == low_pc + 2 && second_valid_bytes >= 2;
}

/**
 * Whether Fetch can transition directly from slot 0 to the already-fetched
 * slot 1 after consuming the first FTQ target.
 */
inline bool
canAdvanceToSecondSlot(
    Addr curr_pc, Addr next_pc,
    const branch_prediction::btb_pred::FetchBlockPrediction &first,
    const branch_prediction::btb_pred::FetchBlockPrediction &second,
    uint64_t expected_second_ftq_id)
{
    if (second.ftqId != expected_second_ftq_id)
        return false;
    if (next_pc == second.startPC)
        return next_pc < second.endPC;
    return !first.taken && curr_pc + 2 == first.endPC &&
           next_pc == second.startPC + 2 && next_pc < second.endPC;
}

} // namespace gem5::o3

#endif // __CPU_O3_TWO_FETCH_HH__
