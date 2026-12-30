/*
 * Copyright (c) 2026 OpenXiangShan
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <gtest/gtest.h>

#include "cpu/o3/demand_fetch_request.hh"
#include "cpu/pred/btb/common.hh"
#include "sim/cur_tick.hh"

namespace gem5::o3
{
namespace
{

using branch_prediction::btb_pred::FetchBlockPrediction;
using branch_prediction::btb_pred::FullBTBPrediction;

RequestPtr
makeRequest(Addr addr, unsigned size)
{
    static thread_local Tick tick = 0;
    auto *previous = Gem5Internal::_curTickPtr;
    Gem5Internal::_curTickPtr = &tick;
    auto req = std::make_shared<Request>(addr, size, 0, 0);
    Gem5Internal::_curTickPtr = previous;
    return req;
}

RequestPtr
makeVirtRequest(Addr vaddr, unsigned size)
{
    static thread_local Tick tick = 0;
    auto *previous = Gem5Internal::_curTickPtr;
    Gem5Internal::_curTickPtr = &tick;
    auto req = std::make_shared<Request>(vaddr, size, 0, 0, vaddr, 0);
    Gem5Internal::_curTickPtr = previous;
    return req;
}

TEST(DemandFetch, TakenRangeSkipsUnusedSecondLine)
{
    FetchBlockPrediction block{0, 0x30, 0x60, true, 0x3e, 0x90, 2};
    EXPECT_EQ(demandFetchRange(block.startPC, block.demandEndPC(), 64, 66),
              (std::array<unsigned, 2>{16, 0}));

    block.controlBytes = 4;
    EXPECT_EQ(demandFetchRange(block.startPC, block.demandEndPC(), 64, 66),
              (std::array<unsigned, 2>{16, 8}));

    for (unsigned unknown : {0U, 3U, 255U}) {
        block.controlBytes = unknown;
        EXPECT_EQ(block.demandEndPC(), 0x42);
    }

    block.endPC = 0x40;
    EXPECT_EQ(demandFetchRange(block.startPC, block.demandEndPC(), 64, 66),
              (std::array<unsigned, 2>{16, 8}));

    block.endPC = 0x60;
    block.taken = false;
    EXPECT_EQ(demandFetchRange(block.startPC, block.demandEndPC(), 64, 66),
              (std::array<unsigned, 2>{16, 32}));
}

TEST(DemandFetch, PageTailRequiresOnlyOneInitialLine)
{
    FullBTBPrediction pred;
    pred.bbStart = 0xfe0;
    EXPECT_EQ(pred.getFallThrough(64), 0x1000);
    EXPECT_EQ(pred.getTarget(64), 0x1000);
    EXPECT_EQ(demandFetchRange(0xfe0, 0x1020, 64, 66),
              (std::array<unsigned, 2>{32, 0}));
    EXPECT_EQ(demandFetchRange(0xffe, 0x1002, 64, 66),
              (std::array<unsigned, 2>{2, 0}));
    EXPECT_EQ(riscvInstructionBytes(0x01), 2);
    EXPECT_EQ(riscvInstructionBytes(0x93), 4);
}


TEST(DemandFetch, SameLineFtqBoundaryUsesSuccessorBank)
{
    EXPECT_EQ(demandFetchRange(0x20, 0x60, 64, 66),
              (std::array<unsigned, 2>{32, 32}));
    EXPECT_EQ(demandFetchRange(0x60, 0x63, 64, 66),
              (std::array<unsigned, 2>{8, 0}));
    EXPECT_EQ(demandFetchRange(0x60, 0x63, 64, 6),
              (std::array<unsigned, 2>{6, 0}));
    EXPECT_TRUE(canStitchFetchHalfword(0x5e, false, 0x60));
    EXPECT_FALSE(canStitchFetchHalfword(0x5e, true, 0x60));
    EXPECT_FALSE(canStitchFetchHalfword(0x5e, false, 0x80));

    const PendingFetchHalfword low{0x5e, 8, {0x93, 0x04}, 0};
    const uint8_t high[] = {0x90, 0x04};
    EXPECT_TRUE(low.matches(8, 9, 0x60));
    EXPECT_EQ(low.join(high), (std::array<uint8_t, 4>{0x93, 4, 0x90, 4}));
}

TEST(DemandFetch, UnalignedTracePageAndLineSuffixes)
{
    EXPECT_EQ(demandFetchRange(0x80010ffd, 0x80011001, 64, 66),
              (std::array<unsigned, 2>{3, 0}));
    EXPECT_EQ(fetchFragmentBytes(0x80011000, 1, 64), 1);
    EXPECT_EQ(demandFetchRange(0x80010fff, 0x80011003, 64, 66),
              (std::array<unsigned, 2>{1, 0}));
    EXPECT_EQ(fetchFragmentBytes(0x80011000, 3, 64), 3);

    EXPECT_EQ(fetchFragmentBytes(0x8001103f, 3, 64), 1);
    EXPECT_EQ(fetchFragmentBytes(0x80011040, 2, 64), 2);
}

TEST(DemandFetch, JoinHalfwordsAcrossCacheLine)
{
    const PendingFetchHalfword low{0x3e, 8, {0x6f, 0x00}, 0};
    const uint8_t high[] = {0x80, 0x00};
    EXPECT_TRUE(low.matches(8, 9, 0x40));
    EXPECT_EQ(low.join(high), (std::array<uint8_t, 4>{0x6f, 0, 0x80, 0}));
}

TEST(DemandFetch, JoinHalfwordsAcrossPage)
{
    const PendingFetchHalfword low{0x40004ffe, 8, {0x93, 0x04}, 0};
    const uint8_t high[] = {0x90, 0x04};
    EXPECT_EQ(low.pc, 0x40004ffe);
    EXPECT_EQ(low.nextPC(), 0x40005000);
    EXPECT_TRUE(low.matches(8, 9, 0x40005000));
    EXPECT_EQ(low.join(high), (std::array<uint8_t, 4>{0x93, 4, 0x90, 4}));
}

TEST(DemandFetch, RejectDiscontinuousHalfwordAfterRedirect)
{
    const PendingFetchHalfword low{0xffe, 8, {0x93, 0x04}, 0};
    EXPECT_FALSE(low.matches(8, 9, 0x1002));
    EXPECT_FALSE(low.matches(8, 10, 0x1000));
    EXPECT_FALSE(low.matches(9, 10, 0x1000));
}

TEST(DemandFetch, OutOfOrderResponseExposesOnlyContiguousBytes)
{
    DemandFetchRequest group;
    auto first = makeRequest(0x30, 16);
    auto second = makeRequest(0x40, 32);
    group.add(first);
    group.add(second);
    EXPECT_EQ(group.totalSize, 48);
    group.find(second)->status = AccessComplete;
    EXPECT_EQ(group.getOverallStatus(), TlbWait);
    EXPECT_EQ(group.completedBytes(), 0);
    group.find(first)->status = AccessComplete;
    EXPECT_EQ(group.getOverallStatus(), AccessComplete);
    EXPECT_EQ(group.completedBytes(), 48);
}

TEST(DemandFetch, FirstFaultDropsRegisteredSibling)
{
    DemandFetchRequest group;
    auto first = makeRequest(0x30, 16);
    auto second = makeRequest(0x40, 32);
    group.add(first);
    group.add(second);
    group.find(first)->status = AccessFailed;
    EXPECT_EQ(group.getOverallStatus(), AccessFailed);
    group.discardAfterFault();
    EXPECT_EQ(group.totalSize, 16);
    EXPECT_EQ(group.lines.size(), 1);
    EXPECT_EQ(group.find(second), nullptr);
    EXPECT_EQ(group.completedBytes(), 0);
    group.reset();
    group.add(makeRequest(0x30, 16));
    EXPECT_EQ(group.find(first), nullptr);
}

TEST(DemandFetch, LaterFaultWaitsForEarlierBytes)
{
    DemandFetchRequest group;
    auto first = makeRequest(0x30, 16);
    auto second = makeRequest(0x40, 32);
    group.add(first);
    group.add(second);
    group.find(first)->status = CacheWaitRetry;
    group.find(second)->status = AccessFailed;
    EXPECT_EQ(group.getOverallStatus(), CacheWaitRetry);
    group.find(first)->status = AccessComplete;
    EXPECT_EQ(group.getOverallStatus(), AccessFailed);
    EXPECT_EQ(group.completedBytes(), 16);
}

TEST(DemandFetch, MetadataAtOddLineAndPageTails)
{
    constexpr unsigned line_size = 64;
    constexpr unsigned capacity = 66;
    for (const Addr pc : {Addr(0x83f), Addr(0xfff)}) {
        for (unsigned size = 1; size <= 15; ++size) {
            const unsigned bytes = traceMetadataFetchBytes(pc, size, capacity);
            const auto range = demandFetchRange(pc, pc + bytes, line_size,
                                                capacity);
            EXPECT_EQ(range[0], 1u);
            EXPECT_LE(range[1], line_size);
            EXPECT_GE(range[0] + range[1], bytes);
            EXPECT_EQ(bytes, pc == 0xfff ? 1u : size);
        }
    }
}

TEST(DemandFetch, MetadataLargerThanFetchBufferRequestsOnlyCapacity)
{
    constexpr unsigned capacity = 4;
    EXPECT_EQ(traceMetadataFetchBytes(0x103, 7, capacity), 4u);
    EXPECT_EQ(traceMetadataFetchBytes(0xffd, 7, capacity), 3u);
    EXPECT_EQ(traceMetadataFetchBytes(0x103, 1, capacity), 1u);
}

TEST(DemandFetch, DualSlotTrackingDegradationAndTeaIsolation)
{
    DemandFetchRequest group;
    auto s0_l0 = makeVirtRequest(0x1000, 16);
    auto s1_l0 = makeVirtRequest(0x1000, 16);
    auto s1_l1 = makeVirtRequest(0x1040, 8);
    group.add(s0_l0, 0);
    group.add(s1_l0, 1);
    group.add(s1_l1, 1);
    EXPECT_EQ(group.totalSize, 40u);
    EXPECT_TRUE(group.hasPendingTranslation());
    EXPECT_TRUE(group.hasSlot(0));
    EXPECT_TRUE(group.hasSlot(1));

    // TlbComplete while another line still waits reports TlbWait.
    group.find(s0_l0)->status = TlbComplete;
    EXPECT_EQ(group.getOverallStatus(), TlbWait);
    EXPECT_TRUE(group.hasPendingTranslation());

    // Discarding slot 1 cleanly leaves only slot 0.
    group.discardSlot(1);
    EXPECT_EQ(group.totalSize, 16u);
    EXPECT_FALSE(group.hasSlot(1));
    EXPECT_FALSE(group.hasPendingTranslation());

    // Re-add slot 1 and verify independent per-slot completion & TEA isolation.
    group.add(s1_l0, 1);
    group.find(s0_l0)->status = AccessComplete;
    group.find(s0_l0)->teaPsv = 0x1;
    group.find(s1_l0)->status = AccessComplete;
    group.find(s1_l0)->teaPsv = 0x2;
    EXPECT_EQ(group.getOverallStatus(), AccessComplete);
    EXPECT_EQ(group.completedBytes(0), 16u);
    EXPECT_EQ(group.completedBytes(1), 16u);
    EXPECT_EQ(group.takeTeaEvents(0x1000, 4, 0), 0x1u);
    EXPECT_EQ(group.takeTeaEvents(0x1000, 4, 1), 0x2u);

    // Failure in slot 1 keeps slot 0 completed bytes intact.
    group.find(s1_l0)->status = AccessFailed;
    EXPECT_EQ(group.getOverallStatus(), AccessFailed);
    EXPECT_EQ(group.firstFailedSlot(), std::optional<uint8_t>(1));
    group.discardAfterFault();
    EXPECT_EQ(group.completedBytes(0), 16u);
    EXPECT_EQ(group.completedBytes(1), 0u);
}

} // anonymous namespace
} // namespace gem5::o3
