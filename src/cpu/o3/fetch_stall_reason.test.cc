/*
 * Copyright (c) 2026 OpenXiangShan
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <gtest/gtest.h>

#include "cpu/o3/fetch_stall_reason.hh"

namespace gem5::o3
{
namespace
{

TEST(DecodeFetchStallReasonTest, ShortBypassUsesItsOwnPacket)
{
    const std::vector<StallReason> previous(8, StallReason::IcacheStall);
    auto packet = std::vector<StallReason>(8, StallReason::FetchFragStall);
    for (unsigned i = 0; i < 3; ++i) {
        packet[i] = StallReason::NoStall;
    }
    std::vector<StallReason> result;
    decodeFetchStallReasons(result,
        previous, false, &packet, 0, 3, 8);
    for (unsigned i = 0; i < 8; ++i) {
        EXPECT_EQ(result[i], i < 3 ? StallReason::NoStall :
                                    StallReason::FetchFragStall);
    }
}

TEST(DecodeFetchStallReasonTest, BufferedNormalKeepsOriginalCause)
{
    const std::vector<StallReason> current(8, StallReason::BpStall);
    auto packet = std::vector<StallReason>(8, StallReason::ITlbStall);
    packet[0] = packet[1] = StallReason::NoStall;
    std::vector<StallReason> result;
    decodeFetchStallReasons(result,
        current, false, &packet, 0, 2, 8);
    EXPECT_EQ(result[0], StallReason::NoStall);
    EXPECT_EQ(result[1], StallReason::NoStall);
    EXPECT_EQ(result[2], StallReason::ITlbStall);
    EXPECT_EQ(result[7], StallReason::ITlbStall);
}

TEST(DecodeFetchStallReasonTest, ConsumedNormalSlotDoesNotReplay)
{
    const std::vector<StallReason> old_packet(8, StallReason::IcacheStall);
    std::vector<StallReason> result;
    decodeFetchStallReasons(result,
        old_packet, true, nullptr, 0, 0, 8);
    EXPECT_EQ(result, std::vector<StallReason>(8, StallReason::OtherFetchStall));
}

TEST(DecodeFetchStallReasonTest, PartialGroupDoesNotInventOccupiedLanes)
{
    const std::vector<StallReason> normal(8, StallReason::IcacheStall);
    const std::vector<StallReason> packet(8, StallReason::NoStall);
    std::vector<StallReason> result;
    decodeFetchStallReasons(result,
        normal, false, &packet, 4, 4, 8);
    for (unsigned i = 0; i < 8; ++i) {
        EXPECT_EQ(result[i], i < 4 ? StallReason::NoStall :
                                    StallReason::FetchFragStall);
    }
}

TEST(DecodeFetchStallReasonTest, PartialGroupShiftsItsOriginalTail)
{
    auto packet = std::vector<StallReason>(8, StallReason::ITlbStall);
    for (unsigned i = 0; i < 3; ++i) {
        packet[i] = StallReason::NoStall;
    }
    std::vector<StallReason> result;
    decodeFetchStallReasons(result,{}, false, &packet, 1, 2, 8);
    EXPECT_EQ(result[0], StallReason::NoStall);
    EXPECT_EQ(result[1], StallReason::NoStall);
    EXPECT_EQ(result[2], StallReason::ITlbStall);
    EXPECT_EQ(result[6], StallReason::ITlbStall);
    EXPECT_EQ(result[7], StallReason::FetchFragStall);
}

TEST(DecodeFetchStallReasonTest, EmptyStageForwardsOnlyActualStalls)
{
    std::vector<StallReason> normal{StallReason::NoStall, StallReason::BpStall};
    std::vector<StallReason> result;
    decodeFetchStallReasons(result,normal, false, nullptr, 0, 0, 4);
    EXPECT_EQ(result[0], StallReason::OtherFetchStall);
    EXPECT_EQ(result[1], StallReason::BpStall);
    EXPECT_EQ(result[2], StallReason::OtherFetchStall);
    EXPECT_EQ(result[3], StallReason::OtherFetchStall);
}

} // anonymous namespace
} // namespace gem5::o3
