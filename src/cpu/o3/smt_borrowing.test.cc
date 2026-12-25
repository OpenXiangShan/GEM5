// SPDX-License-Identifier: BSD-3-Clause

#include <gtest/gtest.h>

#include <limits>
#include <utility>

#include "cpu/o3/smt_borrowing.hh"

namespace gem5
{
namespace o3
{
namespace
{

constexpr auto emptySnapshot = [] { return std::pair{0U, 0U}; };

TEST(SmtBorrowing, PeerFloorsAndOccupancy)
{
    SmtBorrowing pool(8, 2, 1);
    unsigned entries[] = {11, 1, 9};
    auto used = [&](ThreadID tid) { return entries[tid]; };

    EXPECT_EQ(pool.limit(0, 3, 24, used), 7);
    EXPECT_EQ(saturatingSub(pool.limit(0, 3, 24, used), entries[0]), 0);
    pool.update(1, false, true, emptySnapshot);
    EXPECT_EQ(pool.limit(0, 3, 24, used), 13);
    EXPECT_EQ(pool.limit(1, 3, 24, used), 4);
    entries[1] = 6;
    EXPECT_EQ(pool.limit(0, 3, 24, used), 9);
    EXPECT_EQ(pool.limit(0, 3, 15, used), 0);
    EXPECT_EQ(pool.limit(0, 3, 14, used), 0);
}

TEST(SmtBorrowing, EdgeCapacities)
{
    SmtBorrowing pool(4, 6, 1);
    auto unused = [](ThreadID) { return 0U; };
    pool.update(1, false, true, emptySnapshot);
    EXPECT_EQ(pool.limit(0, 2, 8, unused), 4);
    EXPECT_EQ(pool.limit(0, 1, 8, unused), 8);
    EXPECT_EQ(pool.limit(1, 1, 8, unused), 0);
    EXPECT_EQ(pool.limit(0, 2, 0, unused), 0);
    EXPECT_EQ(pool.limit(0, 0, 8, unused), 0);
    EXPECT_EQ(saturatingSub(0, 1), 0);
    EXPECT_EQ(saturatingSub(1, 1), 0);
    EXPECT_EQ(saturatingSub(7, 4), 3);
    SmtBorrowing zero(0, 0, 1);
    EXPECT_EQ(zero.limit(0, 2, 1, unused), 1);
    const unsigned max = std::numeric_limits<unsigned>::max();
    EXPECT_EQ(zero.limit(0, 2, max, unused), max);
}

TEST(SmtBorrowing, ZeroHoldNeverSamples)
{
    SmtBorrowing pool(8, 2, 0);
    auto snapshot = [] {
        ADD_FAILURE() << "Unexpected transition";
        return emptySnapshot();
    };
    EXPECT_FALSE(pool.update(0, false, true, snapshot));
    EXPECT_FALSE(pool.update(0, false, false, snapshot));
    EXPECT_FALSE(pool.isDonor(0));
}

TEST(SmtBorrowing, TriggerRefreshAndRenameGate)
{
    SmtBorrowing pool(8, 2, 3);
    unsigned samples = 0;
    auto snapshot = [&] {
        ++samples;
        return std::pair{3U, 5U};
    };
    // ROB charges the outgoing state before the switch.
    auto cycle = [&](bool gated, bool stalled) {
        pool.tick(0);
        return pool.update(0, gated, stalled, snapshot);
    };
    auto enter = cycle(false, true);
    ASSERT_TRUE(enter);
    EXPECT_FALSE(enter->oldDonor);
    EXPECT_EQ(enter->duration, 1);
    EXPECT_EQ(enter->used, 3);
    EXPECT_EQ(enter->free, 5);
    EXPECT_FALSE(cycle(false, false));
    EXPECT_FALSE(cycle(false, true));
    EXPECT_FALSE(cycle(false, false));
    EXPECT_FALSE(cycle(false, false));
    auto exit = cycle(false, false);
    ASSERT_TRUE(exit);
    EXPECT_TRUE(exit->oldDonor);
    EXPECT_EQ(exit->duration, 5);
    EXPECT_EQ(samples, 2);
    EXPECT_TRUE(cycle(false, true));
    EXPECT_TRUE(cycle(true, true));
    EXPECT_FALSE(pool.isDonor(0));
    EXPECT_FALSE(cycle(false, false));
}

TEST(SmtBorrowing, OneCycleSimultaneousRecoveryInTidOrder)
{
    SmtBorrowing pool(8, 2, 1);
    auto used = [](ThreadID) { return 1U; };
    auto update = [&](ThreadID tid, bool stalled) {
        return pool.update(tid, false, stalled, [&] {
            EXPECT_EQ(pool.isDonor(tid), !stalled);
            const unsigned limit = pool.limit(tid, 2, 16, used);
            return std::pair{used(tid), saturatingSub(limit, used(tid))};
        });
    };

    auto a = update(0, true);
    auto b = update(1, true);
    ASSERT_TRUE(a && b);
    EXPECT_EQ(a->duration, 0);
    EXPECT_EQ(a->free, 7);
    EXPECT_EQ(b->free, 13);
    // LSQ charges the new state after both updates.
    pool.tick(0);
    pool.tick(1);
    a = update(0, false);
    b = update(1, false);
    ASSERT_TRUE(a && b);
    EXPECT_TRUE(a->oldDonor && b->oldDonor);
    EXPECT_EQ(a->duration, 1);
    EXPECT_EQ(b->duration, 1);
    EXPECT_EQ(a->free, 13);
    EXPECT_EQ(b->free, 7);
    EXPECT_EQ(pool.limit(0, 2, 16, used), 8);
    EXPECT_EQ(pool.limit(1, 2, 16, used), 8);
}

TEST(SmtBorrowing, IndependentResourcesAndTakeover)
{
    SmtBorrowing rob(8, 2, 4);
    SmtBorrowing lq(8, 2, 1);
    rob.update(0, false, true, emptySnapshot);
    EXPECT_FALSE(lq.isDonor(0));
    lq.update(0, false, true, emptySnapshot);
    rob.tick(0);
    lq.tick(0);
    rob.clearDonor(0);
    lq.reset(0);
    EXPECT_FALSE(rob.isDonor(0));
    EXPECT_FALSE(lq.isDonor(0));
    auto r = rob.update(0, false, true, emptySnapshot);
    auto l = lq.update(0, false, true, emptySnapshot);
    ASSERT_TRUE(r && l);
    EXPECT_EQ(r->duration, 1);
    EXPECT_EQ(l->duration, 0);
}

} // anonymous namespace
} // namespace o3
} // namespace gem5
