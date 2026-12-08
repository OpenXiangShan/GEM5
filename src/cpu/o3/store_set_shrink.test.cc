// SPDX-License-Identifier: BSD-3-Clause
#include <gtest/gtest.h>

#include "cpu/o3/store_set.hh"

namespace gem5::o3
{

TEST(StoreSetShrink, ScaledTablesEvictionIssueAndSquash)
{
    for (int ssit : {128, 256, 1024}) {
        for (int lfst : {16, 32}) {
            for (int slots : {1, 2, 4}) {
                for (bool hash : {false, true}) {
                    StoreSet p;
                    p.init(250000, 1048576, ssit, lfst, slots);
                    p.configure(true, hash);
                    p.violation(0x100, 0x100);
                    for (int i = 1; i <= slots; ++i)
                        p.insertStore(0x100, i, 0, Cycles(i));
                    auto producers = p.checkInst(0x100);
                    ASSERT_EQ(producers.size(), slots);
                    for (int i = 0; i < slots; ++i)
                        EXPECT_EQ(producers[i], i + 1);
                    p.insertStore(0x100, 100, 0, Cycles(100));
                    EXPECT_EQ(p.checkInst(0x100).size(), slots);
                    EXPECT_EQ(p.observations()->lfstOverwrites, 1);
                    p.squash(50, 0);
                    EXPECT_EQ(p.checkInst(0x100).size(), slots - 1);
                    for (int i = 1; i <= slots; ++i)
                        p.issued(0x100, i, true);
                    EXPECT_TRUE(p.checkInst(0x100).empty());
                    EXPECT_EQ(p.observations()->allocatedEntries, 1);
                }
            }
        }
    }
}

TEST(StoreSetShrink, FullFoldAndTwoChunkAliasBoundary)
{
    // Full fold aliases equal bits in chunks 0 and 2; two-chunk ignores 2.
    for (int ssit : {128, 256}) {
        const int width = std::log2(ssit);
        const Addr alias = 0x100 ^ (Addr(2) | (Addr(2) << (2 * width)));
        for (bool hash : {false, true}) {
            StoreSet p;
            p.init(250000, 1048576, ssit, 16, 2);
            p.configure(true, hash);
            p.violation(0x100, 0x100);
            p.insertStore(0x100, 42, 0, Cycles(1));
            EXPECT_EQ(p.checkInst(alias).empty(), hash);
            EXPECT_EQ(p.observations()->queryAliases, hash ? 0 : 1);
        }
    }
}

TEST(StoreSetShrink, ActualCycleClearAndLegacyPeriod)
{
    StoreSet p;
    p.init(1, 100, 128, 16, 1);
    p.violation(0x100, 0x100);
    p.insertStore(0x100, 42, 0, Cycles(1));
    p.insertLoad(0x104, 50, Cycles(100));
    EXPECT_EQ(p.checkInst(0x100), std::vector<InstSeqNum>({42}));
    p.insertLoad(0x104, 51, Cycles(101));
    EXPECT_TRUE(p.checkInst(0x100).empty());
    p.violation(0x100, 0x100);
    p.insertStore(0x100, 52, 0, Cycles(102));
    EXPECT_EQ(p.checkInst(0x100), std::vector<InstSeqNum>({52}));
}

TEST(StoreSetShrink, ObserverResetPreservesPredictorAndAliasTags)
{
    StoreSet p;
    p.init(250000, 1048576, 256, 16, 2);
    p.configure(true, false);
    p.violation(0x100, 0x100);
    p.insertStore(0x100, 42, 0, Cycles(1));
    p.checkInst(0x100);
    p.observations()->reset();
    EXPECT_EQ(p.observations()->queries, 0);
    EXPECT_EQ(p.observations()->validEntries, 1);
    EXPECT_EQ(p.checkInst(0x100), std::vector<InstSeqNum>({42}));
    EXPECT_EQ(p.observations()->queries, 1);
    EXPECT_EQ(p.observations()->queryAliases, 0);
    EXPECT_EQ(p.observations()->occupancy[1], 1);
}

TEST(StoreSetShrink, OffNativeDefaultsAndPassiveObserverEquivalence)
{
    StoreSet off, observed;
    off.init(250000, 1048576, 1024, 32, 4);
    observed.init(250000, 1048576, 1024, 32, 4);
    observed.configure(true, false);
    EXPECT_EQ(off.observations(), nullptr);
    for (unsigned i = 1; i <= 2000; ++i) {
        const Addr pc = 0x100 + (i % 101) * 2;
        off.violation(pc, pc ^ 0x80);
        observed.violation(pc, pc ^ 0x80);
        off.insertStore(pc, i, 0, Cycles(i));
        observed.insertStore(pc, i, 0, Cycles(i));
        EXPECT_EQ(off.checkInst(pc), observed.checkInst(pc));
        EXPECT_EQ(off.checkInstStrict(pc), observed.checkInstStrict(pc));
        if (i % 3 == 0) {
            off.issued(pc, i, true);
            observed.issued(pc, i, true);
        }
        if (i % 7 == 0) {
            off.squash(i - 3, 0);
            observed.squash(i - 3, 0);
        }
        if (i % 101 == 0) {
            off.clear();
            observed.clear();
        }
        EXPECT_EQ(off.checkInst(pc), observed.checkInst(pc));
    }
}

} // namespace gem5::o3
