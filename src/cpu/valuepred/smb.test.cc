/* Copyright (c) 2026. All rights reserved. */
#include <gtest/gtest.h>

#include <set>

#include "cpu/valuepred/smb_tables.hh"
#include "cpu/valuepred/smb_value.hh"

namespace gem5::valuepred
{
namespace
{

using History = std::array<uint64_t, SmbTables::Banks>;

TEST(SMB, OffBypassesLookupAndTraining)
{
    SmbTables off;
    const auto p = off.predict(0x1000, History{});
    EXPECT_FALSE(p.active);
    EXPECT_EQ(p.bank, -1);
    EXPECT_EQ(p.distance, 0);
    EXPECT_EQ(off.train(p, 3, true).allocatedBank, -1);
    EXPECT_EQ(off.tableBits(), 0);
}

TEST(SMB, BaseMissAllocatesDependenceAndSaturatesConfidence)
{
    SmbTables tables(true);
    auto p = tables.predict(0x1000, History{});
    EXPECT_EQ(p.bank, -1);
    EXPECT_EQ(tables.train(p, 3, true).allocatedBank, 0);
    p = tables.predict(0x1000, History{});
    EXPECT_EQ(p.distance, 3);
    EXPECT_EQ(p.confidence, 6);
    for (int n = 0; n < 10; ++n)
        tables.train(p, 3, true);
    EXPECT_EQ(tables.predict(0x1000, History{}).confidence, 7);
}

TEST(SMB, LearnsBothDependenceAndNondependenceContexts)
{
    SmbTables tables(true);
    History taken{}, notTaken{};
    taken.fill(1);
    tables.train(tables.predict(0x1000, taken), 2, true);
    auto wrong = tables.predict(0x1000, notTaken);
    EXPECT_EQ(wrong.distance, 2);
    EXPECT_EQ(tables.train(wrong, 0, true).allocatedBank, 1);
    auto independent = tables.predict(0x1000, notTaken);
    EXPECT_EQ(independent.bank, 1);
    EXPECT_EQ(independent.distance, 0);
    EXPECT_EQ(independent.confidence, 2);
    EXPECT_EQ(tables.predict(0x1000, taken).distance, 2);
    EXPECT_EQ(tables.train(independent, 4, true).allocatedBank, 2);
    EXPECT_EQ(tables.predict(0x1000, notTaken).distance, 4);
}

TEST(SMB, WrongStoreAllocatesLongerHistory)
{
    SmbTables tables(true);
    tables.train(tables.predict(0x1000, History{}), 1, true);
    EXPECT_EQ(tables.train(tables.predict(0x1000, History{}), 7, true)
                  .allocatedBank, 1);
    EXPECT_EQ(tables.predict(0x1000, History{}).distance, 7);
}

std::vector<uint64_t>
collisions(SmbTables &tables)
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

TEST(SMB, FourWaysRetainUsefulEntriesAndRetryLongerTables)
{
    SmbTables tables(true);
    const auto pcs = collisions(tables);
    for (unsigned n = 0; n < 8; ++n) {
        auto result = tables.train(tables.predict(pcs[n], History{}), 1, true);
        EXPECT_EQ(result.allocatedBank, n < 4 ? 0 : 1);
        EXPECT_FALSE(result.replacement);
        EXPECT_FALSE(result.aged);
    }
    auto result = tables.train(tables.predict(pcs[8], History{}), 2, true);
    EXPECT_EQ(result.allocatedBank, 2);
    EXPECT_TRUE(result.aged);
    EXPECT_EQ(tables.predict(pcs[0], History{}).confidence, 5);
    EXPECT_EQ(tables.predict(pcs[4], History{}).confidence, 6);
}

TEST(SMB, EvictsOnlyZeroUsefulEntriesAndStillPredictsAtZero)
{
    SmbTables tables(true);
    const auto pcs = collisions(tables);
    for (unsigned n = 0; n < 8; ++n)
        tables.train(tables.predict(pcs[n], History{}), 1, true);
    // Both first tables are full. Repeated independent base misses age the
    // first set while allocations retry the longer tables.
    for (unsigned n = 0; n < 6; ++n) {
        auto p = tables.predict(pcs[8], History{});
        p.bank = -1; // Outstanding base predictions from before allocation.
        p.distance = 0;
        tables.train(p, n + 2, true);
    }
    const auto zero = tables.predict(pcs[0], History{});
    EXPECT_EQ(zero.confidence, 0);
    EXPECT_EQ(zero.distance, 1);
    auto result = tables.train(tables.predict(pcs[9], History{}), 1, true);
    EXPECT_EQ(result.allocatedBank, 0);
    EXPECT_TRUE(result.replacement);
    EXPECT_EQ(tables.predict(pcs[9], History{}).distance, 1);
    // A delayed provider update cannot corrupt the newly allocated tag.
    tables.train(zero, 1, true);
    EXPECT_EQ(tables.predict(pcs[9], History{}).confidence, 6);
}

TEST(SMB, DuplicateOutstandingMissDoesNotAllocateDuplicateTag)
{
    SmbTables tables(true);
    const auto p = tables.predict(0x1000, History{});
    EXPECT_EQ(tables.train(p, 1, true).allocatedBank, 0);
    EXPECT_EQ(tables.train(p, 1, true).allocatedBank, -1);
    EXPECT_EQ(tables.predict(0x1000, History{}).bank, 0);
}

TEST(SMB, RejectsUnrepresentableDistanceWithoutTrainingIndependence)
{
    SmbTables tables(true);
    auto p = tables.predict(0x1000, History{});
    EXPECT_EQ(tables.train(p, 128, true).allocatedBank, -1);
    EXPECT_EQ(tables.predict(0x1000, History{}).bank, -1);
    tables.train(p, 127, true);
    EXPECT_EQ(tables.predict(0x1000, History{}).distance, 127);
}

TEST(SMB, TableStateMatchesDeclaredSizes)
{
    EXPECT_EQ(SmbTables(true).tableBits(), 4096u * 29);
}


TEST(SMB, RequiresSaturatedUsefulnessAndBypassCounters)
{
    SmbTables tables(true);
    auto p = tables.predict(0x1000, History{});
    tables.train(p, 2, true);
    p = tables.predict(0x1000, History{});
    EXPECT_EQ(p.bypass, 1);
    EXPECT_FALSE(p.canBypass());
    tables.train(p, 2, true);
    p = tables.predict(0x1000, History{});
    EXPECT_EQ(p.confidence, 7);
    EXPECT_EQ(p.bypass, 2);
    EXPECT_FALSE(p.canBypass());
    tables.train(p, 2, true);
    p = tables.predict(0x1000, History{});
    EXPECT_TRUE(p.canBypass());
    tables.train(p, 2, false); // Partial overlap is dependent but not bypassable.
    EXPECT_EQ(tables.predict(0x1000, History{}).bypass, 0);
    EXPECT_FALSE(tables.predict(0x1000, History{}).canBypass());
}

TEST(SMB, FalseBypassResetsConfidenceAndAllocatesNondependence)
{
    SmbTables tables(true);
    for (int n = 0; n < 5; ++n)
        tables.train(tables.predict(0x1000, History{}), 1, true);
    const auto p = tables.predict(0x1000, History{});
    ASSERT_TRUE(p.canBypass());
    EXPECT_EQ(tables.train(p, 0, false).allocatedBank, 1);
    const auto independent = tables.predict(0x1000, History{});
    EXPECT_EQ(independent.distance, 0);
    EXPECT_FALSE(independent.canBypass());
}

TEST(SMB, ScalarSignZeroExtensionAndFloatingNanBoxing)
{
    EXPECT_EQ(smbValue(0x80, 1, false, false), 0xffffffffffffff80ULL);
    EXPECT_EQ(smbValue(0x80, 1, true, false), 0x80);
    EXPECT_EQ(smbValue(0x8000, 2, false, false), 0xffffffffffff8000ULL);
    EXPECT_EQ(smbValue(0xffff8000, 2, true, false), 0x8000);
    EXPECT_EQ(smbValue(0x80000000, 4, false, false), 0xffffffff80000000ULL);
    EXPECT_EQ(smbValue(0x80000000, 4, true, false), 0x80000000);
    EXPECT_EQ(smbValue(0x3f800000, 4, false, true), 0xffffffff3f800000ULL);
    EXPECT_EQ(smbValue(0x123456789abcdef0, 8, false, true), 0x123456789abcdef0ULL);
}

TEST(SMB, VerifiesAddressSizeAlignmentAndNormalMemory)
{
    EXPECT_TRUE(smbAddressValid(0x1000, 4, 0x1000, 8, true, true));
    EXPECT_FALSE(smbAddressValid(0x1004, 4, 0x1000, 8, true, true));
    EXPECT_FALSE(smbAddressValid(0x1000, 8, 0x1000, 4, true, true));
    EXPECT_FALSE(smbAddressValid(0x1001, 4, 0x1001, 8, true, true));
    EXPECT_FALSE(smbAddressValid(0x1ffc, 4, 0x1ffc, 8, true, true));
    EXPECT_FALSE(smbAddressValid(0x1000, 4, 0x1000, 8, false, true));
    EXPECT_FALSE(smbAddressValid(0x1000, 4, 0x1000, 8, true, false));
}

TEST(SMB, RecoveryPolicyCoversValueAddressFaultAndOff)
{
    EXPECT_FALSE(smbNeedsRecovery(true, true, true, 42, 42));
    EXPECT_TRUE(smbNeedsRecovery(true, true, true, 42, 43));
    EXPECT_TRUE(smbNeedsRecovery(true, true, false, 42, 42));
    EXPECT_FALSE(smbNeedsRecovery(false, true, false, 42, 43));
    EXPECT_FALSE(smbNeedsRecovery(true, false, false, 42, 43));
}


TEST(SMB, StrictCounterRequiresThirtyOneConsistentBypassOpportunities)
{
    SmbTables tables(true, 5);
    for (unsigned n = 0; n < 30; ++n)
        tables.train(tables.predict(0x1000, History{}), 1, true);
    auto p = tables.predict(0x1000, History{});
    EXPECT_EQ(p.bypass, 30);
    EXPECT_FALSE(p.canBypass());
    tables.train(p, 1, true);
    p = tables.predict(0x1000, History{});
    EXPECT_EQ(p.bypass, 31);
    EXPECT_TRUE(p.canBypass());
    tables.train(p, 1, false);
    EXPECT_EQ(tables.predict(0x1000, History{}).bypass, 0);
    EXPECT_FALSE(tables.predict(0x1000, History{}).canBypass());
    EXPECT_EQ(tables.tableBits(), 4096u * 32);
}

TEST(SMB, RegisterSourceNeverReadsACommittedOrUnreadyProducer)
{
    EXPECT_EQ(smbDataPath(false, true, false, true, true), SmbDataPath::Register);
    EXPECT_EQ(smbDataPath(false, true, true, true, true), SmbDataPath::None);
    EXPECT_EQ(smbDataPath(false, true, false, true, false), SmbDataPath::None);
    EXPECT_EQ(smbDataPath(false, true, false, false, true), SmbDataPath::None);
    EXPECT_EQ(smbDataPath(false, false, false, true, true), SmbDataPath::None);
    // Saved store bytes remain valid after its source physical register is freed.
    EXPECT_EQ(smbDataPath(true, true, true, false, false), SmbDataPath::Queue);
    EXPECT_EQ(smbDataPath(true, true, false, true, true), SmbDataPath::Queue);
    EXPECT_EQ(smbDataPath(true, false, true, false, false), SmbDataPath::Queue);
}

} // anonymous namespace
} // namespace gem5::valuepred
