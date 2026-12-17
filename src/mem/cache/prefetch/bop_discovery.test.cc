#include <gtest/gtest.h>

#include "mem/cache/prefetch/bop_discovery.hh"

using gem5::prefetch::BopDiscovery;
using gem5::prefetch::BopRegionHistory;
using gem5::prefetch::BopSourceCounts;
using gem5::prefetch::BopMajority;

TEST(BopMajority, CountOnlyUncancelledTags)
{
    BopMajority majority;
    majority.observe(0);
    majority.observe(1);
    majority.observe(0);
    majority.observe(0);
    EXPECT_EQ(majority.finish(2), 0);
    EXPECT_FALSE(majority.finish(1));
    majority.observe(9);
    majority.observe(9);
    majority.observe(std::nullopt);
    EXPECT_FALSE(majority.finish(2));
}

TEST(BopMajority, DoNotTurnMissingTagsIntoPCZero)
{
    BopMajority majority;
    majority.observe(std::nullopt);
    majority.observe(std::nullopt);
    majority.observe(std::nullopt);
    EXPECT_FALSE(majority.finish(1));
    majority.observe(5);
    majority.observe(5);
    EXPECT_EQ(majority.finish(1), 5);
}

TEST(BopSourceCounts, CancelAliasesAndRetainPCZero)
{
    BopSourceCounts sources;
    sources.observe(0);
    sources.observe(0);
    sources.observe(17);
    EXPECT_EQ(sources.support(0), 1);
    EXPECT_EQ(sources.support(17), 0);
    sources.observe(17);
    sources.observe(17);
    EXPECT_EQ(sources.support(0), 0);
    EXPECT_EQ(sources.support(17), 1);
}

TEST(BopSourceCounts, SaturateAndStartFreshEveryWindow)
{
    BopSourceCounts sources;
    for (unsigned i = 0; i < 512; ++i) {
        sources.observe(27);
    }
    EXPECT_EQ(sources.support(27), 255);
    sources.clear();
    EXPECT_EQ(sources.support(27), 0);
}

TEST(BopRegionHistory, MatchLatestSourceInRegionIncludingPCZero)
{
    BopRegionHistory history(10);
    EXPECT_FALSE(history.lookup(1023));
    history.insert(700, 42);
    history.insert(1024, 11);
    history.insert(2, 0);
    const auto hit = history.lookup(1023);
    ASSERT_TRUE(hit);
    EXPECT_EQ(hit->line, 2);
    EXPECT_EQ(hit->pc, 0);
    ASSERT_TRUE(history.lookup(1024));
    EXPECT_EQ(history.lookup(1024)->pc, 11);
}

TEST(BopRegionHistory, RejectTagConflictOnReplacement)
{
    BopRegionHistory history(6);
    history.insert(15, 42);
    history.insert(32 * 64 + 15, 13);
    EXPECT_FALSE(history.lookup(15));
    ASSERT_TRUE(history.lookup(32 * 64));
    EXPECT_EQ(history.lookup(32 * 64)->pc, 13);
}

TEST(BopDiscovery, AdjacentSignedDeltasAndPhaseReset)
{
    BopDiscovery learner(1, 33, 1024, {-256, 32, 36});
    for (unsigned i = 0; i < 30; ++i) {
        learner.observe(i, 10000 - i * 65, true);
    }
    auto vote = learner.finishPhase();
    EXPECT_EQ(vote.offset, -65);
    EXPECT_EQ(vote.count, 29);
    learner.observe(30, 8000, true);
    EXPECT_EQ(learner.finishPhase().count, 0);
}

TEST(BopDiscovery, ExcludeFixedOffsetsAndRejectOutOfRange)
{
    BopDiscovery learner(1, 33, 1024, {-256, 32, 36});
    learner.observe(0, 0, true);
    learner.observe(1, 36, true);
    learner.observe(2, 1061, true);
    learner.observe(3, 805, true);
    learner.observe(4, 800, true);
    learner.observe(5, 800, true);
    EXPECT_EQ(learner.finishPhase().count, 0);
    learner.observe(6, 1000, true);
    learner.observe(7, 1256, true);
    EXPECT_EQ(learner.finishPhase().offset, 256);
}

TEST(BopDiscovery, UseHitAnchorsButOnlyCountEligibleTargets)
{
    BopDiscovery learner(2, 1, 31, {1, -1, 2, -2});
    learner.observe(1, 0, false);
    learner.observe(2, 9, false);
    learner.observe(3, 21, true);
    learner.observe(4, 38, false);
    learner.observe(5, 42, true);
    auto vote = learner.finishPhase();
    EXPECT_EQ(vote.offset, 21);
    EXPECT_EQ(vote.count, 2);
}

TEST(BopDiscovery, SinglePortAndSaturation)
{
    BopDiscovery learner(1, 1, 31, {});
    for (unsigned i = 0; i < 400; ++i) {
        learner.observe(i, i * 7, true);
        learner.observe(i, i * 7 + 1, true);
    }
    auto vote = learner.finishPhase();
    EXPECT_EQ(vote.offset, 7);
    EXPECT_EQ(vote.count, 255);
}

TEST(BopDiscovery, CancelAliasesWithoutCountingFalseHits)
{
    // Encoded keys 2 (+1) and 35 (-17) fold to the same slot.
    BopDiscovery learner(1, 1, 31, {});
    learner.observe(0, 100, true);
    learner.observe(1, 101, true);
    learner.observe(2, 84, true);
    learner.observe(3, 67, true);
    learner.observe(4, 50, true);
    auto vote = learner.finishPhase();
    EXPECT_EQ(vote.offset, -17);
    EXPECT_EQ(vote.count, 2);
}

TEST(BopDiscovery, DelayedAnchorIsAlreadyAvailableOnFirstSample)
{
    BopDiscovery learner(1, 32, 1024, {-256, 32});
    learner.observe(1, 356, true, 100);
    learner.observe(2, 156, true, 412);
    learner.observe(3, 360, true, 104);
    const auto vote = learner.finishPhase();
    EXPECT_EQ(vote.offset, 256);
    EXPECT_EQ(vote.count, 2);
}

TEST(BopDiscovery, DoNotMergeVotesFromDifferentSourcePCs)
{
    BopDiscovery learner(1, 32, 1024, {-256});
    learner.observe(1, 356, true, 100, 7);
    learner.observe(2, 356, true, 100, 8);
    learner.observe(3, 356, true, 100, 8);
    learner.observe(4, 100, true, 356, 7);
    const auto vote = learner.finishPhase();
    EXPECT_EQ(vote.source, 8);
    EXPECT_EQ(vote.count, 2);
    EXPECT_EQ(vote.offset, 256);
    EXPECT_EQ(learner.finishPhase().count, 0);
}
