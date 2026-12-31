/*
 * Copyright (c) 2026 OpenXiangShan
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <gtest/gtest.h>

#include "cpu/o3/two_fetch.hh"

namespace gem5::o3
{
namespace
{

using branch_prediction::btb_pred::FetchBlockPrediction;

TEST(TwoFetch, RejectsWhenNoNextTarget)
{
    const FetchBlockPrediction first{1, 0x1000, 0x1020, true, 0x1004, 0x1080, 2};
    const auto plan = planTwoFetch(first.startPC, first, nullptr, 64, 66, 64);
    EXPECT_FALSE(plan.paired);
    EXPECT_EQ(plan.failReason, TwoFetchFailReason::NoNextTarget);
    EXPECT_EQ(plan.firstRange, (std::array<unsigned, 2>{8, 0}));
}

TEST(TwoFetch, PairsTakenForwardAcrossLinesAndLargeJumpHole)
{
    // Forward jump across cache lines with a >64B jump hole, but effective
    // instruction bytes (10B + 20B = 30B) fit within 64B on the same page.
    const FetchBlockPrediction first{1, 0x1000, 0x1020, true, 0x1006, 0x1200, 4};
    const FetchBlockPrediction second{2, 0x1200, 0x1220, true, 0x1210, 0x1300, 4};

    const auto plan = planTwoFetch(first.startPC, first, &second, 64, 66, 64);
    EXPECT_TRUE(plan.paired);
    EXPECT_EQ(plan.secondStartPC, 0x1200);
    EXPECT_EQ(plan.secondFtqId, 2u);
    EXPECT_EQ(plan.firstRange, (std::array<unsigned, 2>{16, 0}));
    EXPECT_EQ(plan.secondRange, (std::array<unsigned, 2>{24, 0}));
}

TEST(TwoFetch, PairsTakenBackwardLoopSamePage)
{
    // Backward branch to an address lower than first.startPC on the same page.
    const FetchBlockPrediction first{5, 0x1080, 0x10a0, true, 0x108c, 0x1000, 4};
    const FetchBlockPrediction second{6, 0x1000, 0x1020, false, 0, 0, 0};

    const auto plan = planTwoFetch(first.startPC, first, &second, 64, 66, 64);
    EXPECT_TRUE(plan.paired);
    EXPECT_EQ(plan.secondStartPC, 0x1000);
    EXPECT_EQ(plan.secondFtqId, 6u);
    EXPECT_EQ(plan.firstRange, (std::array<unsigned, 2>{16, 0}));
    EXPECT_EQ(plan.secondRange, (std::array<unsigned, 2>{32, 0}));
}

TEST(TwoFetch, PairsNotTakenFallThroughBlocksAtExactBudget)
{
    // Two consecutive 32B not-taken blocks total exactly 64B.
    const FetchBlockPrediction first{10, 0x1000, 0x1020, false, 0, 0, 0};
    const FetchBlockPrediction second{11, 0x1020, 0x1040, false, 0, 0, 0};

    const auto plan = planTwoFetch(first.startPC, first, &second, 64, 66, 64);
    EXPECT_TRUE(plan.paired);
    EXPECT_EQ(plan.firstRange, (std::array<unsigned, 2>{32, 0}));
    EXPECT_EQ(plan.secondRange, (std::array<unsigned, 2>{32, 0}));
}

TEST(TwoFetch, PairsFourCacheLineFragmentsWithinBudget)
{
    // Both blocks straddle cache-line boundaries (16B + 32B = 48B <= 64B).
    const FetchBlockPrediction first{20, 0x1038, 0x1060, true, 0x1044, 0x10b0, 4};
    const FetchBlockPrediction second{21, 0x10b0, 0x10e0, true, 0x10cc, 0x1100, 4};

    const auto plan = planTwoFetch(first.startPC, first, &second, 64, 66, 64);
    EXPECT_TRUE(plan.paired);
    EXPECT_EQ(plan.firstRange, (std::array<unsigned, 2>{8, 8}));
    EXPECT_EQ(plan.secondRange, (std::array<unsigned, 2>{16, 16}));
}

TEST(TwoFetch, RejectsWhenCombinedBytesExceedMax)
{
    // 34B + 32B = 66B > 64B.
    const FetchBlockPrediction first{30, 0x1000, 0x1040, true, 0x101e, 0x1040, 4};
    const FetchBlockPrediction second{31, 0x1040, 0x1060, false, 0, 0, 0};

    const auto plan = planTwoFetch(first.startPC, first, &second, 64, 66, 64);
    EXPECT_FALSE(plan.paired);
    EXPECT_EQ(plan.failReason, TwoFetchFailReason::TotalSize);
}

TEST(TwoFetch, EnforcesSameVirtualPageConstraint)
{
    // Cross-page jump fails with PageConflict.
    const FetchBlockPrediction first{40, 0x1fe0, 0x2000, false, 0, 0, 0};
    const FetchBlockPrediction cross_page{41, 0x2000, 0x2020, false, 0, 0, 0};
    auto plan = planTwoFetch(first.startPC, first, &cross_page, 64, 66, 64);
    EXPECT_FALSE(plan.paired);
    EXPECT_EQ(plan.failReason, TwoFetchFailReason::PageConflict);

    // First block straddling a page tail (4B branch at 0x1ffe -> 0x2002) fails.
    const FetchBlockPrediction page_tail{
        42, 0x1ff8, 0x2000, true, 0x1ffe, 0x1000, 4};
    const FetchBlockPrediction same_page_target{
        43, 0x1000, 0x1010, false, 0, 0, 0};
    plan = planTwoFetch(page_tail.startPC, page_tail, &same_page_target,
                        64, 66, 64);
    EXPECT_FALSE(plan.paired);
    EXPECT_EQ(plan.failReason, TwoFetchFailReason::PageConflict);

    // Second block ending cleanly at the page boundary (0x2000) succeeds.
    const FetchBlockPrediction before_tail{
        44, 0x1fc0, 0x1fe0, false, 0, 0, 0};
    const FetchBlockPrediction at_tail{
        45, 0x1fe0, 0x2000, false, 0, 0, 0};
    plan = planTwoFetch(before_tail.startPC, before_tail, &at_tail,
                        64, 66, 64);
    EXPECT_TRUE(plan.paired);
    EXPECT_EQ(plan.firstRange, (std::array<unsigned, 2>{32, 0}));
    EXPECT_EQ(plan.secondRange, (std::array<unsigned, 2>{32, 0}));
}

TEST(TwoFetch, RejectsTargetMismatch)
{
    const FetchBlockPrediction first{50, 0x1000, 0x1020, true, 0x1004, 0x1080, 2};
    const FetchBlockPrediction wrong_target{
        51, 0x1040, 0x1060, false, 0, 0, 0};

    const auto plan = planTwoFetch(first.startPC, first, &wrong_target,
                                   64, 66, 64);
    EXPECT_FALSE(plan.paired);
    EXPECT_EQ(plan.failReason, TwoFetchFailReason::TargetMismatch);
}

TEST(TwoFetch, InBundleStitchAndSecondSlotTransition)
{
    EXPECT_TRUE(canStitchInBundleHalfword(0x101e, false, 0x1020, 0x1020, 32));
    EXPECT_FALSE(canStitchInBundleHalfword(0x101e, true, 0x1020, 0x1020, 32));
    EXPECT_FALSE(canStitchInBundleHalfword(0x101e, false, 0x1020, 0x1040, 32));
    EXPECT_FALSE(canStitchInBundleHalfword(0x101e, false, 0x1020, 0x1020, 0));

    // Taken jump to second.startPC.
    const FetchBlockPrediction taken_first{
        60, 0x1000, 0x1020, true, 0x1008, 0x1080, 4};
    const FetchBlockPrediction taken_second{
        61, 0x1080, 0x10a0, false, 0, 0, 0};
    EXPECT_TRUE(canAdvanceToSecondSlot(
        0x1008, 0x1080, taken_first, taken_second, 61));
    EXPECT_FALSE(canAdvanceToSecondSlot(
        0x1008, 0x1082, taken_first, taken_second, 61));
    EXPECT_FALSE(canAdvanceToSecondSlot(
        0x1008, 0x1080, taken_first, taken_second, 62));

    // Not-taken fall-through and cross-block 4B RVI (+2 into second block).
    const FetchBlockPrediction fall_first{
        70, 0x1000, 0x1020, false, 0, 0, 0};
    const FetchBlockPrediction fall_second{
        71, 0x1020, 0x1040, false, 0, 0, 0};
    EXPECT_TRUE(canAdvanceToSecondSlot(
        0x101e, 0x1020, fall_first, fall_second, 71));
    EXPECT_TRUE(canAdvanceToSecondSlot(
        0x101e, 0x1022, fall_first, fall_second, 71));
    EXPECT_FALSE(canAdvanceToSecondSlot(
        0x101c, 0x1022, fall_first, fall_second, 71));
}

} // anonymous namespace
} // namespace gem5::o3
