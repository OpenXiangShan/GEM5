// SPDX-License-Identifier: BSD-3-Clause

#include <gtest/gtest.h>

#include <array>
#include <string>
#include <utility>
#include <vector>

#include "cpu/o3/decode_fusion_stats.hh"

namespace gem5
{
namespace o3
{
namespace
{

class DecodeFusionStatsTest : public ::testing::Test
{
  protected:
    statistics::Group decode{nullptr};
    DecodeFusionStats fusion{&decode};
    using Snapshot = std::vector<std::pair<std::string, uint64_t>>;

    void
    SetUp() override
    {
        for (auto *stat : decode.getStats())
            stat->enable();
    }

    Snapshot
    dump()
    {
        decode.preDumpStats();
        const auto *total = dynamic_cast<const statistics::ScalarInfo *>(
            decode.resolveStat("numFusedInsts"));
        const auto *types = dynamic_cast<const statistics::VectorInfo *>(
            decode.resolveStat("fusedInsts"));
        EXPECT_NE(total, nullptr);
        EXPECT_NE(types, nullptr);
        if (!total || !types)
            return {};

        EXPECT_EQ(types->size(), 128);
        EXPECT_EQ(types->total(), total->value());
        const auto &values = types->value();
        Snapshot result;
        for (size_t i = 0; i < values.size(); ++i) {
            const auto &name = types->subnames[i];
            if (values[i] == 0) {
                EXPECT_TRUE(name.empty()) << i;
            } else {
                EXPECT_EQ(i, result.size());
                EXPECT_FALSE(name.empty());
                result.emplace_back(name, values[i]);
            }
        }
        return result;
    }
};

TEST_F(DecodeFusionStatsTest, EqualTextAndInsertionOrder)
{
    const char a[] = "farld";
    const char b[] = "farld";
    ASSERT_NE(&a[0], &b[0]);
    fusion.record("low32");
    fusion.record(a);
    fusion.record(b);
    const Snapshot expected{{"farld", 2}, {"low32", 1}};
    EXPECT_EQ(dump(), expected);

    decode.resetStats();
    fusion.record(b);
    fusion.record(a);
    fusion.record("low32");
    EXPECT_EQ(dump(), expected);
}

TEST_F(DecodeFusionStatsTest, MissingMnemonics)
{
    fusion.record(nullptr);
    fusion.record("");
    fusion.record("low32");
    EXPECT_EQ(dump(), (Snapshot{{"<unknown>", 2}, {"low32", 1}}));
}

TEST_F(DecodeFusionStatsTest, CumulativeDumpsAndChangingWindows)
{
    fusion.record("low32");
    fusion.record("low16");
    EXPECT_EQ(dump(), (Snapshot{{"low16", 1}, {"low32", 1}}));
    fusion.record("low16");
    EXPECT_EQ(dump(), (Snapshot{{"low16", 2}, {"low32", 1}}));
    EXPECT_EQ(dump(), (Snapshot{{"low16", 2}, {"low32", 1}}));
    fusion.record("farld");
    EXPECT_EQ(dump(), (Snapshot{{"farld", 1}, {"low16", 2}, {"low32", 1}}));

    decode.resetStats();
    fusion.record("farld");
    EXPECT_EQ(dump(), (Snapshot{{"farld", 1}}));
    decode.resetStats();
    EXPECT_TRUE(dump().empty());
}

TEST_F(DecodeFusionStatsTest, ResetWithoutDump)
{
    fusion.record("low32");
    decode.resetStats();
    fusion.record("low16");
    EXPECT_EQ(dump(), (Snapshot{{"low16", 1}}));
}

TEST_F(DecodeFusionStatsTest, CapacityAndOverflow)
{
    std::array<std::string, 129> names;
    for (size_t i = 0; i < names.size(); ++i)
        names[i] = "type" + std::to_string(100 + i);

    Snapshot expected;
    for (size_t i = 0; i < 128; ++i) {
        fusion.record(names[i].c_str());
        expected.emplace_back(names[i], 1);
    }
    EXPECT_EQ(dump(), expected);
    fusion.record(names.back().c_str());
    fusion.record(names.back().c_str());
    expected.back() = {"__overflow__", 3};
    EXPECT_EQ(dump(), expected);
    EXPECT_EQ(dump(), expected);

    decode.resetStats();
    for (auto it = names.rbegin(); it != names.rend(); ++it)
        fusion.record(it->c_str());
    fusion.record(names.back().c_str());
    EXPECT_EQ(dump(), expected);
}

} // anonymous namespace
} // namespace o3
} // namespace gem5
