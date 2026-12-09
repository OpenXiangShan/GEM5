#include <gtest/gtest.h>

#include "mem/cache/prefetch/stream_depth.hh"
#include "mem/cache/prefetch/stream_depth_trial.hh"

using gem5::prefetch::StreamDepthControl;
using Reason = StreamDepthControl::Reason;

namespace
{
StreamDepthControl::Config config()
{
    StreamDepthControl::Config c;
    c.window = 64;
    c.minSamples = 10;
    return c;
}

StreamDepthControl::Decision
window(StreamDepthControl &c, unsigned useful, unsigned unused, unsigned late)
{
    for (unsigned i = 0; i < useful; ++i) c.useful();
    for (unsigned i = 0; i < unused; ++i) c.unused();
    for (unsigned i = 0; i < late; ++i) c.late();
    for (unsigned i = 0; i < 63; ++i) EXPECT_FALSE(c.demand().complete);
    const auto result = c.demand();
    EXPECT_TRUE(result.complete);
    return result;
}
}

TEST(StreamDepth, LowQualityNeedsConsecutiveEvidenceAndCooldown)
{
    StreamDepthControl c(config(), 64);
    EXPECT_EQ(window(c, 2, 18, 0).after, 64);
    auto r = window(c, 2, 18, 0);
    EXPECT_EQ(r.reason, Reason::LowQuality);
    EXPECT_EQ(r.after, 32);
    EXPECT_EQ(window(c, 2, 18, 0).reason, Reason::Cooldown);
    EXPECT_EQ(window(c, 2, 18, 0).after, 32);
    EXPECT_EQ(window(c, 2, 18, 0).after, 16);
    for (unsigned i = 0; i < 8; ++i) EXPECT_EQ(window(c, 2, 18, 0).after, 16);
}

TEST(StreamDepth, DemandLatenessIncreasesOnlyWhenMatchedAndStopsAtLimit)
{
    StreamDepthControl c(config(), 64);
    EXPECT_EQ(window(c, 18, 2, 10).after, 64);
    auto r = window(c, 18, 2, 10);
    EXPECT_EQ(r.reason, Reason::Late);
    EXPECT_EQ(r.after, 128);
    for (unsigned i = 0; i < 8; ++i) EXPECT_EQ(window(c, 18, 2, 10).after, 128);
    StreamDepthControl mixed(config(), 64);
    for (unsigned i = 0; i < 4; ++i) EXPECT_EQ(window(mixed, 12, 24, 20).after, 64);
}

TEST(StreamDepth, AllLateMatchesCanGrowWithoutTimelyHits)
{
    StreamDepthControl c(config(), 32);
    EXPECT_EQ(window(c, 0, 0, 20).reason, Reason::Late);
    EXPECT_EQ(window(c, 0, 0, 20).after, 64);
}

TEST(StreamDepth, BlenderLateMatchesDoNotCauseLowQualityShrink)
{
    auto cfg = config();
    cfg.minSamples = 128;
    StreamDepthControl c(cfg, 32);
    // The recorded blender_5966 window had no timely hits, but most
    // outcomes were demand matches. The earlier policy voted to shrink.
    EXPECT_EQ(window(c, 0, 155, 1114).reason, Reason::Late);
    EXPECT_EQ(window(c, 0, 155, 1114).after, 64);
}

TEST(StreamDepth, ManyUnusedOutcomesStillShrinkDespiteSomeLateMatches)
{
    StreamDepthControl c(config(), 64);
    EXPECT_EQ(window(c, 0, 80, 20).reason, Reason::LowQuality);
    EXPECT_EQ(window(c, 0, 80, 20).after, 32);
}

TEST(StreamDepth, SparseWindowBreaksConsecutiveVotes)
{
    StreamDepthControl c(config(), 64);
    window(c, 2, 18, 0);
    EXPECT_EQ(window(c, 1, 1, 0).reason, Reason::Sparse);
    EXPECT_EQ(window(c, 2, 18, 0).after, 64);
    EXPECT_EQ(window(c, 2, 18, 0).after, 32);
}

TEST(StreamDepth, AlternatingPhasesDoNotOscillate)
{
    StreamDepthControl c(config(), 64);
    for (unsigned i = 0; i < 12; ++i) {
        EXPECT_EQ(window(c, 2, 18, 0).after, 64);
        EXPECT_EQ(window(c, 18, 2, 10).after, 64);
    }
}

TEST(StreamDepth, TimelyShrinkIsOptional)
{
    auto cfg = config();
    StreamDepthControl fixed(cfg, 64);
    for (unsigned i = 0; i < 4; ++i) EXPECT_EQ(window(fixed, 20, 0, 0).after, 64);
    cfg.shrinkTimely = true;
    StreamDepthControl explore(cfg, 64);
    EXPECT_EQ(window(explore, 20, 0, 0).after, 64);
    EXPECT_EQ(window(explore, 20, 0, 0).after, 32);
}

TEST(StreamDepth, CompletedWindowDoesNotReuseOldOutcomes)
{
    StreamDepthControl c(config(), 64);
    c.dequeued();
    auto first = window(c, 18, 2, 10);
    EXPECT_EQ(first.samples.dequeued, 1);
    EXPECT_EQ(first.samples.useful, 18);
    EXPECT_EQ(first.samples.late, 10);
    auto second = window(c, 0, 0, 0);
    EXPECT_EQ(second.samples.useful, 0);
    EXPECT_EQ(second.samples.dequeued, 0);
    EXPECT_EQ(second.samples.late, 0);
    EXPECT_EQ(second.reason, Reason::Sparse);
    EXPECT_EQ(second.after, 64);
}

TEST(StreamDepth, WarmupDoesNotResetModelHistory)
{
    StreamDepthControl c(config(), 64);
    window(c, 2, 18, 0);
    // Resetting external statistics cannot reach or reset policy state.
    EXPECT_EQ(c.depth(), 64);
    EXPECT_EQ(window(c, 2, 18, 0).after, 32);
}

TEST(StreamDepth, PersistentPoorFeedbackLatchesInitialDepth)
{
    auto cfg = config();
    cfg.fallbackLowQuality = 4;
    StreamDepthControl c(cfg, 64);
    window(c, 0, 20, 0);
    EXPECT_EQ(window(c, 0, 20, 0).after, 32);
    window(c, 0, 20, 0);
    const auto result = window(c, 0, 20, 0);
    EXPECT_EQ(result.reason, Reason::PoorFallback);
    EXPECT_EQ(result.after, 64);
    EXPECT_TRUE(c.fixed());
    for (unsigned i = 0; i < 12; ++i) {
        const auto fixed = window(c, 0, 0, 20);
        EXPECT_EQ(fixed.reason, Reason::Fixed);
        EXPECT_EQ(fixed.after, 64);
    }
}

TEST(StreamDepth, RepeatedReversalsFallBackButSparseWindowsDoNot)
{
    auto cfg = config();
    cfg.fallbackReversals = 2;
    cfg.confirmWindows = 1;
    cfg.cooldownWindows = 0;
    StreamDepthControl c(cfg, 32);
    EXPECT_EQ(window(c, 0, 0, 20).after, 64);
    EXPECT_EQ(window(c, 0, 20, 0).after, 32);
    const auto result = window(c, 0, 0, 20);
    EXPECT_EQ(result.reason, Reason::UnstableFallback);
    EXPECT_TRUE(c.fixed());
    StreamDepthControl sparse(cfg, 32);
    for (unsigned i = 0; i < 200; ++i) window(sparse, 0, 0, 0);
    EXPECT_FALSE(sparse.fixed());
}

TEST(StreamDepth, ReversalHistoryExpires)
{
    auto cfg = config();
    cfg.fallbackReversals = 2;
    cfg.fallbackWindow = 2;
    cfg.confirmWindows = 1;
    cfg.cooldownWindows = 0;
    StreamDepthControl c(cfg, 32);
    for (unsigned i = 0; i < 8; ++i) {
        window(c, 0, 0, 20);
        window(c, 0, 20, 0);
    }
    EXPECT_FALSE(c.fixed());
}

using gem5::prefetch::StreamDepthTrial;
using TrialMode = StreamDepthTrial::Mode;
using TrialAction = StreamDepthTrial::Action;

namespace
{
StreamDepthTrial::Config trialConfig()
{
    StreamDepthTrial::Config cfg;
    cfg.windows = 2;
    cfg.settle = 1;
    cfg.holdWindows = 3;
    return cfg;
}
void startTrial(StreamDepthTrial &c)
{
    c.observe(16, 100, 20); // Settle at fixed depth.
    EXPECT_EQ(c.depth(), 32);
    c.observe(16, 100, 20);
    EXPECT_EQ(c.depth(), 32); // Shadow proposal cannot issue yet.
    EXPECT_EQ(c.observe(16, 100, 20).action, TrialAction::Start);
    EXPECT_EQ(c.depth(), 16);
}
}

TEST(StreamDepthTrial, StartsFixedAndNeverTestsAnIdenticalProposal)
{
    StreamDepthTrial c(trialConfig(), 32);
    EXPECT_EQ(c.mode(), TrialMode::Fixed);
    for (unsigned i = 0; i < 20; ++i) {
        c.observe(32, 100, 20);
        EXPECT_EQ(c.depth(), 32);
        EXPECT_EQ(c.mode(), TrialMode::Fixed);
    }
    c.observe(16, 100, 20);
    c.observe(32, 100, 20); // Cancel unstable proposal and partial reference.
    EXPECT_EQ(c.observe(16, 100, 20).action, TrialAction::None);
    EXPECT_EQ(c.observe(16, 100, 20).action, TrialAction::Start);
}

TEST(StreamDepthTrial, AcceptsGainOnlyAfterReturningToFixedAndRechecks)
{
    StreamDepthTrial c(trialConfig(), 32);
    startTrial(c);
    c.observe(16, 999, 999); // Discard transient outcomes after switch.
    c.observe(16, 90, 18);
    EXPECT_EQ(c.observe(16, 90, 18).action, TrialAction::Bracket);
    EXPECT_EQ(c.depth(), 32);
    c.observe(16, 999, 999);
    c.observe(16, 100, 20);
    EXPECT_EQ(c.observe(16, 100, 20).action, TrialAction::Accept);
    EXPECT_EQ(c.depth(), 16);
    c.observe(32, 90, 18); // Proposal is held stable for the accepted lease.
    EXPECT_EQ(c.depth(), 16);
    c.observe(32, 90, 18);
    EXPECT_EQ(c.observe(32, 90, 18).action, TrialAction::LeaseEnd);
    EXPECT_EQ(c.depth(), 32);
}

TEST(StreamDepthTrial, LargeLossAbortsAndRepeatedFailuresLockFixed)
{
    StreamDepthTrial c(trialConfig(), 32);
    for (unsigned i = 0; i < 2; ++i) {
        startTrial(c);
        c.observe(16, 100, 20);
        c.observe(16, 120, 25);
        EXPECT_EQ(c.observe(16, 120, 25).action, TrialAction::EarlyReject);
        EXPECT_EQ(c.depth(), 32);
    }
    EXPECT_EQ(c.mode(), TrialMode::Locked);
    EXPECT_EQ(c.failures(), 2);
    for (unsigned i = 0; i < 20; ++i) {
        c.observe(16, 50, 5);
        EXPECT_EQ(c.depth(), 32);
        EXPECT_EQ(c.mode(), TrialMode::Locked);
    }
}

TEST(StreamDepthTrial, PhaseDriftOrMissGrowthCannotCountAsAWin)
{
    for (bool missGrowth : {false, true}) {
        StreamDepthTrial c(trialConfig(), 32);
        startTrial(c);
        c.observe(16, 90, 20);
        c.observe(16, 90, missGrowth ? 30 : 20);
        c.observe(16, 90, missGrowth ? 30 : 20);
        c.observe(16, 100, 20);
        c.observe(16, missGrowth ? 100 : 80, 20);
        EXPECT_EQ(c.observe(16, missGrowth ? 100 : 80, 20).action,
                  TrialAction::Reject);
        EXPECT_EQ(c.depth(), 32);
    }
}

TEST(StreamDepthTrial, ControllerFallbackOverridesAnActiveTrial)
{
    StreamDepthTrial c(trialConfig(), 32);
    startTrial(c);
    EXPECT_EQ(c.observe(32, 90, 18, true).action, TrialAction::ControllerFixed);
    EXPECT_EQ(c.depth(), 32);
    EXPECT_EQ(c.mode(), TrialMode::Locked);
}

TEST(StreamDepthTrial, ConfiguredInitialDepthAndSingleWindowPhases)
{
    auto cfg = trialConfig();
    cfg.windows = 1;
    cfg.settle = 0;
    cfg.gainPct = 2;
    cfg.lossPct = 10;
    cfg.missTolerancePct = 0;
    cfg.maxRejects = 1;
    cfg.holdWindows = 1;
    StreamDepthTrial c(cfg, 64);
    EXPECT_EQ(c.depth(), 64);
    EXPECT_EQ(c.observe(128, 100, 20).action, TrialAction::Start);
    EXPECT_EQ(c.depth(), 128);
    EXPECT_EQ(c.observe(128, 98, 20).action, TrialAction::Bracket);
    EXPECT_EQ(c.depth(), 64);
    EXPECT_EQ(c.observe(128, 100, 20).action, TrialAction::Accept);
    EXPECT_EQ(c.depth(), 128);
    EXPECT_EQ(c.observe(128, 98, 20).action, TrialAction::LeaseEnd);
    EXPECT_EQ(c.depth(), 64);
    c.observe(32, 100, 20);
    EXPECT_EQ(c.observe(32, 111, 20).action, TrialAction::EarlyReject);
    EXPECT_EQ(c.mode(), TrialMode::Locked);
    EXPECT_EQ(c.depth(), 64);
}

TEST(StreamDepthTrial, ConfiguredGainMarginRejectsInsufficientImprovement)
{
    auto cfg = trialConfig();
    cfg.windows = 1;
    cfg.settle = 0;
    cfg.gainPct = 2;
    StreamDepthTrial c(cfg, 64);
    c.observe(32, 100, 20);
    c.observe(32, 99, 20);
    EXPECT_EQ(c.observe(32, 100, 20).action, TrialAction::Reject);
    EXPECT_EQ(c.depth(), 64);
}
