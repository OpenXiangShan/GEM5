#include <gtest/gtest.h>

#include <array>
#include <set>

#include "mem/cache/prefetch/hint_control.hh"

using gem5::prefetch::HintControl;

TEST(CoopHintControl, InitialTierAndReferenceDomain)
{
    HintControl control;

    const auto lane0 = control.choose(0, 0, 1);
    ASSERT_TRUE(lane0.allowed);
    EXPECT_EQ(lane0.tier, 1u);
    EXPECT_EQ(control.rowOf(lane0.ref), 0u);
    EXPECT_TRUE(HintControl::isReference(lane0.ref));
    EXPECT_TRUE(control.validReference(0, lane0.ref));
    for (uint32_t shared = 1; shared <= 8; ++shared)
        EXPECT_FALSE(HintControl::isReference(shared));

    const auto lane1 = control.choose(0, 1, 2);
    EXPECT_FALSE(lane1.allowed);
    EXPECT_EQ(lane1.tier, 1u);
    EXPECT_EQ(control.snapshot(0).probe[1], 1u);

    const auto invalid = control.choose(HintControl::Rows, 0, 3);
    EXPECT_FALSE(invalid.allowed);
    EXPECT_EQ(invalid.ref, 0u);
}

TEST(CoopHintControl, SameIndexRowsDoNotOverwriteEachOther)
{
    HintControl control;

    const auto row0 = control.choose(0, 0, 1);
    ASSERT_TRUE(row0.allowed);
    bool row0Settled = false;
    ASSERT_EQ(control.settleOnce(row0Settled, row0.ref, 0, 0, -1, 2).status,
              HintControl::Settlement::Written);
    row0Settled = false;
    ASSERT_EQ(control.settleOnce(row0Settled, row0.ref, 0, 0, -1, 3).status,
              HintControl::Settlement::Written);

    const auto row0Again = control.choose(0, 0, 4);
    EXPECT_FALSE(row0Again.allowed);
    EXPECT_EQ(row0Again.tier, 0u);
    const auto row8 = control.choose(8, 0, 5);
    EXPECT_TRUE(row8.allowed);
    EXPECT_EQ(row8.tier, 1u);
    EXPECT_EQ(control.snapshot(0).score[0], -2);
    EXPECT_EQ(control.snapshot(8).score[0], 0);

    bool row8Settled = false;
    ASSERT_EQ(control.settleOnce(row8Settled, row8.ref, 8, 1,
                                 HintControl::TimelyReward, 6).status,
              HintControl::Settlement::Written);
    EXPECT_EQ(control.snapshot(8).score[1], 2);
    EXPECT_EQ(control.snapshot(0).score[1], 0);
}

TEST(CoopHintControl, TwoLaneTierThresholdsMatchExistingPolicy)
{
    HintControl control;

    const auto initial = control.choose(4, 0, 1);
    ASSERT_TRUE(initial.allowed);
    EXPECT_EQ(initial.tier, 1u);
    const auto suppressed = control.choose(4, 1, 2);
    EXPECT_FALSE(suppressed.allowed);
    EXPECT_EQ(suppressed.tier, 1u);

    bool lane1Settled = false;
    ASSERT_EQ(control.settleOnce(lane1Settled, initial.ref, 4, 1,
                                 HintControl::TimelyReward, 3).status,
              HintControl::Settlement::Written);
    const auto promoted = control.choose(4, 1, 4);
    EXPECT_TRUE(promoted.allowed);
    EXPECT_EQ(promoted.tier, 2u);
    EXPECT_TRUE(control.choose(4, 0, 5).allowed);

    bool lane0Settled = false;
    ASSERT_EQ(control.settleOnce(lane0Settled, initial.ref, 4, 0, -1, 6).status,
              HintControl::Settlement::Written);
    lane0Settled = false;
    ASSERT_EQ(control.settleOnce(lane0Settled, initial.ref, 4, 0, -1, 7).status,
              HintControl::Settlement::Written);
    const auto demoted = control.choose(4, 0, 8);
    EXPECT_FALSE(demoted.allowed);
    EXPECT_EQ(demoted.tier, 0u);
    EXPECT_EQ(control.choose(4, 1, 9).tier, 0u);
}

TEST(CoopHintControl, ScoresSaturateAtThreeBitBounds)
{
    HintControl control;
    const auto positiveRef = control.reference(7);
    for (int attempt = 1; attempt <= 3; ++attempt) {
        bool settled = false;
        const auto result = control.settleOnce(settled, positiveRef, 7, 0,
                                               HintControl::TimelyReward,
                                               attempt);
        EXPECT_EQ(result.status, HintControl::Settlement::Written);
        EXPECT_EQ(result.saturated, attempt > 1);
    }
    EXPECT_EQ(control.snapshot(7).score[0], HintControl::MaxScore);

    const auto negativeRef = control.reference(8);
    for (int attempt = 0; attempt < 5; ++attempt) {
        bool settled = false;
        const auto result = control.settleOnce(settled, negativeRef, 8, 0,
                                               HintControl::NegativeReward,
                                               10 + attempt);
        EXPECT_EQ(result.status, HintControl::Settlement::Written);
        EXPECT_EQ(result.saturated, attempt == 4);
    }
    EXPECT_EQ(control.snapshot(8).score[0], HintControl::MinScore);
}

TEST(CoopHintControl, SuppressedLaneProbesRecoverOnSixteenthAttempt)
{
    HintControl control;

    for (unsigned attempt = 1; attempt < HintControl::ProbePeriod; ++attempt) {
        const auto decision = control.choose(9, 1, attempt);
        EXPECT_FALSE(decision.allowed);
        EXPECT_FALSE(decision.probe);
        EXPECT_FALSE(decision.portRejected);
        EXPECT_EQ(control.snapshot(9).probe[1], attempt);
    }
    const auto recovered = control.choose(9, 1, HintControl::ProbePeriod);
    EXPECT_TRUE(recovered.allowed);
    EXPECT_TRUE(recovered.probe);
    EXPECT_EQ(recovered.tier, 1u);
    EXPECT_EQ(control.snapshot(9).probe[1], 0u);

    const auto next = control.choose(9, 1, HintControl::ProbePeriod + 1);
    EXPECT_FALSE(next.allowed);
    EXPECT_EQ(control.snapshot(9).probe[1], 1u);
}

TEST(CoopHintControl, CandidateAndSettlementMutateDifferentState)
{
    HintControl control;
    const auto empty = control.snapshot(22);

    const auto candidate = control.choose(22, 0, 1);
    ASSERT_TRUE(candidate.allowed);
    const auto afterCandidate = control.snapshot(22);
    EXPECT_EQ(afterCandidate.score, empty.score);
    EXPECT_EQ(afterCandidate.probe, empty.probe);

    bool settled = false;
    ASSERT_EQ(control.settleOnce(settled, candidate.ref, 22, 0,
                                 HintControl::TimelyReward, 2).status,
              HintControl::Settlement::Written);
    const auto afterSettlement = control.snapshot(22);
    EXPECT_EQ(afterSettlement.score[0], 2);
    EXPECT_EQ(afterSettlement.probe, afterCandidate.probe);

    const auto suppressed = control.choose(22, 1, 3);
    EXPECT_FALSE(suppressed.allowed);
    const auto afterProbe = control.snapshot(22);
    EXPECT_EQ(afterProbe.score, afterSettlement.score);
    EXPECT_EQ(afterProbe.probe[1], 1u);
}

TEST(CoopHintControl, SingleWritePortRejectsSameCycleUpdates)
{
    HintControl first;
    const auto probe = first.choose(10, 1, 100);
    EXPECT_FALSE(probe.allowed);
    EXPECT_FALSE(probe.portRejected);
    bool settled = false;
    const auto rejected = first.settleOnce(settled, probe.ref, 10, 0,
                                           HintControl::TimelyReward, 100);
    EXPECT_EQ(rejected.status, HintControl::Settlement::PortRejected);
    EXPECT_FALSE(rejected.saturated);
    EXPECT_EQ(first.snapshot(10).score[0], 0);

    const auto duplicate = first.settleOnce(settled, probe.ref, 10, 0, -1, 101);
    EXPECT_EQ(duplicate.status, HintControl::Settlement::Duplicate);
    EXPECT_EQ(first.snapshot(10).score[0], 0);

    HintControl second;
    const auto ref = second.reference(12);
    bool feedbackSettled = false;
    ASSERT_EQ(second.settleOnce(feedbackSettled, ref, 12, 0,
                                HintControl::TimelyReward, 200).status,
              HintControl::Settlement::Written);
    const auto blockedProbe = second.choose(12, 1, 200);
    EXPECT_FALSE(blockedProbe.allowed);
    EXPECT_TRUE(blockedProbe.portRejected);
    EXPECT_EQ(second.snapshot(12).probe[1], 0u);

    const auto firstProbe = second.choose(12, 1, 201);
    EXPECT_FALSE(firstProbe.portRejected);
    EXPECT_EQ(second.snapshot(12).probe[1], 1u);
    const auto secondProbe = second.choose(12, 1, 201);
    EXPECT_TRUE(secondProbe.portRejected);
    EXPECT_EQ(second.snapshot(12).probe[1], 1u);
}

TEST(CoopHintControl, LateFeedbackSettlesOnlyOnceAndRetentionIsSeparate)
{
    HintControl control;
    const auto candidate = control.choose(15, 0, 1);
    ASSERT_TRUE(candidate.allowed);

    bool hintSettled = false;
    bool ownerSettled = false;
    const auto late = control.settleOnce(hintSettled, candidate.ref, 15, 0,
                                         HintControl::NegativeReward, 2);
    ASSERT_EQ(late.status, HintControl::Settlement::Written);
    ownerSettled = true; // Late while the request is still waiting for fill.

    const auto repeated = control.settleOnce(hintSettled, candidate.ref, 15, 0,
                                             HintControl::NegativeReward, 3);
    EXPECT_EQ(repeated.status, HintControl::Settlement::Duplicate);
    EXPECT_TRUE(ownerSettled);
    EXPECT_EQ(control.snapshot(15).score[0], -1);
}

TEST(CoopHintControl, InvalidationClearsRowAndRejectsOldReferenceAfterReuse)
{
    HintControl control;
    const auto oldCandidate = control.choose(5, 0, 1);
    ASSERT_TRUE(oldCandidate.allowed);
    bool oldSettled = false;
    ASSERT_EQ(control.settleOnce(oldSettled, oldCandidate.ref, 5, 0,
                                 HintControl::TimelyReward, 2).status,
              HintControl::Settlement::Written);

    bool neighborSettled = false;
    ASSERT_EQ(control.settleOnce(neighborSettled, control.reference(13), 13, 0,
                                 HintControl::NegativeReward, 3).status,
              HintControl::Settlement::Written);
    const auto generation = control.snapshot(5).generation;

    control.invalidateRow(5);
    const auto reset = control.snapshot(5);
    EXPECT_EQ(reset.score, (std::array<int8_t, 2>{0, 0}));
    EXPECT_EQ(reset.probe, (std::array<uint8_t, 2>{0, 0}));
    EXPECT_EQ(reset.generation, uint16_t(generation + 1));
    EXPECT_FALSE(control.validReference(5, oldCandidate.ref));
    EXPECT_EQ(control.snapshot(13).score[0], -1);

    const auto reused = control.choose(5, 0, 4);
    ASSERT_TRUE(reused.allowed);
    EXPECT_NE(reused.ref, oldCandidate.ref);

    bool staleSettled = false;
    const auto stale = control.settleOnce(staleSettled, oldCandidate.ref, 5, 0,
                                          HintControl::NegativeReward, 5);
    EXPECT_EQ(stale.status, HintControl::Settlement::Stale);
    EXPECT_EQ(control.snapshot(5).score[0], 0);

    bool freshSettled = false;
    ASSERT_EQ(control.settleOnce(freshSettled, reused.ref, 5, 0,
                                 HintControl::NegativeReward, 6).status,
              HintControl::Settlement::Written);
    EXPECT_EQ(control.snapshot(5).score[0], -1);
}

TEST(CoopHintControl, DomainClearResetsEveryRowAndOldReference)
{
    HintControl control;
    const auto row0 = control.choose(0, 0, 1);
    const auto row63 = control.choose(63, 0, 2);
    ASSERT_TRUE(row0.allowed);
    ASSERT_TRUE(row63.allowed);
    bool row0Settled = false;
    bool row63Settled = false;
    ASSERT_EQ(control.settleOnce(row0Settled, row0.ref, 0, 0,
                                 HintControl::TimelyReward, 3).status,
              HintControl::Settlement::Written);
    ASSERT_EQ(control.settleOnce(row63Settled, row63.ref, 63, 0,
                                 HintControl::NegativeReward, 4).status,
              HintControl::Settlement::Written);

    const auto gen0 = control.snapshot(0).generation;
    const auto gen63 = control.snapshot(63).generation;
    control.clearDomain();
    EXPECT_EQ(control.snapshot(0).score[0], 0);
    EXPECT_EQ(control.snapshot(63).score[0], 0);
    EXPECT_EQ(control.snapshot(0).generation, uint16_t(gen0 + 1));
    EXPECT_EQ(control.snapshot(63).generation, uint16_t(gen63 + 1));
    EXPECT_FALSE(control.validReference(0, row0.ref));
    EXPECT_FALSE(control.validReference(63, row63.ref));

    bool staleSettled = false;
    EXPECT_EQ(control.settleOnce(staleSettled, row0.ref, 0, 0,
                                 HintControl::NegativeReward, 5).status,
              HintControl::Settlement::Stale);
}

TEST(CoopHintControl, AllRowsHaveUniqueReferences)
{
    HintControl control;
    std::set<uint32_t> references;
    for (unsigned row = 0; row < HintControl::Rows; ++row) {
        const auto ref = control.reference(row);
        EXPECT_TRUE(HintControl::isReference(ref));
        EXPECT_EQ(control.rowOf(ref), row);
        EXPECT_TRUE(control.validReference(row, ref));
        EXPECT_TRUE(references.insert(ref).second);
    }
    EXPECT_EQ(control.rowOf(uint32_t(1)), HintControl::Rows);
    EXPECT_FALSE(control.validReference(uint32_t(0)));
}
