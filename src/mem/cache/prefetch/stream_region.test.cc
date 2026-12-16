#include <gtest/gtest.h>

#include <utility>
#include <vector>

#include "mem/cache/prefetch/stream_region.hh"

namespace gem5
{
namespace prefetch
{
namespace
{

using Regions = std::vector<std::pair<Addr, uint64_t>>;

struct StreamTargets
{
    std::vector<Addr> blocks;
    Regions regions;
};

StreamTargets
collect(Addr start, unsigned degree, bool allow_cross_region)
{
    StreamTargets targets;
    forEachStreamRegion(start, degree, 64, 1024, allow_cross_region,
        [&](Addr block) { targets.blocks.push_back(block); },
        [&](Addr region, uint64_t bits) {
            targets.regions.emplace_back(region, bits);
        });
    return targets;
}

TEST(StreamRegion, StopsAtFirstBoundaryForEachLevel)
{
    for (unsigned degree : {2, 4, 8}) {
        const auto targets = collect(0x13c0, degree, false);
        EXPECT_EQ(targets.blocks, std::vector<Addr>{0x13c0});
        EXPECT_EQ(targets.regions, (Regions{{4, 0x8000}}));
    }
}

TEST(StreamRegion, SplitsTargetsWhenEnabled)
{
    const auto targets = collect(0x1380, 4, true);
    EXPECT_EQ(targets.blocks,
              (std::vector<Addr>{0x1380, 0x13c0, 0x1400, 0x1440}));
    EXPECT_EQ(targets.regions, (Regions{{4, 0xc000}, {5, 0x0003}}));
}

TEST(StreamRegion, KeepsInRegionTargetsUpToBoundary)
{
    for (bool allow : {false, true}) {
        const auto targets = collect(0x1380, 2, allow);
        EXPECT_EQ(targets.blocks, (std::vector<Addr>{0x1380, 0x13c0}));
        EXPECT_EQ(targets.regions, (Regions{{4, 0xc000}}));
    }
}

} // anonymous namespace
} // namespace prefetch
} // namespace gem5
