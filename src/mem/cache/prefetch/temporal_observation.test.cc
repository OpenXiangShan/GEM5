#include <gtest/gtest.h>

#include "enums/PrefetchSourceType.hh"
#include "mem/cache/prefetch/temporal_observation.hh"

namespace
{
using Table = gem5::prefetch::temporal_observation::PfqObservationTable;

constexpr uint8_t
sourceCode(gem5::enums::PrefetchSourceType source)
{
    return uint8_t(source);
}

constexpr uint8_t TpSource = sourceCode(gem5::enums::PrefetchSourceType::TP);
constexpr uint8_t Tpl2Source =
    sourceCode(gem5::enums::PrefetchSourceType::TPL2);
} // namespace

TEST(TemporalObservation, SeparatesSourcesAndKeepsCrossRoiResidency)
{
    Table table;
    ASSERT_TRUE(table.enqueue(11, TpSource, 100));
    ASSERT_TRUE(table.enqueue(12, Tpl2Source, 90));
    EXPECT_EQ(table.occupancy(), 2U);

    const auto l1d = table.dequeue(11, TpSource, 100);
    ASSERT_TRUE(l1d);
    EXPECT_EQ(*l1d, 0U);

    // The table has no ROI reset hook: an entry enqueued before a stats reset
    // retains its original timestamp and is charged at its actual pop cycle.
    const auto tpl2 = table.dequeue(12, Tpl2Source, 250);
    ASSERT_TRUE(tpl2);
    EXPECT_EQ(*tpl2, 160U);
    EXPECT_FALSE(table.dequeue(11, TpSource, 101));
    EXPECT_FALSE(table.dequeue(12, Tpl2Source, 251));
    EXPECT_EQ(table.occupancy(), 0U);
}

TEST(TemporalObservation, DropClearsOnlyTheMatchingObservation)
{
    Table table;
    ASSERT_TRUE(table.enqueue(7, TpSource, 20));
    ASSERT_TRUE(table.enqueue(8, Tpl2Source, 25));

    EXPECT_TRUE(table.remove(7, TpSource));
    EXPECT_FALSE(table.remove(7, TpSource));
    EXPECT_FALSE(table.dequeue(7, TpSource, 40));
    EXPECT_EQ(table.occupancy(), 1U);

    const auto tpl2 = table.dequeue(8, Tpl2Source, 45);
    ASSERT_TRUE(tpl2);
    EXPECT_EQ(*tpl2, 20U);
}

TEST(TemporalObservation, FullTablePreservesExistingSamples)
{
    Table table;
    for (unsigned i = 0;
         i < gem5::prefetch::temporal_observation::PfqObservationSlots;
         ++i)
        ASSERT_TRUE(table.enqueue(100 + i, TpSource, i));
    EXPECT_EQ(table.occupancy(),
              gem5::prefetch::temporal_observation::PfqObservationSlots);

    EXPECT_FALSE(table.enqueue(999, Tpl2Source, 1000));
    EXPECT_EQ(table.occupancy(),
              gem5::prefetch::temporal_observation::PfqObservationSlots);

    const auto first = table.dequeue(100, TpSource, 10);
    ASSERT_TRUE(first);
    EXPECT_EQ(*first, 10U);
    EXPECT_TRUE(table.enqueue(999, Tpl2Source, 1000));
    const auto last = table.dequeue(999, Tpl2Source, 1025);
    ASSERT_TRUE(last);
    EXPECT_EQ(*last, 25U);
}

TEST(TemporalObservation, PruneReclaimsOnlyMissingEntries)
{
    Table table;
    ASSERT_TRUE(table.enqueue(1, TpSource, 10));
    ASSERT_TRUE(table.enqueue(2, Tpl2Source, 20));

    EXPECT_EQ(table.prune([](const auto &entry) {
        return entry.candidateId == 2;
    }), 1U);
    EXPECT_EQ(table.occupancy(), 1U);
    EXPECT_FALSE(table.dequeue(1, TpSource, 30));
    const auto kept = table.dequeue(2, Tpl2Source, 35);
    ASSERT_TRUE(kept);
    EXPECT_EQ(*kept, 15U);
}
