/* Copyright (c) 2026. All rights reserved. */
#include <gtest/gtest.h>

#include "cpu/o3/ssbench_mdp_hybrid.hh"
#include "cpu/o3/ssbench_mdp_model.hh"

namespace gem5 { namespace o3 {
using Model = SSBenchMDPModel;
using Kind = Model::Kind;

TEST(SSBenchMDP, OffBypassesAllocationAndPrediction)
{
    Model m(Kind::Off);
    EXPECT_FALSE(m.enabled());
    EXPECT_FALSE(m.train(12, 24, true).allocated);
    EXPECT_FALSE(m.predict(12, 24));
    EXPECT_EQ(m.find(12, 24), nullptr);
}

TEST(SSBenchMDP, IntelByteIndexAliasAndStateMachine)
{
    Model m(Kind::Intel);
    EXPECT_EQ(m.setIndex(0x102), 258);
    EXPECT_EQ(m.setIndex(0x302), 258);
    EXPECT_NE(m.setIndex(0x100), m.setIndex(0x102));
    EXPECT_TRUE(m.train(0x102, 0, true).allocated);
    EXPECT_EQ(m.find(0x302)->counter, 15);
    EXPECT_TRUE(m.predict(0x302));
    m.train(0x302, 0, true);
    EXPECT_EQ(m.find(0x102)->counter, 15);
    for (int i = 0; i < 14; ++i) m.train(0x102, 0, false);
    EXPECT_TRUE(m.predict(0x102));
    m.train(0x102, 0, false);
    EXPECT_FALSE(m.predict(0x102));
    EXPECT_EQ(m.find(0x102)->counter, 0);
}

TEST(SSBenchMDP, ZenPhysicalStrideHashAndTag)
{
    for (unsigned bit = 0; bit < 12; ++bit)
        for (unsigned block = 0; block < 4; ++block)
            EXPECT_EQ(Model::zenHash(1ULL << (bit + 12 * block)), 1U << bit);
    EXPECT_EQ(Model::zenHash((1ULL << 6) | (1ULL << 18)), 0);
    Model m(Kind::Zen5);
    EXPECT_TRUE(m.physicalIP());
    EXPECT_EQ(m.setIndex(0x42), 2);
    EXPECT_EQ(m.loadTag(0x42), 4);
    m.train(0x42, 0, true);
    EXPECT_EQ(m.find(0x52), nullptr); // same set, different tag
    EXPECT_NE(m.find(0x42000), nullptr); // exact hash alias
}

TEST(SSBenchMDP, ZenDelayedActivationSaturationAndDecay)
{
    Model m(Kind::Zen5);
    const int counts[] = {14, 28, 42, 58, 60};
    for (int c : counts) {
        m.train(0x10, 0, true);
        EXPECT_EQ(m.find(0x10)->counter, c);
        EXPECT_EQ(m.predict(0x10), c > 28);
    }
    for (int i = 0; i < 32; ++i) m.train(0x10, 0, false);
    EXPECT_EQ(m.find(0x10)->counter, 28);
    EXPECT_FALSE(m.predict(0x10));
    m.train(0x10, 0, false); // upd0t=0, retain cold-start evidence
    EXPECT_EQ(m.find(0x10)->counter, 28);
}

TEST(SSBenchMDP, ZenNLRUPublishedFingerprints)
{
    const unsigned expected[4][4] = {
        {0, 1, 2, 3}, {1, 2, 3, 0}, {2, 0, 3, 1}, {3, 0, 1, 2}};
    for (unsigned i = 0; i < 4; ++i) {
        Model m(Kind::Zen5);
        // Insert x3,x2,x1,x0, then access xi as in Table I.
        for (int x = 3; x >= 0; --x) m.train(x * 16, 0, true);
        ASSERT_NE(m.find(i * 16), nullptr);
        m.predict(i * 16);
        for (unsigned j = 0; j < 4; ++j)
            EXPECT_EQ(3 - m.ranks(0)[j], expected[i][j]);
        m.train(64, 0, true);
        EXPECT_EQ(m.find(expected[i][3] * 16), nullptr);
    }
}

TEST(SSBenchMDP, ZenReplacementIsSetLocal)
{
    Model m(Kind::Zen5);
    for (unsigned i = 0; i < 4; ++i) m.train(i * 16, 0, true);
    m.train(1, 0, true);
    EXPECT_TRUE(m.train(64, 0, true).evicted);
    EXPECT_NE(m.find(1), nullptr);
    unsigned survivors = 0;
    for (unsigned i = 0; i < 4; ++i) survivors += m.find(i * 16) != nullptr;
    EXPECT_EQ(survivors, 3);
}

TEST(SSBenchMDP, AppleLoadHashStoreIdentityAndState)
{
    Model m(Kind::Apple);
    EXPECT_EQ(Model::appleHash((1ULL << 7) | (1ULL << 14)), 0);
    EXPECT_NE(Model::appleHash(1ULL << 13), 0); // bit13 is not XORed
    EXPECT_EQ(Model::appleHash(1ULL << 20), 0); // no high-PC hash input
    m.train(0x100, 0x200, true);
    EXPECT_TRUE(m.predict(0x100, 0x200));
    EXPECT_FALSE(m.predict(0x100, 0x204));
    EXPECT_EQ(m.producerPCs(0x100), std::vector<uint64_t>({0x200}));
    EXPECT_TRUE(m.producerPCs(0x104).empty());
    EXPECT_EQ(m.find(0x100, 0x200)->counter, 3);
    m.train(0x100, 0x200, true);
    EXPECT_EQ(m.find(0x100, 0x200)->counter, 4);
    for (int i = 0; i < 20; ++i) m.train(0x100, 0x200, true);
    EXPECT_EQ(m.find(0x100, 0x200)->counter, 7);
    for (int i = 0; i < 7; ++i) m.train(0x100, 0x200, false);
    EXPECT_FALSE(m.predict(0x100, 0x200));
}

TEST(SSBenchMDP, AppleLRUPreservesRecentlyUsedPair)
{
    Model m(Kind::Apple);
    for (unsigned i = 0; i < 65; ++i) m.train(i * 4, 0x200, true);
    ASSERT_TRUE(m.predict(0, 0x200));
    EXPECT_TRUE(m.train(65 * 4, 0x200, true).evicted);
    EXPECT_NE(m.find(0, 0x200), nullptr);
    EXPECT_EQ(m.find(4, 0x200), nullptr);
}

TEST(SSBenchMDP, XSExactPairDelayedActivationAndDecay)
{
    Model m(Kind::XS);
    m.train(0x100, 0x200, true);
    EXPECT_TRUE(m.predict(0x100, 0x200)); // 2 > 1: first violation captured
    m.train(0x100, 0x200, false);
    EXPECT_FALSE(m.predict(0x100, 0x200)); // decay immediately releases noise
    m.train(0x100, 0x200, true);
    EXPECT_EQ(m.find(0x100, 0x200)->counter, 3);
    EXPECT_TRUE(m.predict(0x100, 0x200));
    EXPECT_FALSE(m.predict(0x100, 0x204));
    EXPECT_FALSE(m.predict(0x100 + (1ULL << 32), 0x200));
    m.train(0x100, 0x204, true);
    EXPECT_TRUE(m.predict(0x100, 0x204));
    m.clear();
    EXPECT_FALSE(m.predict(0x100, 0x200));
}

TEST(SSBenchMDP, RiscvIndexRestoresAll512Slots)
{
    Model original(Kind::Intel), adapted(Kind::Intel, 0, -1, true, 1);
    std::vector<bool> raw(512), shifted(512);
    for (unsigned pc = 0; pc < 1024; pc += 2) {
        raw[original.setIndex(pc)] = true;
        shifted[adapted.setIndex(pc)] = true;
    }
    EXPECT_EQ(std::count(raw.begin(), raw.end(), true), 256);
    EXPECT_EQ(std::count(shifted.begin(), shifted.end(), true), 512);
}

TEST(SSBenchMDP, PairWaysLimitOneLoadEvenWith1024Entries)
{
    for (unsigned capacity : {256U, 1024U}) {
        Model m(Kind::XS, capacity);
        for (unsigned pc = 0; pc < 4; ++pc) m.train(0x100, pc, true);
        if (capacity == 1024) EXPECT_EQ(m.setIndex(0x100), 130);
        auto update = m.train(0x100, 4, true);
        EXPECT_TRUE(update.evicted);
        EXPECT_TRUE(update.activeVictim);
        EXPECT_TRUE(update.sameLoadVictim);
        EXPECT_EQ(m.producerPCs(0x100).size(), 4);
    }
}

TEST(SSBenchMDP, ReadyPairAllocationsCanDisplaceDelayedPair)
{
    Model m(Kind::XS);
    m.train(0x100, 0x200, true);
    for (unsigned pc = 0; pc < 4; ++pc) m.train(0x100, 0x300 + pc, true);
    EXPECT_EQ(m.find(0x100, 0x200), nullptr);
}

TEST(SSBenchMDP, ThresholdAndDecayAreSeparateAblations)
{
    Model normal(Kind::XS), low(Kind::XS, 0, 0), sticky(Kind::XS, 0, -1, false);
    for (Model *m : {&normal, &low, &sticky}) {
        m->train(0x100, 0x200, true);
        m->train(0x100, 0x200, false);
    }
    EXPECT_FALSE(normal.predict(0x100, 0x200));
    EXPECT_TRUE(low.predict(0x100, 0x200));
    EXPECT_TRUE(sticky.predict(0x100, 0x200));
}

TEST(SSBenchMDP, HybridRetainsFallbackForComplexLoad)
{
    SSBenchHybridTable t;
    EXPECT_EQ(t.find(0x100), nullptr);
    t.violation(0x100, 0x200, 8);
    ASSERT_TRUE(t.find(0x100)->usable());
    t.violation(0x100, 0x300, 2);
    EXPECT_TRUE(t.find(0x100)->complex);
    EXPECT_FALSE(t.find(0x100)->usable());
}

TEST(SSBenchMDP, HistorySeparatesStoreTargets)
{
    SSBenchHybridTable t(128);
    t.violation(0x100, 0x200, 8, 0x1234);
    t.violation(0x100, 0x300, 2, 0x5678);
    EXPECT_TRUE(t.find(0x100, 0x1234)->usable());
    EXPECT_TRUE(t.find(0x100, 0x5678)->usable());
    ASSERT_NE(t.find(0x100, 0x1234), nullptr);
    ASSERT_NE(t.find(0x100, 0x5678), nullptr);
    EXPECT_EQ(t.find(0x100, 0x1234)->store, 0x200);
    EXPECT_EQ(t.find(0x100, 0x5678)->store, 0x300);
    EXPECT_EQ(t.find(0x100, 0x9abc), nullptr);
}

TEST(SSBenchMDP, HybridConfidenceFallsBackAndCanRecover)
{
    SSBenchHybridTable t;
    t.violation(0x100, 0x200, 8);
    t.feedback(0x100, false);
    EXPECT_FALSE(t.find(0x100)->usable());
    t.feedback(0x100, true);
    EXPECT_TRUE(t.find(0x100)->usable());
    EXPECT_EQ(t.find(0x100)->distance, 8);
    t.violation(0x100, 0x200, 3);
    EXPECT_EQ(t.find(0x100)->distance, 8);
    EXPECT_EQ(t.find(0x100)->distance2, 3);
    t.clear();
    EXPECT_EQ(t.find(0x100), nullptr);
}

TEST(SSBenchMDP, HybridTracksTwoStoreDistancesAndFallsBackOnThird)
{
    SSBenchHybridTable t;
    t.violation(0x100, 0x200, 8);
    t.violation(0x100, 0x200, 16);
    ASSERT_EQ(t.find(0x100)->distanceCount, 2);
    EXPECT_EQ(t.find(0x100)->distance2, 16);
    t.violation(0x100, 0x200, 24);
    EXPECT_TRUE(t.find(0x100)->complex);
}

TEST(SSBenchMDP, StatelessPairSurvivesIndependentFeedback)
{
    SSBenchHybridTable t;
    t.violation(0x100, 0x200, 8);
    t.feedback(0x100, false, 0, false);
    EXPECT_TRUE(t.find(0x100)->usable());
}

TEST(SSBenchMDP, XSAssociativityDeterminesSameLoadPairCapacity)
{
    Model four(Kind::XS, 256);
    Model sixteen(Kind::XS, 256, -1, true, 0, 16);
    Model wide(Kind::XS, 1024, -1, true, 0, 64);
    for (uint64_t pc = 0; pc < 1U << 16; pc += 2) {
        EXPECT_LT(sixteen.setIndex(pc), 16U);
        EXPECT_LT(wide.setIndex(pc), 16U);
    }
    for (unsigned pc = 0; pc < 8; ++pc) {
        four.train(0x100, pc, true);
        sixteen.train(0x100, pc, true);
    }
    EXPECT_EQ(four.producerPCs(0x100).size(), 4);
    EXPECT_EQ(sixteen.producerPCs(0x100).size(), 8);
}

} } // namespace gem5::o3
