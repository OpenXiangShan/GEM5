#include <gtest/gtest.h>

#include <sstream>
#include <string>

#include "cpu/o3/smt_progress.hh"

namespace gem5
{
namespace o3
{

TEST(SmtProgress, RepeatedDumpsAndReset)
{
    std::ostringstream out;
    SmtProgressSampler sampler(3, out);
    const auto header = out.str();
    sampler.tick({2, 0}, {true, true});
    sampler.dump();
    sampler.dump();
    EXPECT_EQ(out.str(), header + "0,0,0,1,1,2,0,2,0,1,1,1,0,1,1\n");
    sampler.tick({2, 1}, {true, true});
    sampler.tick({3, 1}, {true, false});
    sampler.dump();
    sampler.tick({5, 2}, {true, true});
    sampler.dump();
    sampler.reset();
    sampler.tick({1, 0}, {true, true});
    sampler.dump();
    EXPECT_EQ(out.str(), header +
              "0,0,0,3,3,3,1,3,1,3,2,2,1,1,0\n"
              "0,1,3,4,1,2,1,5,2,1,1,1,0,0,1\n"
              "1,0,0,1,1,1,0,1,0,1,1,1,0,1,1\n");
}

TEST(SmtProgress, SkippedCyclesCrossWindows)
{
    std::ostringstream out;
    SmtProgressSampler sampler(4, out);
    const auto header = out.str();
    sampler.tick({1, 2}, {true, true});
    sampler.idle(9);
    sampler.tick({1, 3}, {false, true});
    sampler.dump();
    EXPECT_EQ(out.str(), header +
              "0,0,0,4,4,1,2,1,2,1,1,1,0,0,0\n"
              "0,1,4,8,4,0,0,1,2,0,0,0,0,0,0\n"
              "0,2,8,11,3,0,1,1,3,0,1,0,0,0,1\n");
}

} // namespace o3
} // namespace gem5
