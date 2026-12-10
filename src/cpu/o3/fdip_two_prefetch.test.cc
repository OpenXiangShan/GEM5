/*
 * Copyright (c) 2026 OpenXiangShan
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <gtest/gtest.h>

#include "cpu/o3/fdip_two_prefetch.hh"

namespace gem5::o3
{

namespace
{

using Case = prefetch::FDIPTwoPrefetchCase;

TEST(FdipTwoPrefetchTest, SameLineSingleAndCrossLine)
{
    const auto a = fdipTargetLines(10, 0x1000, 0x1010, 64, 66);
    const auto b = fdipTargetLines(11, 0x1020, 0x1030, 64, 66);
    const auto plan1 = planFdipBundle(a, &b, 64);
    EXPECT_EQ(plan1.twoCase, Case::SameLine);
    EXPECT_EQ(plan1.advance, 2u);
    ASSERT_EQ(plan1.lineCount, 1u);
    EXPECT_EQ(plan1.lines[0].vaddr, 0x1000u);

    const auto c = fdipTargetLines(11, 0x1030, 0x1050, 64, 66);
    const auto plan2 = planFdipBundle(a, &c, 64);
    EXPECT_EQ(plan2.twoCase, Case::SameLine);
    EXPECT_EQ(plan2.advance, 2u);
    ASSERT_EQ(plan2.lineCount, 2u);
    EXPECT_EQ(plan2.lines[0].vaddr, 0x1000u);
    EXPECT_EQ(plan2.lines[1].vaddr, 0x1040u);
}

TEST(FdipTwoPrefetchTest, Overlap1AndOverlap2)
{
    const auto a = fdipTargetLines(20, 0x1030, 0x1050, 64, 66);
    const auto b = fdipTargetLines(21, 0x1050, 0x1060, 64, 66);
    const auto p1 = planFdipBundle(a, &b, 64);
    EXPECT_EQ(p1.twoCase, Case::Overlap1);
    EXPECT_EQ(p1.advance, 2u);
    ASSERT_EQ(p1.lineCount, 2u);
    EXPECT_EQ(p1.lines[0].vaddr, 0x1000u);
    EXPECT_EQ(p1.lines[1].vaddr, 0x1040u);

    // Reverse overlap: first is on line 1, second crosses line 0 -> line 1.
    // Match RTL TwoFetch.scala: port 0 takes second's start line (0x1000)
    // before port 1's next line (0x1040).
    const auto d = fdipTargetLines(20, 0x1048, 0x1058, 64, 66);
    const auto e = fdipTargetLines(21, 0x1030, 0x1050, 64, 66);
    const auto p2 = planFdipBundle(d, &e, 64);
    EXPECT_EQ(p2.twoCase, Case::Overlap2);
    EXPECT_EQ(p2.advance, 2u);
    ASSERT_EQ(p2.lineCount, 2u);
    EXPECT_EQ(p2.lines[0].vaddr, 0x1000u);
    EXPECT_EQ(p2.lines[0].ftqId, 21u);
    EXPECT_EQ(p2.lines[1].vaddr, 0x1040u);
    EXPECT_EQ(p2.lines[1].ftqId, 20u);
}

TEST(FdipTwoPrefetchTest, InterleaveAndBankConflict)
{
    // Even line (0x1000) and odd line (0x10c0) interleave cleanly.
    const auto a = fdipTargetLines(30, 0x1000, 0x1010, 64, 66);
    const auto b = fdipTargetLines(31, 0x10c0, 0x10d0, 64, 66);
    const auto p1 = planFdipBundle(a, &b, 64);
    EXPECT_EQ(p1.twoCase, Case::Interleave);
    EXPECT_EQ(p1.advance, 2u);
    ASSERT_EQ(p1.lineCount, 2u);
    EXPECT_EQ(p1.lines[0].vaddr, 0x1000u);
    EXPECT_EQ(p1.lines[1].vaddr, 0x10c0u);

    // Same parity (even 0x1000 and even 0x1080) conflicts in 2-bank meta array.
    const auto c = fdipTargetLines(31, 0x1080, 0x1090, 64, 66);
    const auto p2 = planFdipBundle(a, &c, 64);
    EXPECT_EQ(p2.twoCase, Case::Conflict);
    EXPECT_EQ(p2.advance, 1u);
    ASSERT_EQ(p2.lineCount, 1u);
    EXPECT_EQ(p2.lines[0].vaddr, 0x1000u);
}

TEST(FdipTwoPrefetchTest, PageTailClipsSecondLineAndCrossPageConflicts)
{
    // A block at the end of a 4 KiB page must not cross into the next page.
    const auto tail = fdipTargetLines(40, 0x1fc0, 0x2010, 64, 66);
    EXPECT_EQ(tail.firstLine, 0x1fc0u);
    EXPECT_FALSE(tail.crossLine);

    // Two blocks in different pages cannot be paired into one ITLB lookup.
    const auto next_page = fdipTargetLines(41, 0x2000, 0x2010, 64, 66);
    const auto plan = planFdipBundle(tail, &next_page, 64);
    EXPECT_EQ(plan.twoCase, Case::Conflict);
    EXPECT_EQ(plan.advance, 1u);
    ASSERT_EQ(plan.lineCount, 1u);
    EXPECT_EQ(plan.lines[0].vaddr, 0x1fc0u);
}

TEST(FdipTwoPrefetchTest, TakenShortBlockAvoidsSpuriousSecondLine)
{
    // Start near line start, taken early within line 0: no second line.
    const auto early_taken = fdipTargetLines(50, 0x1028, 0x1030, 64, 66);
    EXPECT_FALSE(early_taken.crossLine);

    // Non-64B line size (32B) works without hardcoded 64B assumptions.
    const auto narrow = fdipTargetLines(51, 0x1018, 0x1028, 32, 66);
    EXPECT_EQ(narrow.firstLine, 0x1000u);
    EXPECT_TRUE(narrow.crossLine);
    const auto plan = planFdipBundle(narrow, nullptr, 32);
    EXPECT_EQ(plan.twoCase, Case::SingleTarget);
    ASSERT_EQ(plan.lineCount, 2u);
    EXPECT_EQ(plan.lines[0].vaddr, 0x1000u);
    EXPECT_EQ(plan.lines[1].vaddr, 0x1020u);
}

TEST(FdipTwoPrefetchTest, LookaheadIncludesExactRtlDepthBoundary)
{
    const uint64_t demand = 1ULL << 32;
    EXPECT_FALSE(fdipWithinLookahead(demand - 1, demand, 32));
    EXPECT_TRUE(fdipWithinLookahead(demand, demand, 32));
    EXPECT_TRUE(fdipWithinLookahead(demand + 1, demand, 32));
    EXPECT_TRUE(fdipWithinLookahead(demand + 32, demand, 32));
    EXPECT_FALSE(fdipWithinLookahead(demand + 33, demand, 32));
    EXPECT_FALSE(fdipWithinLookahead(demand + 1, demand, 0));
}

} // namespace
} // namespace gem5::o3
