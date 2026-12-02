#include <gtest/gtest.h>

#include "cpu/pred/btb/h2p_table.hh"

namespace gem5::branch_prediction::btb_pred::test
{

TEST(H2PTableTest, TrainingAndAgingCrossH2PThreshold)
{
    H2PTable table;
    const Addr pc = 0x1000;
    EXPECT_FALSE(table.lookup(pc).h2p);
    table.trainMispred(pc);
    table.trainMispred(pc);
    EXPECT_FALSE(table.lookup(pc).h2p);
    table.trainMispred(pc);
    EXPECT_TRUE(table.lookup(pc).h2p);
    table.age();
    EXPECT_FALSE(table.lookup(pc).h2p);
}

} // namespace gem5::branch_prediction::btb_pred::test
