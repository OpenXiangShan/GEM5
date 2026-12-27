#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <set>

#include "mem/cache/prefetch/l2_hint_policy.hh"

namespace
{

using gem5::prefetch::L2HintPolicy;

using Mode = L2HintPolicy::Mode;
using Source = L2HintPolicy::Source;
using Outcome = L2HintPolicy::Outcome;

void
closeWindow(L2HintPolicy &policy, Source source, uint64_t cycle,
            unsigned timely = 0, unsigned unused = 0,
            unsigned duplicate = 0, unsigned pressure = 0)
{
    for (unsigned i = 0; i < timely; ++i)
        policy.recordOutcome(source, Outcome::Timely, cycle);
    for (unsigned i = 0; i < unused; ++i)
        policy.recordOutcome(source, Outcome::Unused, cycle);
    for (unsigned i = 0; i < duplicate; ++i)
        policy.recordOutcome(source, Outcome::Duplicate, cycle);
    for (unsigned i = 0; i < pressure; ++i)
        policy.recordOutcome(source, Outcome::Pressure, cycle);
    for (unsigned i = 0; i < L2HintPolicy::WindowEvents; ++i)
        policy.recordTrainingEvent(cycle);
    policy.snapshot(source, cycle + 1);
}

void
downgradeTo(L2HintPolicy &policy, Source source, unsigned target,
            uint64_t &cycle)
{
    while (policy.currentTier(source) > target) {
        closeWindow(policy, source, cycle, 0, 0, 256, 0);
        ++cycle;
    }
}

TEST(L2HintPolicy, ModeIsStaticAndSourceIndependent)
{
    L2HintPolicy policy({Mode::B, Mode::C, 4, 4});

    EXPECT_EQ(policy.mode(Source::LLDPScan), Mode::B);
    EXPECT_EQ(policy.mode(Source::TPL2), Mode::C);
    EXPECT_TRUE(policy.controlled(Source::LLDPScan));
    EXPECT_TRUE(policy.controlled(Source::TPL2));
    EXPECT_TRUE(policy.learns(Source::LLDPScan));
    EXPECT_TRUE(policy.learns(Source::TPL2));
    EXPECT_TRUE(policy.anyLearner());
    EXPECT_EQ(policy.currentTier(Source::LLDPScan), 3u);
    EXPECT_EQ(policy.returnedTier(Source::TPL2, 0), 3u);

    L2HintPolicy allA({Mode::A, Mode::A, 0, 4});
    EXPECT_FALSE(allA.controlled(Source::LLDPScan));
    EXPECT_FALSE(allA.controlled(Source::TPL2));
    EXPECT_FALSE(allA.anyLearner());
    EXPECT_EQ(allA.admitToLink(Source::LLDPScan, 1),
              L2HintPolicy::LinkAdmission::Bypassed);

    L2HintPolicy allA4({Mode::A, Mode::A, 4, 4});
    EXPECT_EQ(allA4.admitToLink(Source::LLDPScan, 1),
              L2HintPolicy::LinkAdmission::Accepted);
    EXPECT_EQ(allA4.admitToLink(Source::TPL2, 1),
              L2HintPolicy::LinkAdmission::ArbitrationLost);
    EXPECT_EQ(allA4.snapshot(Source::LLDPScan, 1).pendingLinks, 1u);

    L2HintPolicy allD({Mode::D, Mode::D, 4, 4});
    EXPECT_TRUE(allD.controlled(Source::LLDPScan));
    EXPECT_FALSE(allD.learns(Source::LLDPScan));
    EXPECT_FALSE(allD.anyLearner());
}

TEST(L2HintPolicy, LinkAllowsOneItemPerCycleAndIsBoundedByLatency)
{
    L2HintPolicy policy({Mode::B, Mode::B, 4, 4});

    for (uint64_t cycle = 0; cycle < 100; ++cycle) {
        EXPECT_EQ(policy.admitToLink(Source::LLDPScan, cycle),
                  L2HintPolicy::LinkAdmission::Accepted);
        if ((cycle % 7) == 0) {
            EXPECT_EQ(policy.admitToLink(Source::TPL2, cycle),
                      L2HintPolicy::LinkAdmission::ArbitrationLost);
        }
    }
    // Four entries are in flight after cycle 99; the cycle-96 entry retires
    // before any cycle-100 admission is checked.
    EXPECT_EQ(policy.snapshot(Source::LLDPScan, 99).pendingLinks, 4u);
    EXPECT_EQ(policy.snapshot(Source::LLDPScan, 100).pendingLinks, 3u);
    EXPECT_EQ(policy.admitToLink(Source::TPL2, 100),
              L2HintPolicy::LinkAdmission::Accepted);
    EXPECT_EQ(policy.snapshot(Source::LLDPScan, 100).pendingLinks, 4u);

    L2HintPolicy bypass({Mode::B, Mode::B, 0, 4});
    EXPECT_EQ(bypass.admitToLink(Source::LLDPScan, 0),
              L2HintPolicy::LinkAdmission::Bypassed);

    L2HintPolicy clamped({Mode::B, Mode::B, 9, 4});
    EXPECT_EQ(clamped.linkCycles(), L2HintPolicy::MaxLinkCycles);
}

TEST(L2HintPolicy, FourBanksAllowOneAccessPerBankPerCycle)
{
    L2HintPolicy policy({Mode::D, Mode::D, 0, 4});

    EXPECT_EQ(policy.admitToBank(Source::LLDPScan, 0, 20),
              L2HintPolicy::BankAdmission::Accepted);
    EXPECT_EQ(policy.admitToBank(Source::TPL2, 0, 20),
              L2HintPolicy::BankAdmission::ArbitrationLost);
    EXPECT_EQ(policy.admitToBank(Source::TPL2, 1, 20),
              L2HintPolicy::BankAdmission::Accepted);
    EXPECT_EQ(policy.admitToBank(Source::LLDPScan, 0, 21),
              L2HintPolicy::BankAdmission::Accepted);
    EXPECT_EQ(policy.admitToBank(Source::LLDPScan, 4, 22),
              L2HintPolicy::BankAdmission::ArbitrationLost);
}

TEST(L2HintPolicy, SevenEighthsDuplicatePressureIsRequiredToDowngrade)
{
    L2HintPolicy safe({Mode::B, Mode::B, 0, 4});
    closeWindow(safe, Source::LLDPScan, 0, 33, 0, 223, 0);
    closeWindow(safe, Source::LLDPScan, 2, 33, 0, 223, 0);
    EXPECT_EQ(safe.currentTier(Source::LLDPScan), 3u);

    L2HintPolicy pressured({Mode::B, Mode::B, 0, 4});
    closeWindow(pressured, Source::LLDPScan, 0, 32, 0, 224, 0);
    EXPECT_EQ(pressured.currentTier(Source::LLDPScan), 3u);
    closeWindow(pressured, Source::LLDPScan, 2, 32, 0, 224, 0);
    EXPECT_EQ(pressured.currentTier(Source::LLDPScan), 2u);
    EXPECT_EQ(pressured.snapshot(Source::LLDPScan, 4).tierDowns, 1u);
}

TEST(L2HintPolicy, TimelyBelowOneEighthIsQualityBad)
{
    L2HintPolicy boundary({Mode::B, Mode::B, 0, 4});
    closeWindow(boundary, Source::LLDPScan, 0, 4, 28, 0, 0);
    closeWindow(boundary, Source::LLDPScan, 2, 4, 28, 0, 0);
    EXPECT_EQ(boundary.currentTier(Source::LLDPScan), 3u);

    L2HintPolicy poor({Mode::B, Mode::B, 0, 4});
    closeWindow(poor, Source::LLDPScan, 0, 3, 29, 0, 0);
    EXPECT_EQ(poor.currentTier(Source::LLDPScan), 3u);
    closeWindow(poor, Source::LLDPScan, 2, 3, 29, 0, 0);
    EXPECT_EQ(poor.currentTier(Source::LLDPScan), 2u);
}

TEST(L2HintPolicy, SparseEvidenceCarriesAcrossWindows)
{
    L2HintPolicy policy({Mode::B, Mode::B, 0, 4});
    closeWindow(policy, Source::LLDPScan, 0, 0, 8, 0, 0);
    auto first = policy.snapshot(Source::LLDPScan, 2);
    EXPECT_EQ(first.tier, 3u);
    EXPECT_EQ(first.windowUnused, 8u);
    EXPECT_EQ(first.insufficientWindows, 1u);

    closeWindow(policy, Source::LLDPScan, 2, 0, 8, 0, 0);
    auto second = policy.snapshot(Source::LLDPScan, 4);
    EXPECT_EQ(second.tier, 3u);
    EXPECT_EQ(second.badStreak, 1u);
    EXPECT_EQ(second.windowUnused, 0u);

    closeWindow(policy, Source::LLDPScan, 4, 0, 16, 0, 0);
    EXPECT_EQ(policy.currentTier(Source::LLDPScan), 2u);
}

TEST(L2HintPolicy, LowTierProbesUpAfterThirtyTwoSparseWindows)
{
    L2HintPolicy policy({Mode::B, Mode::B, 0, 4});
    uint64_t cycle = 0;
    downgradeTo(policy, Source::LLDPScan, 0, cycle);
    ASSERT_EQ(policy.currentTier(Source::LLDPScan), 0u);

    for (unsigned i = 0; i + 1 < L2HintPolicy::NoSampleRecoveryWindows; ++i) {
        for (unsigned event = 0; event < L2HintPolicy::WindowEvents; ++event)
            policy.recordTrainingEvent(cycle);
        policy.snapshot(Source::LLDPScan, cycle + 1);
        ++cycle;
    }
    auto before = policy.snapshot(Source::LLDPScan, cycle);
    EXPECT_EQ(before.tier, 0u);
    EXPECT_EQ(before.noSampleWindows,
              L2HintPolicy::NoSampleRecoveryWindows - 1);

    for (unsigned event = 0; event < L2HintPolicy::WindowEvents; ++event)
        policy.recordTrainingEvent(cycle);
    policy.snapshot(Source::LLDPScan, cycle + 1);
    auto result = policy.snapshot(Source::LLDPScan, cycle + 1);
    EXPECT_EQ(result.tier, 1u);
    EXPECT_EQ(result.tierProbeUps, 1u);
}

TEST(L2HintPolicy, BadWindowsKeepLowestTierWithoutAutoProbe)
{
    L2HintPolicy policy({Mode::B, Mode::B, 0, 4});
    uint64_t cycle = 0;
    downgradeTo(policy, Source::LLDPScan, 0, cycle);

    for (unsigned i = 0; i < 40; ++i) {
        closeWindow(policy, Source::LLDPScan, cycle, 0, 0, 256, 0);
        cycle += 2;
    }
    auto result = policy.snapshot(Source::LLDPScan, cycle);
    EXPECT_EQ(result.tier, 0u);
    EXPECT_EQ(result.tierProbeUps, 0u);
    EXPECT_EQ(result.noSampleWindows, 0u);
}

TEST(L2HintPolicy, BadWindowAtLowestTierRestartsNoSampleKeepalive)
{
    L2HintPolicy policy({Mode::B, Mode::B, 0, 4});
    uint64_t cycle = 0;
    downgradeTo(policy, Source::LLDPScan, 0, cycle);

    for (unsigned i = 0; i + 1 < L2HintPolicy::NoSampleRecoveryWindows; ++i) {
        for (unsigned event = 0; event < L2HintPolicy::WindowEvents; ++event)
            policy.recordTrainingEvent(cycle);
        policy.snapshot(Source::LLDPScan, cycle + 1);
        ++cycle;
    }
    EXPECT_EQ(policy.snapshot(Source::LLDPScan, cycle).noSampleWindows,
              L2HintPolicy::NoSampleRecoveryWindows - 1);

    closeWindow(policy, Source::LLDPScan, cycle, 0, 0, 256, 0);
    cycle += 2;
    auto bad = policy.snapshot(Source::LLDPScan, cycle);
    EXPECT_EQ(bad.tier, 0u);
    EXPECT_EQ(bad.noSampleWindows, 0u);
    EXPECT_EQ(bad.tierProbeUps, 0u);

    for (unsigned i = 0; i + 1 < L2HintPolicy::NoSampleRecoveryWindows; ++i) {
        for (unsigned event = 0; event < L2HintPolicy::WindowEvents; ++event)
            policy.recordTrainingEvent(cycle);
        policy.snapshot(Source::LLDPScan, cycle + 1);
        ++cycle;
    }
    EXPECT_EQ(policy.snapshot(Source::LLDPScan, cycle).tier, 0u);
    EXPECT_EQ(policy.snapshot(Source::LLDPScan, cycle).tierProbeUps, 0u);
}

TEST(L2HintPolicy, GoodWindowAtLowestTierUpsNormally)
{
    L2HintPolicy policy({Mode::B, Mode::B, 0, 4});
    uint64_t cycle = 0;
    downgradeTo(policy, Source::LLDPScan, 0, cycle);

    closeWindow(policy, Source::LLDPScan, cycle, 16, 0, 0, 0);
    auto result = policy.snapshot(Source::LLDPScan, cycle + 2);
    EXPECT_EQ(result.tier, 1u);
    EXPECT_EQ(result.tierUps, 1u);
    EXPECT_EQ(result.tierProbeUps, 0u);
}

TEST(L2HintPolicy, BSamplesExactlyOncePerBlockAndCoversEveryPhase)
{
    for (Source source : {Source::LLDPScan, Source::TPL2}) {
        for (unsigned target : {2u, 1u, 0u}) {
            L2HintPolicy policy({Mode::B, Mode::B, 0, 4});
            uint64_t cycle = 0;
            downgradeTo(policy, source, target, cycle);

            const unsigned block = target == 0 ? 32u :
                (target == 1 ? 4u : 2u);
            constexpr unsigned Blocks = 64;
            std::array<unsigned, 32> offsets{};
            for (unsigned b = 0; b < Blocks; ++b) {
                unsigned admitted = 0;
                unsigned offset = 0;
                for (unsigned pos = 0; pos < block; ++pos) {
                    const bool allow = policy.policyAdmit(source, cycle++);
                    if (allow) {
                        ++admitted;
                        offset = pos;
                    }
                }
                EXPECT_EQ(admitted, 1u);
                ++offsets[offset];
            }
            for (unsigned pos = 0; pos < block; ++pos)
                EXPECT_EQ(offsets[pos], Blocks / block);

            auto result = policy.snapshot(source, cycle);
            EXPECT_EQ(result.candidatesAtTier[target],
                      uint64_t(Blocks) * block);
            EXPECT_EQ(result.windowsAtTier[target], 0u);
        }
    }

    L2HintPolicy policy({Mode::B, Mode::B, 0, 4});
    uint64_t cycle = 0;
    downgradeTo(policy, Source::LLDPScan, 0, cycle);

    std::array<unsigned, 32> admittedByMod32{};
    unsigned admitted = 0;
    constexpr unsigned candidates = 3200;
    for (unsigned i = 0; i < candidates; ++i) {
        if (policy.policyAdmit(Source::LLDPScan, cycle++)) {
            ++admitted;
            ++admittedByMod32[i & 31u];
        }
    }
    EXPECT_EQ(admitted, candidates / 32);
    for (unsigned residue = 0; residue < 32; ++residue)
        EXPECT_GT(admittedByMod32[residue], 0u);

    L2HintPolicy half({Mode::B, Mode::B, 0, 4});
    cycle = 0;
    downgradeTo(half, Source::LLDPScan, 2, cycle);
    admitted = 0;
    std::array<unsigned, 2> halfResidues{};
    for (unsigned i = 0; i < 2000; ++i) {
        if (half.policyAdmit(Source::LLDPScan, cycle++)) {
            ++admitted;
            ++halfResidues[i & 1u];
        }
    }
    EXPECT_EQ(admitted, 1000u);
    EXPECT_GT(halfResidues[0], 0u);
    EXPECT_GT(halfResidues[1], 0u);

    L2HintPolicy quarter({Mode::B, Mode::B, 0, 4});
    cycle = 0;
    downgradeTo(quarter, Source::LLDPScan, 1, cycle);
    admitted = 0;
    std::array<unsigned, 4> quarterResidues{};
    for (unsigned i = 0; i < 2000; ++i) {
        if (quarter.policyAdmit(Source::LLDPScan, cycle++)) {
            ++admitted;
            ++quarterResidues[i & 3u];
        }
    }
    EXPECT_EQ(admitted, 500u);
    for (unsigned residue = 0; residue < 4; ++residue)
        EXPECT_GT(quarterResidues[residue], 0u);
}

TEST(L2HintPolicy, CReturnsLatchedTierAfterDelayAndDoesNotSample)
{
    L2HintPolicy policy({Mode::C, Mode::C, 4, 4});

    closeWindow(policy, Source::LLDPScan, 10, 0, 0, 256, 0);
    closeWindow(policy, Source::LLDPScan, 14, 0, 0, 256, 0);
    EXPECT_EQ(policy.currentTier(Source::LLDPScan), 2u);
    EXPECT_EQ(policy.returnedTier(Source::LLDPScan, 17), 3u);
    EXPECT_EQ(policy.returnedTier(Source::LLDPScan, 18), 2u);
    EXPECT_EQ(policy.returnedTier(Source::TPL2, 100), 3u);

    for (unsigned i = 0; i < 100; ++i)
        EXPECT_TRUE(policy.policyAdmit(Source::LLDPScan, 200 + i));
}

TEST(L2HintPolicy, SameCycleFeedbackIsNotVisibleToSameCycleRequest)
{
    L2HintPolicy policy({Mode::B, Mode::B, 0, 4});
    uint64_t cycle = 0;
    downgradeTo(policy, Source::LLDPScan, 2, cycle);
    const uint64_t downsBefore = policy.snapshot(
        Source::LLDPScan, cycle).tierDowns;

    auto recordBadWindow = [&](uint64_t at) {
        for (unsigned i = 0; i < 256; ++i) {
            policy.recordOutcome(Source::LLDPScan, Outcome::Duplicate, at);
            policy.recordTrainingEvent(at);
        }
        // A request in the same cycle still sees tier 2.  The closed window
        // becomes visible only on the next cycle.
        EXPECT_EQ(policy.currentTier(Source::LLDPScan), 2u);
        policy.policyAdmit(Source::LLDPScan, at);
    };

    recordBadWindow(cycle);
    auto first = policy.snapshot(Source::LLDPScan, cycle + 1);
    EXPECT_EQ(first.tier, 2u);
    EXPECT_EQ(first.badStreak, 1u);

    recordBadWindow(cycle + 1);
    auto second = policy.snapshot(Source::LLDPScan, cycle + 2);
    EXPECT_EQ(second.tier, 1u);
    EXPECT_EQ(second.tierDowns, downsBefore + 1);
}

TEST(L2HintPolicy, DNeverLearnsOrSamples)
{
    L2HintPolicy policy({Mode::D, Mode::D, 0, 4});
    uint64_t cycle = 0;
    for (unsigned i = 0; i < 8; ++i) {
        closeWindow(policy, Source::LLDPScan, cycle, 0, 0, 256, 0);
        cycle += 2;
    }
    EXPECT_EQ(policy.currentTier(Source::LLDPScan), 3u);
    EXPECT_EQ(policy.snapshot(Source::LLDPScan, cycle).windowClosures, 0u);
    for (unsigned i = 0; i < 64; ++i)
        EXPECT_TRUE(policy.policyAdmit(Source::LLDPScan, cycle + i));
}

} // namespace
