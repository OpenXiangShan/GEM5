#include <gtest/gtest.h>

#include "mem/cache/prefetch/compound_bop_policy.hh"

namespace gem5::prefetch::compound_bop
{

namespace
{

TEST(Delivery, PoolDistanceAndRanking)
{
    EXPECT_EQ(poolDelta(17, 0), 34);
    EXPECT_EQ(poolDelta(-31, 0), -62);
    EXPECT_EQ(poolDelta(-32, 0), -32);
    EXPECT_EQ(poolDelta(896, 0), 896);
    EXPECT_EQ(poolDelta(-78, 1), -78);
    EXPECT_EQ(poolDelta(-78, 2), -156);
    std::vector<StudentEntry> pool{
        {true, Family::VBOP, 120, 0, 0, 12},
        {true, Family::VBOP, 34, 0, 0, 23, false, true},
        {true, Family::VBOP, 72, 0, 0, 26, true}};
    EXPECT_EQ(pickBest(pool, Family::VBOP), 1);
    pool[1].confidence = -1;
    EXPECT_EQ(pickVictim(pool, Family::VBOP), 1);
}

TEST(Delivery, ThirdOffsetCreditsOnlyAdditionalCoverage)
{
    // Events: both, Extra only, Global only, neither.
    const std::array<FilterCredit, 4> samples = {{
        {true, true}, {false, true}, {true, false}, {false, false}}};
    int replacement = 0;
    int additive = 0;
    for (const auto &c : samples) {
        replacement += int(c.trial) - int(trialCost(c, false));
        additive += int(c.trial) - int(trialCost(c, true));
    }
    EXPECT_EQ(replacement, 0);
    EXPECT_EQ(additive, 1);
    EXPECT_EQ(trialCost(filterCredit(true, true, true, true, false), true), 0);
    EXPECT_EQ(trialCost(filterCredit(false, true, true, false, false), true), 0);
    EXPECT_EQ(trialCost(filterCredit(false, true, true, false, true), true), 1);
}

TEST(Delivery, PreserveTheWinningLaneAndCheckExtraOnly)
{
    EXPECT_TRUE(keepExtra(0, 512, -1));
    EXPECT_TRUE(keepExtra(0, 512, 0));
    EXPECT_FALSE(keepExtra(10, 512, 2));
    EXPECT_TRUE(keepExtra(11, 512, 2));
    EXPECT_FALSE(keepExtra(20, 512, 4));
    EXPECT_TRUE(keepExtra(21, 512, 4));
}

TEST(Delivery, ThirdGrantRequiresOutputCapacity)
{
    for (bool spare : {false, true}) {
        for (bool parallel : {false, true}) {
            EXPECT_EQ(grantThird(false, true, parallel, spare),
                      ThirdGrant::Idle);
            EXPECT_EQ(grantThird(false, false, parallel, spare),
                      ThirdGrant::Idle);
            EXPECT_EQ(grantThird(true, false, parallel, spare),
                      ThirdGrant::Alone);
            EXPECT_EQ(grantThird(true, true, parallel, spare),
                      parallel && spare ? ThirdGrant::Parallel :
                                          ThirdGrant::Wait);
        }
    }
}

TEST(Delivery, SecondChanceUsesTheTotalWinnerAndReverseMarginal)
{
    EXPECT_TRUE(flipPrimary(45, 33, 31, 100, 33, 3));
    EXPECT_FALSE(flipPrimary(45, 33, 30, 100, 33, 3));
    EXPECT_FALSE(flipPrimary(45, 32, 32, 100, 33, 3));
    EXPECT_FALSE(flipPrimary(32, 32, 32, 100, 33, 3));
    EXPECT_FALSE(flipPrimary(0, 0, 0, 0, 0, 3));
    EXPECT_TRUE(meetsThreshold(marginalCoverage(45, 31), 3, 100));
    EXPECT_FALSE(meetsThreshold(marginalCoverage(34, 32), 3, 100));
}

TEST(Delivery, MarginalTiesUseTotalCoverageThenConfidence)
{
    std::vector<StudentEntry> entries{
        {true, Family::VBOP, 64, 0, 0, 50},
        {true, Family::PBOP, 1, 0, 0, 45},
        {true, Family::PBOP, 2, 1, 0, 30},
        {true, Family::PBOP, 3, 0, 0, 31},
        {true, Family::PBOP, 4, 1, 0, 31},
        {true, Family::PBOP, 7, 1, 0, 48, true},
    };
    const auto overlap = [](size_t, size_t i) {
        return std::array<uint32_t, 6>{0, 45, 10, 11, 11, 0}.at(i);
    };
    EXPECT_EQ(pickMarginal(entries, 0, 1, overlap), 2);
    EXPECT_EQ(pickMarginal(entries, 0, 1, overlap, true), 4);
}

TEST(Delivery, BorrowOnlyAnUnusedPhysicalPort)
{
    using F = Family;
    EXPECT_EQ(globalPort(F::PBOP, std::nullopt, true), F::PBOP);
    EXPECT_EQ(globalPort(F::VBOP, F::PBOP, false), F::VBOP);
    EXPECT_EQ(globalPort(F::VBOP, F::PBOP, true), F::VBOP);
    EXPECT_EQ(globalPort(F::PBOP, F::PBOP, true), F::VBOP);
    EXPECT_EQ(globalPort(F::VBOP, F::VBOP, true), F::PBOP);
    EXPECT_FALSE(globalPort(F::PBOP, F::PBOP, false));
}

TEST(VerifiedExtra, RequireEvidenceAndChargePreviousExtra)
{
    EXPECT_FALSE(verifyExtra(0, 0, 512, 0, false));
    EXPECT_FALSE(verifyExtra(4, 1, 512, 0, false));
    EXPECT_TRUE(verifyExtra(5, 1, 512, 0, false));
    EXPECT_FALSE(verifyExtra(3, UINT32_MAX, 512, 0, true));
}

TEST(ExtraContinuity, ChangeDuringIssueAndTrial)
{
    ExtraContinuity state;
    EXPECT_FALSE(state.eligible());
    state.advance();
    EXPECT_TRUE(state.eligible());
    state.changed(false);
    EXPECT_FALSE(state.eligible());
    state.advance();
    EXPECT_FALSE(state.eligible());
    state.advance();
    EXPECT_TRUE(state.eligible());
}

TEST(ExtraContinuity, CoincidentBoundariesStartACleanTrial)
{
    ExtraContinuity state;
    state.advance();
    state.changed(true);
    EXPECT_FALSE(state.eligible());
    state.advance();
    EXPECT_TRUE(state.eligible());
}

TEST(VerifiedExtra, ClearBothColumnsAndOnlyOnTheSelectedBoundary)
{
    for (bool changed : {false, true}) {
        const auto legacy = pairClear(PairReset::ExtraOnly, changed);
        EXPECT_TRUE(legacy.extra);
        EXPECT_FALSE(legacy.trial);
        EXPECT_FALSE(legacy.scores);
        const auto phase = pairClear(PairReset::EveryPhase, changed);
        EXPECT_TRUE(phase.extra);
        EXPECT_TRUE(phase.trial);
        EXPECT_FALSE(phase.scores);
        const auto change = pairClear(PairReset::OnChange, changed);
        EXPECT_EQ(change.extra, changed);
        EXPECT_EQ(change.trial, changed);
        EXPECT_FALSE(change.scores);
        const auto current = pairClear(PairReset::CurrentExtra, changed);
        EXPECT_EQ(current.extra, changed);
        EXPECT_EQ(current.trial, changed);
        EXPECT_EQ(current.scores, changed);
        const auto trial = pairClear(PairReset::TrialOnChange, changed);
        EXPECT_TRUE(trial.extra);
        EXPECT_EQ(trial.trial, changed);
        EXPECT_FALSE(trial.scores);
        const auto scores = pairClear(PairReset::ScoresOnly, changed);
        EXPECT_EQ(scores.extra, changed);
        EXPECT_EQ(scores.trial, changed);
        EXPECT_EQ(scores.scores, changed);
    }
}

TEST(ChoiceInterval, CountEveryTrainingEventAndStopAtTheExclusiveEnd)
{
    ChoiceInterval always(0, 0), matched(3, 0), isolated(3, 512);
    EXPECT_FALSE(always.limited());
    EXPECT_TRUE(isolated.limited());
    for (unsigned seq = 1; seq < 1024; ++seq) {
        EXPECT_TRUE(always.enabled());
        EXPECT_EQ(matched.enabled(), seq >= 4);
        EXPECT_EQ(isolated.enabled(), seq >= 4 && seq < 516);
        always.advance();
        matched.advance();
        isolated.advance();
    }
}

TEST(TrainingTags, DisabledConflictAndExpiry)
{
    TrainingTags off(0);
    off.insert(0);
    EXPECT_FALSE(off.contains(0));

    TrainingTags small(32);
    EXPECT_FALSE(small.contains(0));
    small.insert(0);
    EXPECT_TRUE(small.contains(0));
    small.insert(32);
    EXPECT_FALSE(small.contains(0));
    EXPECT_TRUE(small.contains(32));
    for (int i = 2; i < 255; ++i) {
        small.insert(1);
    }
    EXPECT_TRUE(small.contains(32));
    small.insert(2);
    EXPECT_FALSE(small.contains(1));
    EXPECT_FALSE(small.contains(2));
    EXPECT_FALSE(small.contains(32));

    TrainingTags large(128);
    large.insert(0);
    large.insert(32);
    EXPECT_TRUE(large.contains(0));
    EXPECT_TRUE(large.contains(32));
    EXPECT_FALSE(large.contains(1ULL << 17));
}

TEST(ExtraChoice, OnlyTheCompletedWindowCanVeto)
{
    ExtraChoice policy(GlobalChoice::ByPC);
    policy.observe({false, true}, 400, 21, 2, 62);
    policy.observe({true, true}, 400, 21, 2, 0);
    EXPECT_FALSE(policy.preferExtra(400, 62, true));
    policy.advance();
    EXPECT_TRUE(policy.preferExtra(1, 62, false));
    EXPECT_FALSE(policy.preferExtra(1, 0, false));
    EXPECT_FALSE(policy.preferExtra(1, std::nullopt, true));
    policy.observe({false, true}, 250, 21, 2, 62);
    policy.observe({true, false}, 200, 21, 2, 62);
    EXPECT_TRUE(policy.preferExtra(1, 62, true));
    policy.advance();
    EXPECT_FALSE(policy.preferExtra(1, 62, true));
}

TEST(ExtraChoice, RecoverSourceAcrossRegionBoundary)
{
    ExtraChoice policy(GlobalChoice::ByRegion);
    policy.observe({false, true}, 4095, 21, -2, std::nullopt);
    policy.advance();
    EXPECT_FALSE(policy.preferExtra(4095, 23, false));
    EXPECT_TRUE(policy.preferExtra(4097, 23, false));
    policy.advance();
    EXPECT_FALSE(policy.preferExtra(4097, 23, false));
}

TEST(ExtraChoice, MissingPCAndAccessKind)
{
    ExtraChoice proof(GlobalChoice::RequirePC);
    proof.observe({true, false}, 2, 21, 4, 0);
    proof.advance();
    EXPECT_FALSE(proof.preferExtra(1, std::nullopt, true));
    EXPECT_FALSE(proof.preferExtra(1, 0, false));
    EXPECT_TRUE(proof.preferExtra(1, 4, true));
    ExtraChoice kind(GlobalChoice::ProtectMiss);
    EXPECT_FALSE(kind.preferExtra(1, 4, false));
    EXPECT_TRUE(kind.preferExtra(1, 4, true));
    ExtraChoice disabled(GlobalChoice::Always);
    disabled.observe({false, true}, 1, 21, 4, 4);
    disabled.advance();
    EXPECT_FALSE(disabled.preferExtra(1, 4, true));
}

TEST(VerifiedExtra, RecheckOnlyAWinnerInAnIdleSlot)
{
    EXPECT_TRUE(retestWinner(true, true, false));
    EXPECT_FALSE(retestWinner(true, false, false));
    EXPECT_FALSE(retestWinner(true, true, true));
    EXPECT_FALSE(retestWinner(false, true, false));
    EXPECT_TRUE(verifyExtra(22, 11, 512, 2, false));
    EXPECT_FALSE(verifyExtra(22, 11, 512, 4, false));
    EXPECT_TRUE(verifyExtra(32, 11, 512, 4, false));
}

TEST(VerifiedExtra, AccountForSampleRateAndThresholdRounding)
{
    EXPECT_FALSE(verifyExtra(10, 0, 512, 2, false));
    EXPECT_TRUE(verifyExtra(11, 0, 512, 2, false));
    EXPECT_FALSE(verifyExtra(11, 6, 512, 2, true));
    EXPECT_TRUE(verifyExtra(12, 6, 512, 2, true));
    EXPECT_TRUE(verifyExtra(10, 5, 500, 2, true));
}

TEST(VerifiedExtra, PrimaryRemovesBothSidesOfTheSameObservation)
{
    for (bool trial : {false, true}) {
        for (bool extra : {false, true}) {
            const auto common = filterCredit(true, trial, extra, true, false);
            EXPECT_FALSE(common.trial);
            EXPECT_FALSE(common.extra);
            const auto unique = filterCredit(false, trial, extra, true, false);
            EXPECT_EQ(unique.trial, trial);
            EXPECT_EQ(unique.extra, extra);
        }
    }
}

TEST(VerifiedExtra, RankRunnerByIncrementalCoverageAndKeepTies)
{
    std::vector<StudentEntry> entries{
        {true, Family::PBOP, 4, 0, 0, 90},
        {true, Family::VBOP, 64, 0, 0, 80},
        {true, Family::VBOP, 128, 0, 0, 40},
        {true, Family::VBOP, 99, 0, 0, 100, true},
        {false, Family::VBOP, 32, 0, 0, 100},
    };
    const auto common = [](size_t primary, size_t runner) {
        EXPECT_EQ(primary, 0);
        EXPECT_TRUE(runner == 1 || runner == 2);
        return runner == 1 ? 70 : 5;
    };
    EXPECT_EQ(pickMarginal(entries, 0, 1, common), 2);
    entries[2].currentCoverage = 15;
    EXPECT_EQ(pickMarginal(entries, 0, 1, common), 1);
}

TEST(VerifiedExtra, OnlyChargeTheSelectedPrimaryEvidence)
{
    for (bool native : {false, true}) {
        for (bool delayed : {false, true}) {
            for (bool miss : {false, true}) {
                const auto hit = [&](PrimaryPolicy policy) {
                    return primaryOverlap(policy, native, delayed, miss);
                };
                EXPECT_EQ(hit(PrimaryPolicy::Native), native);
                EXPECT_EQ(hit(PrimaryPolicy::Mirror), delayed);
                EXPECT_EQ(hit(PrimaryPolicy::TimedFixed), delayed);
                EXPECT_EQ(hit(PrimaryPolicy::IgnoreMiss), native && !miss);
                EXPECT_FALSE(hit(PrimaryPolicy::IgnoreAll));
            }
        }
    }
}

TEST(VerifiedExtra, NewTrialCannotClaimIncumbentFirstHits)
{
    const auto fresh = filterCredit(false, true, true, false, false);
    EXPECT_FALSE(fresh.trial);
    EXPECT_TRUE(fresh.extra);
    const auto retained = filterCredit(false, true, true, false, true);
    EXPECT_TRUE(retained.trial);
    EXPECT_TRUE(retained.extra);
}

TEST(VerifiedExtra, ApplyHalfRateOnlyToAlternatingComparisons)
{
    for (unsigned mode : {1, 4, 5, 7}) {
        EXPECT_FALSE(alternatingVerification(mode));
    }
    for (unsigned mode : {2, 3, 6}) {
        EXPECT_TRUE(alternatingVerification(mode));
    }
}

TEST(Route, SaturateCreditsWithoutOverflow)
{
    EXPECT_EQ(routeCredits(3, 8), 24);
    EXPECT_EQ(routeCredits(0, 8), 0);
    EXPECT_EQ(routeCredits(32, 8), 255);
    EXPECT_EQ(routeCredits(255, UINT32_MAX), 255);
}

TEST(Route, PreserveHotSourceAndQueuePressureChecks)
{
    EXPECT_EQ(admitRoute(3, 192, false, 3, 192, 4), Admission::Normal);
    EXPECT_EQ(admitRoute(32, 192, true, 3, 192, 4), Admission::Reject);
    EXPECT_EQ(admitRoute(2, 255, false, 3, 192, 4), Admission::Reject);
    EXPECT_EQ(admitRoute(9, 71, false, 3, 192, 0), Admission::Reject);
}

TEST(Route, RequireDenseVotesAndANonzeroSource)
{
    EXPECT_EQ(admitRoute(4, 32, true, 3, 192, 4), Admission::Dense);
    EXPECT_EQ(admitRoute(4, 33, false, 3, 192, 4), Admission::Reject);
    EXPECT_EQ(admitRoute(4, 0, false, 3, 192, 4), Admission::Reject);
    EXPECT_EQ(admitRoute(3, 8, false, 3, 192, 4), Admission::Reject);
}

TEST(Route, QualifyWeakCandidatesByDistanceAndSource)
{
    EXPECT_TRUE(allowWeakRoute(-139, 192, 0));
    EXPECT_TRUE(allowWeakRoute(63, 192, 1));
    EXPECT_FALSE(allowWeakRoute(64, 255, 1));
    EXPECT_FALSE(allowWeakRoute(-64, 255, 1));
    EXPECT_FALSE(allowWeakRoute(-21, 254, 2));
    EXPECT_TRUE(allowWeakRoute(-21, 255, 2));
}

// Entries 0/1 are the VBOP/PBOP winners. Entries 2/3 are global.
struct Contest : public ::testing::Test
{
    std::vector<StudentEntry> entries{
        {true, Family::VBOP, 64, 0, 0, 50},
        {true, Family::PBOP, 4, 0, 0, 30},
        {true, Family::PBOP, 17, 0, 0, 26, true},
        {false, Family::VBOP, 65, 0, 0, 0, true},
    };
    uint32_t overlap[4][4] = {{0, 10, 5}, {0, 0, 10}};

    StudentPair
    challenge(bool both, unsigned min_gain = 0)
    {
        return challengePair(entries, {0, 1}, 2, 100, 0, 2, min_gain, both,
            [&](size_t a, size_t b) {
                EXPECT_NE(a, b);
                return overlap[std::min(a, b)][std::max(a, b)];
            });
    }
};

TEST_F(Contest, ProtectBothTeacherPools)
{
    entries[3].valid = true;
    for (auto i : {0, 1}) {
        const auto family = entries[i].family;
        EXPECT_EQ(pickBest(entries, family), i);
        EXPECT_EQ(pickWorst(entries, family), i);
        EXPECT_EQ(pickVictim(entries, family), i);
    }
}

TEST_F(Contest, StrictIncrementOverExistingExtra)
{
    auto best = challenge(false);
    EXPECT_EQ(best.primary, 0);
    EXPECT_EQ(best.extra, 2);
    EXPECT_EQ(best.gain, 1);
    EXPECT_EQ(challenge(false, 1).extra, 2);
    EXPECT_EQ(challenge(false, 2).extra, 1);
    overlap[0][2] = 6;
    EXPECT_EQ(challenge(true).extra, 1);
}

TEST_F(Contest, ExtraThresholdUsesMarginalNotRawCoverage)
{
    overlap[0][1] = 30;
    overlap[0][2] = 25;
    EXPECT_EQ(challenge(true).gain, 0);
    overlap[0][2] = 24;
    EXPECT_EQ(challenge(true).gain, 2);
}

TEST_F(Contest, HigherRawScoreMayLoseToComplementaryPair)
{
    entries[2].currentCoverage = 60;
    overlap[0][2] = 50;
    overlap[1][2] = 22;
    EXPECT_EQ(challenge(true).gain, 0);
    overlap[1][2] = 10;
    EXPECT_EQ(challenge(false).gain, 0);
    const auto best = challenge(true);
    EXPECT_EQ(best.primary, 2);
    EXPECT_EQ(best.extra, 1);
    EXPECT_EQ(best.gain, 10);
}

TEST_F(Contest, BothGlobalsCanWinOnlyTwoRanks)
{
    entries[2].currentCoverage = 60;
    entries[3].valid = true;
    entries[3].currentCoverage = 55;
    overlap[0][2] = 40;
    overlap[0][3] = 35;
    overlap[1][3] = 20;
    overlap[2][3] = 20;
    const auto best = challenge(true);
    EXPECT_EQ(best.primary, 2);
    EXPECT_EQ(best.extra, 3);
    EXPECT_EQ(best.gain, 25);
}

TEST_F(Contest, GatePreservesSourceOnPromotion)
{
    const std::vector<SelectedOffset> selected{
        {64, Family::VBOP}, {17, Family::PBOP, true}};
    auto gated = applyFamilyGates(selected, false, true);
    ASSERT_EQ(gated.size(), 1);
    EXPECT_EQ(gated[0].offset, 17);
    EXPECT_TRUE(gated[0].global);
    EXPECT_TRUE(applyFamilyGates(selected, false, false).empty());
}

TEST(Verification, StrongerThresholdOnlyForIdleSlotRenewals)
{
    EXPECT_EQ(verificationThreshold(2, 4, false), 2);
    EXPECT_EQ(verificationThreshold(2, 0, true), 2);
    EXPECT_EQ(verificationThreshold(2, 1, true), 2);
    const auto threshold = verificationThreshold(2, 4, true);
    EXPECT_FALSE(verifyExtra(31, 11, 512, threshold, false));
    EXPECT_TRUE(verifyExtra(32, 11, 512, threshold, false));
}

TEST(Residual, SignedWrapAndAliasing)
{
    EXPECT_EQ(tapDelta(65538, 65535), 3);
    EXPECT_EQ(tapDelta(65535, 2), -3);
    EXPECT_EQ(tapDelta(65536, 0), 0);
    EXPECT_EQ(tapDelta(32768, 0), -32768);
}

TEST(Residual, RequireMarginAndProtectStrongExtra)
{
    EXPECT_FALSE(residualWinner({10, 9}, 3, 100, 0, 20, 20));
    EXPECT_EQ(residualWinner({11, 11}, 3, 100, 8, 20, 20), 0);
    EXPECT_FALSE(residualWinner({11, 12}, 3, 100, 10, 20, 20));
    EXPECT_FALSE(residualWinner({11, 20}, 3, 100, 0, 21, 20));
    EXPECT_EQ(residualWinner({11, 20}, 3, 100, 0, 20, 20), 1);
}

} // anonymous namespace
} // namespace gem5::prefetch::compound_bop
