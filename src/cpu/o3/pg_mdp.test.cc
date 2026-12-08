// SPDX-License-Identifier: BSD-3-Clause
#include <gtest/gtest.h>

#include "cpu/o3/pg_mdp.hh"
#include "cpu/o3/store_set.hh"

namespace gem5::o3
{

TEST(PGMDP, MinimumExecutionsAndFrozenROI)
{
    PGMDP profile(22, 100, 5);
    for (int i = 0; i < 100; ++i) {
        profile.recordLoad(0x100, 0x800, 8);
        if (i < 99)
            profile.recordLoad(0x104, 0x900, 8);
    }
    EXPECT_FALSE(profile.bypass(0x100));
    profile.freeze();
    EXPECT_TRUE(profile.bypass(0x100));
    EXPECT_FALSE(profile.bypass(0x104));
    EXPECT_EQ(profile.annotatedPCs(), 1);
    EXPECT_EQ(profile.annotatedLoads(), std::unordered_set<uint64_t>({0x100}));
    EXPECT_EQ(profile.profiledPCs(), 2);
    for (int i = 0; i < 1000; ++i) {
        profile.recordStore(0x800, 8);
        profile.recordLoad(0x100, 0x800, 8);
        profile.recordLoad(0x108, 0xa00, 8);
    }
    profile.freeze();
    EXPECT_TRUE(profile.bypass(0x100));
    EXPECT_FALSE(profile.bypass(0x108));
    EXPECT_EQ(profile.loadSamples(), 199);
    EXPECT_EQ(profile.annotatedLoads(), std::unordered_set<uint64_t>({0x100}));
}

TEST(PGMDP, FivePercentBoundaryAndByteOverlap)
{
    PGMDP profile(8, 100, 5);
    profile.recordStore(0x800, 8);
    for (int i = 0; i < 100; ++i) {
        profile.recordLoad(0x100, i < 5 ? 0x804 : 0x900, 4);
        profile.recordLoad(0x104, i < 6 ? 0x7fc : 0x900, 8);
    }
    profile.freeze();
    EXPECT_TRUE(profile.bypass(0x100));
    EXPECT_FALSE(profile.bypass(0x104));
    EXPECT_EQ(profile.nearLoadSamples(), 11);
}

TEST(PGMDP, StoreDistanceInclusiveBoundary)
{
    PGMDP profile(8, 1, 0);
    profile.recordStore(0x800, 8);
    for (int i = 0; i < 7; ++i)
        profile.recordStore(0x900 + i * 8, 8);
    profile.recordLoad(0x100, 0x800, 8);
    profile.recordStore(0xa00, 8);
    profile.recordLoad(0x104, 0x800, 8);
    profile.freeze();
    EXPECT_FALSE(profile.bypass(0x100));
    EXPECT_TRUE(profile.bypass(0x104));
}

TEST(PGMDP, RealStoreSetsRollbackSuppressionAndSmallTables)
{
    for (int entries : {128, 256, 1024}) {
        StoreSet predictor;
        predictor.init(250000, 1048576, entries, 32, 4);
        PGMDP profile(22, 1, 5);
        profile.recordLoad(0x100, 0x800, 8);
        // Before the freeze, native Store Sets training is preserved.
        EXPECT_TRUE(profile.train(predictor, 0x100, 0x100));
        predictor.insertStore(0x100, 10, 0, Cycles(1));
        EXPECT_EQ(predictor.checkInst(0x100).size(), 1);
        predictor.clear();
        profile.freeze();
        EXPECT_FALSE(profile.train(predictor, 0x100, 0x100));
        predictor.insertStore(0x100, 11, 0, Cycles(2));
        EXPECT_TRUE(predictor.checkInst(0x100).empty());
        // An unseen/unlabeled load still allocates both normal tables.
        EXPECT_TRUE(profile.train(predictor, 0x104, 0x104));
        predictor.insertStore(0x104, 12, 0, Cycles(3));
        EXPECT_EQ(predictor.checkInst(0x104).size(), 1);
    }
}

TEST(PGMDP, OffHasNoAnnotationsAndUsesNativeStoreSets)
{
    // Production OFF leaves the optional profile null and calls StoreSet
    // directly; no profile or statistics object exists.
    StoreSet predictor;
    predictor.init(250000, 1048576, 1024, 32, 4);
    predictor.violation(0x100, 0x100);
    predictor.insertStore(0x100, 42, 0, Cycles(1));
    EXPECT_EQ(predictor.checkInst(0x100), std::vector<InstSeqNum>({42}));
    predictor.issued(0x100, 42, true);
    EXPECT_TRUE(predictor.checkInst(0x100).empty());
}

TEST(PGMDP, FirstViolationRevokesAndRestoresRealStoreSets)
{
    StoreSet predictor;
    predictor.init(250000, 1048576, 1024, 32, 4);
    PGMDP profile(22, 1, 5, 1);
    profile.recordLoad(0x100, 0x800, 8);
    profile.freeze();
    EXPECT_TRUE(profile.bypass(0x100));
    profile.recordViolation(0x100);
    EXPECT_FALSE(profile.bypass(0x100));
    EXPECT_TRUE(profile.annotated(0x100));
    EXPECT_EQ(profile.revocationCount(), 1);
    EXPECT_TRUE(profile.train(predictor, 0x100, 0x100));
    predictor.insertStore(0x100, 42, 0, Cycles(1));
    EXPECT_EQ(predictor.checkInst(0x100), std::vector<InstSeqNum>({42}));
    predictor.clear();
    EXPECT_FALSE(profile.bypass(0x100));
    profile.recordViolation(0x100);
    EXPECT_EQ(profile.revocationCount(), 1);
}

TEST(PGMDP, RevocationCollisionIsConservativeAndThresholdIsExact)
{
    PGMDP profile(22, 1, 5, 1, 64, 2);
    // XOR-fold(0x100,6) == XOR-fold(0x141,6).
    profile.recordLoad(0x100, 0x800, 8);
    profile.recordLoad(0x141, 0x900, 8);
    profile.freeze();
    profile.recordViolation(0x100);
    EXPECT_TRUE(profile.bypass(0x100));
    profile.recordViolation(0x100);
    EXPECT_FALSE(profile.bypass(0x100));
    EXPECT_FALSE(profile.bypass(0x141));
    EXPECT_EQ(profile.annotatedPCs(), 2);
}

TEST(PGMDP, SSITValidOverridesHintAndAllowsTraining)
{
    StoreSet predictor;
    predictor.init(250000, 1048576, 1024, 32, 4);
    PGMDP profile(22, 1, 5, 2);
    profile.recordLoad(0x100, 0x800, 8);
    profile.freeze();
    EXPECT_TRUE(profile.bypass(0x100, predictor.hasEntry(0x100)));
    EXPECT_TRUE(profile.train(predictor, 0x100, 0x100));
    EXPECT_FALSE(profile.bypass(0x100, predictor.hasEntry(0x100)));
    predictor.insertStore(0x100, 42, 0, Cycles(1));
    EXPECT_EQ(predictor.checkInst(0x100), std::vector<InstSeqNum>({42}));
}

TEST(PGMDP, WarmupViolatorFilterDoesNotChangeWarmupPrediction)
{
    StoreSet predictor;
    predictor.init(250000, 1048576, 1024, 32, 4);
    PGMDP profile(22, 1, 5, 1, 1024, 1, true);
    profile.recordLoad(0x100, 0x800, 8);
    profile.recordLoad(0x104, 0x900, 8);
    profile.recordViolation(0x100);
    EXPECT_TRUE(profile.train(predictor, 0x100, 0x100));
    EXPECT_TRUE(predictor.hasEntry(0x100));
    profile.freeze();
    EXPECT_FALSE(profile.annotated(0x100));
    EXPECT_TRUE(profile.bypass(0x104));
    EXPECT_EQ(profile.warmupViolationCount(), 1);
}

TEST(PGMDP, ROIAuditCannotChangeFrozenLabels)
{
    PGMDP profile(22, 1, 5, 1, 1024, 1, false, true);
    profile.recordLoad(0x100, 0x800, 8);
    profile.freeze();
    profile.recordStore(0x800, 8);
    for (int i = 0; i < 1000; ++i)
        profile.recordLoad(0x100, 0x800, 8);
    profile.freeze();
    EXPECT_TRUE(profile.bypass(0x100));
    EXPECT_EQ(profile.loadSamples(), 1);
    EXPECT_EQ(profile.nearLoadSamples(), 0);
}

} // namespace gem5::o3
