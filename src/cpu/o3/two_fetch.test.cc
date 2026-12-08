// Copyright (c) 2026 Beijing Institute of Open Source Chip (BOSC)
// SPDX-License-Identifier: BSD-3-Clause

#include "cpu/o3/two_fetch.hh"
#include "gtest/gtest.h"

namespace gem5::o3::two_fetch
{

TEST(TwoFetch, EffectiveBoundaries)
{
    EXPECT_EQ(effectiveEnd(0x1100, 0x1140, true, 0x1108, 2), 0x110a);
    EXPECT_EQ(effectiveEnd(0x1100, 0x1140, true, 0x1108, 4), 0x110c);
    EXPECT_EQ(effectiveEnd(0x1100, 0x1140, false, 0, 0), 0x1140);
    EXPECT_FALSE(effectiveEnd(0x1100, 0x1140, true, 0x113e, 4));
    EXPECT_TRUE(controlAlreadyPassed(true, 0x1120, 0x1122));
    EXPECT_FALSE(controlAlreadyPassed(true, 0x1122, 0x1122));
    EXPECT_TRUE(skippedControl(true, 0x1102, 0x1100, 0x1104));
    EXPECT_FALSE(skippedControl(true, 0x1104, 0x1100, 0x1104));
}

TEST(TwoFetch, PairingConstraints)
{
    EXPECT_EQ(canPair(0x1100, 0x1108, 0x1188, 0x1188, 0x1190, 64), Reject::None);
    EXPECT_EQ(canPair(0x1188, 0x1190, 0x1100, 0x1100, 0x1108, 64), Reject::None);
    EXPECT_EQ(canPair(0x1100, 0x1128, 0x1104, 0x1104, 0x1128, 64), Reject::Size);
    EXPECT_EQ(canPair(0x1100, 0x1120, 0x1180, 0x1180, 0x11a0, 64), Reject::None);
    EXPECT_EQ(canPair(0x1100, 0x1120, 0x1180, 0x1180, 0x11a2, 64), Reject::Size);
    EXPECT_EQ(canPair(0xff0, 0xff8, 0x1000, 0x1000, 0x1008, 64), Reject::Page);
    EXPECT_EQ(canPair(0xfe0, 0xfe8, 0xff0, 0xff0, 0x1002, 64), Reject::CrossPage);
    EXPECT_EQ(canPair(0x1100, 0x1108, 0x1180, 0x1188, 0x1190, 64), Reject::Link);
}

}  // namespace gem5::o3::two_fetch
