#include <gtest/gtest.h>

#include <array>
#include <set>

#include "mem/cache/prefetch/hint_mode_control.hh"

using namespace gem5::prefetch::hint_mode;

TEST(HintModeControl, ModeAndTierNormalizeSafely)
{
    EXPECT_EQ(mode(0), Mode::A);
    EXPECT_EQ(mode(1), Mode::B);
    EXPECT_EQ(mode(2), Mode::C);
    EXPECT_EQ(mode(3), Mode::D);
    EXPECT_EQ(mode(4), Mode::A);
    EXPECT_EQ(mode(99), Mode::A);

    EXPECT_EQ(tier(0), 0U);
    EXPECT_EQ(tier(3), 3U);
    EXPECT_EQ(tier(4), 3U);
    EXPECT_EQ(tier(99), 3U);
    EXPECT_EQ(scanTierLimit(3), 4U);
    EXPECT_EQ(scanTierLimit(2), 2U);
    EXPECT_EQ(scanTierLimit(1), 1U);
    EXPECT_EQ(scanTierLimit(0), 0U);
    EXPECT_EQ(tpl2TierLimit(3), 8U);
    EXPECT_EQ(tpl2TierLimit(2), 4U);
    EXPECT_EQ(tpl2TierLimit(1), 2U);
    EXPECT_EQ(tpl2TierLimit(0), 0U);
}

TEST(HintModeControl, ScanModeCapsAndTierLatchPlans)
{
    EXPECT_EQ(scanCap(Mode::A, 7), 7U);
    EXPECT_EQ(scanCap(Mode::B, 7), 4U);
    EXPECT_EQ(scanCap(Mode::C, 7), 4U);
    EXPECT_EQ(scanCap(Mode::D, 7), 4U);

    const auto a = planScan(Mode::A, 7, 0, false, 0);
    EXPECT_EQ(a.fieldLimit, 7U);
    EXPECT_EQ(a.processLimit, 7U);
    EXPECT_FALSE(a.probe);
    EXPECT_FALSE(a.skip);

    for (Mode value : {Mode::B, Mode::D}) {
        const auto plan = planScan(value, 7, 0, false, 0);
        EXPECT_EQ(plan.fieldLimit, 4U);
        EXPECT_EQ(plan.processLimit, 4U);
        EXPECT_FALSE(plan.probe);
        EXPECT_FALSE(plan.skip);
    }

    const auto tier3 = planScan(Mode::C, 7, 3, false, 0);
    EXPECT_EQ(tier3.fieldLimit, 4U);
    EXPECT_EQ(tier3.processLimit, 4U);
    const auto tier2 = planScan(Mode::C, 7, 2, false, 0);
    EXPECT_EQ(tier2.fieldLimit, 2U);
    EXPECT_EQ(tier2.processLimit, 2U);
    const auto tier1 = planScan(Mode::C, 7, 1, false, 0);
    EXPECT_EQ(tier1.fieldLimit, 1U);
    EXPECT_EQ(tier1.processLimit, 1U);

    const auto tier0Skip = planScan(Mode::C, 4, 0, false, 0);
    EXPECT_EQ(tier0Skip.fieldLimit, 0U);
    EXPECT_EQ(tier0Skip.processLimit, 0U);
    EXPECT_TRUE(tier0Skip.skip);

    const auto tier0Probe = planScan(Mode::C, 4, 0, true, 2);
    EXPECT_EQ(tier0Probe.fieldLimit, 1U);
    EXPECT_EQ(tier0Probe.processLimit, 3U);
    EXPECT_EQ(tier0Probe.probeField, 2U);
    EXPECT_TRUE(tier0Probe.probe);
    EXPECT_FALSE(tier0Probe.skip);

    const auto wrappedField = planScan(Mode::C, 2, 0, true, 3);
    EXPECT_EQ(wrappedField.probeField, 1U);
    EXPECT_EQ(wrappedField.processLimit, 2U);

    const auto noFields = planScan(Mode::C, 0, 0, true, 0);
    EXPECT_EQ(noFields.fieldLimit, 0U);
    EXPECT_TRUE(noFields.skip);
}

TEST(HintModeControl, Tpl2ModeCapsAndTierLatchPlans)
{
    EXPECT_EQ(tpl2Cap(Mode::A, 12), 12U);
    EXPECT_EQ(tpl2Cap(Mode::B, 12), 8U);
    EXPECT_EQ(tpl2Cap(Mode::C, 12), 8U);
    EXPECT_EQ(tpl2Cap(Mode::D, 12), 8U);

    EXPECT_EQ(planTpl2(Mode::A, 12, 0, false).limit, 12U);
    for (Mode value : {Mode::B, Mode::D})
        EXPECT_EQ(planTpl2(value, 12, 0, false).limit, 8U);

    EXPECT_EQ(planTpl2(Mode::C, 12, 3, false).limit, 8U);
    EXPECT_EQ(planTpl2(Mode::C, 12, 2, false).limit, 4U);
    EXPECT_EQ(planTpl2(Mode::C, 12, 1, false).limit, 2U);
    EXPECT_EQ(planTpl2(Mode::C, 12, 0, false).limit, 0U);
    const auto probe = planTpl2(Mode::C, 12, 0, true);
    EXPECT_EQ(probe.limit, 1U);
    EXPECT_TRUE(probe.probe);

    EXPECT_EQ(planTpl2(Mode::B, 8, 0, false).limit, 8U);
    EXPECT_EQ(planTpl2(Mode::B, 1, 0, false).limit, 1U);
    EXPECT_EQ(planTpl2(Mode::C, 1, 2, false).limit, 1U);
    EXPECT_EQ(planTpl2(Mode::C, 8, 2, false).limit, 4U);
    EXPECT_EQ(planTpl2(Mode::C, 0, 0, true).limit, 0U);
}

TEST(HintModeControl, ProbeSamplerIsOneIn32AndAvoidsPhaseLock)
{
    ProbeSampler32 sampler;
    std::array<unsigned, ProbeWindow> perBlock{};
    std::set<unsigned> samplePositions;
    unsigned previous = 0;
    unsigned samples = 0;
    unsigned minimumGap = 1000;
    unsigned maximumGap = 0;
    for (unsigned event = 1; event <= ProbeWindow * ProbeWindow; ++event) {
        if (sampler.sample()) {
            const unsigned block = (event - 1) / ProbeWindow;
            const unsigned position = (event - 1) % ProbeWindow;
            ++perBlock[block];
            samplePositions.insert(position);
            if (previous) {
                minimumGap = std::min(minimumGap, event - previous);
                maximumGap = std::max(maximumGap, event - previous);
            }
            previous = event;
            ++samples;
        }
    }
    EXPECT_EQ(samples, ProbeWindow);
    EXPECT_EQ(sampler.samples(), ProbeWindow);
    for (auto count : perBlock)
        EXPECT_EQ(count, 1U);
    EXPECT_EQ(samplePositions.size(), ProbeWindow);
    EXPECT_GE(minimumGap, 7U);
    EXPECT_LE(maximumGap, 39U);

    ProbeSampler32 firstWindow;
    unsigned firstSamples = 0;
    for (unsigned event = 0; event < ProbeWindow; ++event)
        firstSamples += firstWindow.sample();
    EXPECT_EQ(firstSamples, 1U);
}

TEST(HintModeControl, ScanProbeRotatesSelectedField)
{
    ScanProbeSampler sampler;
    for (unsigned i = 0; i < 8; ++i)
        EXPECT_EQ(sampler.field(4), i % 4);
    for (unsigned i = 0; i < 6; ++i)
        EXPECT_EQ(sampler.field(2), i % 2);
    EXPECT_EQ(sampler.field(0), 0U);
}
