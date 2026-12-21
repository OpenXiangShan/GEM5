#include <gtest/gtest.h>

#include "mem/cache/prefetch/temporal_logic.hh"

using namespace gem5::prefetch::temporal;

TEST(TemporalConfidence, SeparateNearbyGapLoadsAndKeepFeedbackLocal)
{
    Engine engine;
    const std::array<uint64_t, 9> pcs = {
        0x12ec0, 0x12ec8, 0x12ed4, 0x12ee2, 0x12ee4, 0x12ee6, 0x12ef8,
        0x12f4e, 0x26c8}; // Same set or same tag as the first load.
    const std::array<unsigned, 9> sets = {46, 42, 36, 63, 60, 61, 50, 46, 26};
    for (unsigned i = 0; i < pcs.size(); ++i) {
        const auto hash = hashPC(pcs[i]);
        if (i < 7) {
            ASSERT_EQ(placementPC(hash) & (Engine::CONF_SETS - 1), 10);
        }
        EXPECT_EQ(Engine::confidenceSet(hash), sets[i]);
        engine.mark(pcs[i], 0, 1);
        engine.issued(pcs[i], 0, 1);
    }
    engine.useful(pcs[0], 0);
    for (unsigned i = 0; i < pcs.size(); ++i) {
        const auto hash = hashPC(pcs[i]);
        const auto entry = engine.confidenceForHash(hash, 0);
        ASSERT_TRUE(entry);
        EXPECT_EQ(entry->issue, i == 0 ? 32 : 31);
        EXPECT_FALSE(engine.confidenceForHash(hash, 1));
    }
}

TEST(TemporalAccuracy, ExactBoundaryAndCooldown)
{
    AccuracyMonitor monitor(true, 1000, 800, 100000);
    // Match TPMonitorTest: a healthy window with 799 unused lines.
    for (unsigned i = 0; i < 999; ++i)
        EXPECT_EQ(monitor.observe(i, i < 201), AccuracyMonitor::None);
    EXPECT_EQ(monitor.observe(999, false), AccuracyMonitor::Healthy);
    // The 800th unused line arrives early. Wait for the last outcome.
    for (unsigned i = 0; i < 999; ++i)
        EXPECT_EQ(monitor.observe(1000 + i, i >= 800), AccuracyMonitor::None);
    EXPECT_FALSE(monitor.paused(1998));
    EXPECT_EQ(monitor.observe(1999, true), AccuracyMonitor::Disable);
    EXPECT_TRUE(monitor.paused(1999));
    EXPECT_EQ(monitor.pausedCycles(2008), 9);
    EXPECT_TRUE(monitor.paused(101998));
    EXPECT_EQ(monitor.observe(101998, false), AccuracyMonitor::None);
    EXPECT_FALSE(monitor.paused(101999));
    EXPECT_EQ(monitor.pausedCycles(102000), 100000);
    for (unsigned i = 0; i < 999; ++i)
        EXPECT_EQ(monitor.observe(101999 + i, false), AccuracyMonitor::None);
    EXPECT_EQ(monitor.observe(102998, false), AccuracyMonitor::Disable);
}

TEST(TemporalAccuracy, DisabledAndInvalidParameters)
{
    AccuracyMonitor monitor(false, 4, 3, 10);
    for (unsigned i = 0; i < 16; ++i) {
        EXPECT_EQ(monitor.observe(i, false), AccuracyMonitor::None);
        EXPECT_FALSE(monitor.paused(i));
    }
    EXPECT_THROW(AccuracyMonitor(true, 4, 5, 10), std::invalid_argument);
    EXPECT_THROW(AccuracyMonitor(true, 4, 3, 0), std::invalid_argument);
}
