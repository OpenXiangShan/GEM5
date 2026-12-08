// Copyright (c) 2026 Beijing Institute of Open Source Chip (BOSC)
// SPDX-License-Identifier: BSD-3-Clause

#include "gtest/gtest.h"
#include "mem/cache/icache_banks.hh"

namespace gem5
{

TEST(ICacheBanks, DataBankConflict)
{
    using icache_banks::bankMask;
    using icache_banks::conflict;
    EXPECT_EQ(bankMask(0x1106, 4, 64, 8), 0x03);
    EXPECT_EQ(bankMask(0x113e, 2, 64, 8), 0x80);
    EXPECT_EQ(bankMask(0x1140, 2, 64, 8), 0x01);
    EXPECT_TRUE(conflict(0x3, 0x2, 1, 1, 1, 2));
    EXPECT_FALSE(conflict(0x3, 0x4, 1, 1, 1, 2));
    EXPECT_FALSE(conflict(0x3, 0x2, 1, 2, 1, 2));
    EXPECT_FALSE(conflict(0x3, 0x2, 1, 1, 1, 1));
    EXPECT_TRUE(conflict(0x3, 0x2, 0, 0, 1, 2));
}

}  // namespace gem5
