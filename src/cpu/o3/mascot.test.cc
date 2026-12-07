/* Copyright (c) 2026. All rights reserved. */
#include <gtest/gtest.h>

#include <set>

#include "cpu/o3/mascot_tables.hh"

namespace gem5::o3
{
namespace
{

using History = std::array<uint64_t, MascotTables::Banks>;

TEST(Mascot, OffBypassesLookupAndTraining)
{
    MascotTables off;
    const auto p = off.predict(0x1000, History{});
    EXPECT_FALSE(p.active);
    EXPECT_EQ(p.bank, -1);
    EXPECT_EQ(p.distance, 0);
    EXPECT_EQ(off.train(p, 3).allocatedBank, -1);
    EXPECT_EQ(off.tableBits(), 0);
}

TEST(Mascot, BaseMissAllocatesDependenceAndSaturatesConfidence)
{
    MascotTables tables(true);
    auto p = tables.predict(0x1000, History{});
    EXPECT_EQ(p.bank, -1);
    EXPECT_EQ(tables.train(p, 3).allocatedBank, 0);
    p = tables.predict(0x1000, History{});
    EXPECT_EQ(p.distance, 3);
    EXPECT_EQ(p.confidence, 6);
    for (int n = 0; n < 10; ++n)
        tables.train(p, 3);
    EXPECT_EQ(tables.predict(0x1000, History{}).confidence, 7);
}

TEST(Mascot, LearnsBothDependenceAndNondependenceContexts)
{
    MascotTables tables(true);
    History taken{}, notTaken{};
    taken.fill(1);
    tables.train(tables.predict(0x1000, taken), 2);
    auto wrong = tables.predict(0x1000, notTaken);
    EXPECT_EQ(wrong.distance, 2);
    EXPECT_EQ(tables.train(wrong, 0).allocatedBank, 1);
    auto independent = tables.predict(0x1000, notTaken);
    EXPECT_EQ(independent.bank, 1);
    EXPECT_EQ(independent.distance, 0);
    EXPECT_EQ(independent.confidence, 2);
    EXPECT_EQ(tables.predict(0x1000, taken).distance, 2);
    EXPECT_EQ(tables.train(independent, 4).allocatedBank, 2);
    EXPECT_EQ(tables.predict(0x1000, notTaken).distance, 4);
}

TEST(Mascot, WrongStoreAllocatesLongerHistory)
{
    MascotTables tables(true);
    tables.train(tables.predict(0x1000, History{}), 1);
    EXPECT_EQ(tables.train(tables.predict(0x1000, History{}), 7)
                  .allocatedBank, 1);
    EXPECT_EQ(tables.predict(0x1000, History{}).distance, 7);
}

std::vector<uint64_t>
collisions(MascotTables &tables)
{
    std::vector<uint64_t> pcs;
    std::set<unsigned> tags;
    for (uint64_t pc = 2; pcs.size() < 12; pc += 2) {
        const auto key = tables.predict(pc, History{}).keys[0];
        if (key.set == 0 && tags.insert(key.tag).second)
            pcs.push_back(pc);
    }
    return pcs;
}

TEST(Mascot, FourWaysRetainUsefulEntriesAndRetryLongerTables)
{
    MascotTables tables(true);
    const auto pcs = collisions(tables);
    for (unsigned n = 0; n < 8; ++n) {
        auto result = tables.train(tables.predict(pcs[n], History{}), 1);
        EXPECT_EQ(result.allocatedBank, n < 4 ? 0 : 1);
        EXPECT_FALSE(result.replacement);
        EXPECT_FALSE(result.aged);
    }
    auto result = tables.train(tables.predict(pcs[8], History{}), 2);
    EXPECT_EQ(result.allocatedBank, 2);
    EXPECT_TRUE(result.aged);
    EXPECT_EQ(tables.predict(pcs[0], History{}).confidence, 5);
    EXPECT_EQ(tables.predict(pcs[4], History{}).confidence, 6);
}

TEST(Mascot, EvictsOnlyZeroUsefulEntriesAndStillPredictsAtZero)
{
    MascotTables tables(true);
    const auto pcs = collisions(tables);
    for (unsigned n = 0; n < 8; ++n)
        tables.train(tables.predict(pcs[n], History{}), 1);
    // Both first tables are full. Repeated independent base misses age the
    // first set while allocations retry the longer tables.
    for (unsigned n = 0; n < 6; ++n) {
        auto p = tables.predict(pcs[8], History{});
        p.bank = -1; // Outstanding base predictions from before allocation.
        p.distance = 0;
        tables.train(p, n + 2);
    }
    const auto zero = tables.predict(pcs[0], History{});
    EXPECT_EQ(zero.confidence, 0);
    EXPECT_EQ(zero.distance, 1);
    auto result = tables.train(tables.predict(pcs[9], History{}), 1);
    EXPECT_EQ(result.allocatedBank, 0);
    EXPECT_TRUE(result.replacement);
    EXPECT_EQ(tables.predict(pcs[9], History{}).distance, 1);
    // A delayed provider update cannot corrupt the newly allocated tag.
    tables.train(zero, 1);
    EXPECT_EQ(tables.predict(pcs[9], History{}).confidence, 6);
}

TEST(Mascot, DuplicateOutstandingMissDoesNotAllocateDuplicateTag)
{
    MascotTables tables(true);
    const auto p = tables.predict(0x1000, History{});
    EXPECT_EQ(tables.train(p, 1).allocatedBank, 0);
    EXPECT_EQ(tables.train(p, 1).allocatedBank, -1);
    EXPECT_EQ(tables.predict(0x1000, History{}).bank, 0);
}

TEST(Mascot, RejectsUnrepresentableDistanceWithoutTrainingIndependence)
{
    MascotTables tables(true);
    auto p = tables.predict(0x1000, History{});
    EXPECT_EQ(tables.train(p, 128).allocatedBank, -1);
    EXPECT_EQ(tables.predict(0x1000, History{}).bank, -1);
    tables.train(p, 127);
    EXPECT_EQ(tables.predict(0x1000, History{}).distance, 127);
}

TEST(Mascot, MdpTableStateMatchesDeclaredSizes)
{
    EXPECT_EQ(MascotTables(true).tableBits(), 4096u * 27);
    EXPECT_EQ(MascotTables(true, true).tableBits(),
              1024u * 22 + 1536u * 23 + 768u * 24 + 128u * 25);
}

} // anonymous namespace
} // namespace gem5::o3
