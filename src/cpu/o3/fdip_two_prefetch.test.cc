/*
 * Copyright (c) 2026 OpenXiangShan
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <gtest/gtest.h>

#include <utility>

#include "cpu/o3/fdip_two_prefetch.hh"

namespace gem5::o3
{

namespace
{

using Case = prefetch::FDIPTwoPrefetchCase;
using branch_prediction::btb_pred::FetchBlockPrediction;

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

TEST(FdipTwoPrefetchTest, OddLineTailBundles)
{
    const auto single = fdipTargetLines(60, 0x8000103f, 0x80001040, 64, 66);
    const auto cross = fdipTargetLines(61, 0x8000103f, 0x80001041, 64, 66);
    const auto same = fdipTargetLines(61, 0x80001021, 0x80001029, 64, 66);
    const auto next = fdipTargetLines(62, 0x80001041, 0x80001049, 64, 66);
    const auto conflict = fdipTargetLines(62, 0x80001081, 0x80001089, 64, 66);
    EXPECT_EQ(single.firstLine, 0x80001000u);
    EXPECT_EQ(cross.firstLine, 0x80001000u);
    EXPECT_FALSE(single.crossLine);
    EXPECT_TRUE(cross.crossLine);

    const struct
    {
        FdipTargetLines first;
        FdipTargetLines second;
        Case twoCase;
        unsigned advance;
        unsigned lineCount;
    } cases[] = {
        {single, same, Case::SameLine, 2, 1},
        {single, cross, Case::SameLine, 2, 2},
        {cross, next, Case::Overlap1, 2, 2},
        {next, cross, Case::Overlap2, 2, 2},
        {single, next, Case::Interleave, 2, 2},
        {single, conflict, Case::Conflict, 1, 1},
    };
    for (const auto &test : cases) {
        SCOPED_TRACE(static_cast<unsigned>(test.twoCase));
        const auto plan = planFdipBundle(test.first, &test.second, 64);
        EXPECT_EQ(plan.twoCase, test.twoCase);
        EXPECT_EQ(plan.advance, test.advance);
        ASSERT_EQ(plan.lineCount, test.lineCount);
        EXPECT_EQ(plan.lines[0].vaddr, 0x80001000u);
        if (test.lineCount == 2) {
            EXPECT_EQ(plan.lines[1].vaddr, 0x80001040u);
        }
    }
}

TEST(FdipTwoPrefetchTest, OddPageTailStaysOnPage)
{
    const auto next = fdipTargetLines(71, 0x80002001, 0x80002009, 64, 66);
    for (const Addr pc : {0x80001fffu, 0x80001ffdu}) {
        SCOPED_TRACE(pc);
        const auto tail = fdipTargetLines(70, pc, pc + 15, 64, 66);
        EXPECT_EQ(tail.firstLine, 0x80001fc0u);
        EXPECT_FALSE(tail.crossLine);
        const auto plan = planFdipBundle(tail, &next, 64);
        EXPECT_EQ(plan.twoCase, Case::Conflict);
        EXPECT_EQ(plan.advance, 1u);
        ASSERT_EQ(plan.lineCount, 1u);
        EXPECT_EQ(plan.lines[0].vaddr, 0x80001fc0u);
    }
}

TEST(FdipTwoPrefetchTest, TraceTakenBranchLengths)
{
    FetchBlockPrediction pred{80, 0x80001020, 0x80001060, true,
                              0x8000103c, 0, 0};
    for (const unsigned bytes : {1u, 2u, 3u, 5u, 6u, 15u}) {
        SCOPED_TRACE(bytes);
        pred.controlBytes = bytes;
        EXPECT_FALSE(fdipTargetLines(pred, 64, 66, false).crossLine);

        const auto lines = fdipTargetLines(pred, 64, 66, true);
        EXPECT_EQ(lines.ftqId, pred.ftqId);
        EXPECT_EQ(lines.startPC, pred.startPC);
        EXPECT_EQ(lines.firstLine, 0x80001000u);
        EXPECT_EQ(lines.crossLine, bytes > 4);
    }
}

TEST(FdipTwoPrefetchTest, TraceTakenBranchClipsAtPageTail)
{
    const FetchBlockPrediction pred{81, 0x80001fc0, 0x80002000, true,
                                    0x80001ff8, 0, 15};
    const auto lines = fdipTargetLines(pred, 64, 66, true);
    EXPECT_EQ(lines.firstLine, 0x80001fc0u);
    EXPECT_FALSE(lines.crossLine);
}

TEST(FdipTwoPrefetchTest, TraceOneByteReturnKeepsDemandFootprint)
{
    const FetchBlockPrediction pred{82, 0x80001021, 0x80001060, true,
                                    0x8000103f, 0, 1};
    EXPECT_TRUE(fdipTargetLines(pred, 64, 66, true).crossLine);
}

TEST(FdipTwoPrefetchTest, TraceTakenBranchRespectsTinyBuffer)
{
    const FetchBlockPrediction pred{83, 0x8000103b, 0x80001060, true,
                                    0x8000103b, 0, 7};
    EXPECT_FALSE(fdipTargetLines(pred, 64, 4, true).crossLine);
    EXPECT_TRUE(fdipTargetLines(pred, 64, 66, true).crossLine);
}

TEST(FdipTwoPrefetchTest, TraceRefillBeyondInitialBufferWindow)
{
    // 64B fetch buffer: initial fetch from 0x1000 stops at 0x1040, but the
    // 7B branch at 0x103c refills from controlPC and crosses into 0x1040.
    const FetchBlockPrediction buf64{84, 0x80001000, 0x80001040, true,
                                     0x8000103c, 0, 7};
    EXPECT_FALSE(fdipTargetLines(buf64, 64, 64, false).crossLine);
    EXPECT_TRUE(fdipTargetLines(buf64, 64, 64, true).crossLine);

    // 4B fetch buffer: initial fetch from 0x103b stops at 0x103f, while the
    // refill at controlPC=0x103f crosses into line 0x1040.
    const FetchBlockPrediction buf4{85, 0x8000103b, 0x80001040, true,
                                    0x8000103f, 0, 4};
    EXPECT_FALSE(fdipTargetLines(buf4, 64, 4, false).crossLine);
    EXPECT_TRUE(fdipTargetLines(buf4, 64, 4, true).crossLine);

    // 1B return at line tail under 4B buffer also refills across 0x1040.
    const FetchBlockPrediction ret1{86, 0x8000103b, 0x80001040, true,
                                    0x8000103f, 0, 1};
    EXPECT_TRUE(fdipTargetLines(ret1, 64, 4, true).crossLine);

    // Taken branch already on the second line under a small buffer.
    const FetchBlockPrediction line1{87, 0x80001000, 0x80001060, true,
                                     0x80001044, 0, 4};
    EXPECT_FALSE(fdipTargetLines(line1, 64, 4, false).crossLine);
    EXPECT_TRUE(fdipTargetLines(line1, 64, 4, true).crossLine);

    // Initial {64, 0} fetch already buffers a 1B return at 0x103e/0x103f or
    // a 3B branch at 0x103d; ensureInstructionBytes() does not refill.
    for (const auto &[ctrl_pc, bytes] :
         {std::pair<Addr, unsigned>{0x8000103eu, 1u},
          std::pair<Addr, unsigned>{0x8000103fu, 1u},
          std::pair<Addr, unsigned>{0x8000103du, 3u}}) {
        const FetchBlockPrediction buffered{88, 0x80001000, 0x80001040, true,
                                            ctrl_pc, 0, bytes};
        EXPECT_FALSE(fdipTargetLines(buffered, 64, 64, true).crossLine);
    }
    // A 3B branch at 0x103e crosses 0x1040 and must still trigger a refill.
    const FetchBlockPrediction cross3{89, 0x80001000, 0x80001040, true,
                                      0x8000103e, 0, 3};
    EXPECT_TRUE(fdipTargetLines(cross3, 64, 64, true).crossLine);

    // Under a 4B buffer, a 1B return at 0x103e is already inside [0x103b,0x103f).
    const FetchBlockPrediction buf4_buffered{90, 0x8000103b, 0x80001040, true,
                                             0x8000103e, 0, 1};
    EXPECT_FALSE(fdipTargetLines(buf4_buffered, 64, 4, true).crossLine);
}

TEST(FdipTwoPrefetchTest, TraceTakenBranchSaturatesAtMaxAddr)
{
    const FetchBlockPrediction pred{88, MaxAddr - 63, MaxAddr, true,
                                    MaxAddr - 3, 0, 15};
    const auto lines = fdipTargetLines(pred, 64, 66, true);
    EXPECT_EQ(lines.firstLine, MaxAddr - 63);
    EXPECT_FALSE(lines.crossLine);

    const FetchBlockPrediction prev_line{89, MaxAddr - 127, MaxAddr, true,
                                         MaxAddr - 67, 0, 15};
    const auto prev = fdipTargetLines(prev_line, 64, 64, true);
    EXPECT_EQ(prev.firstLine, MaxAddr - 127);
    EXPECT_TRUE(prev.crossLine);
}

} // namespace
} // namespace gem5::o3
