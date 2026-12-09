#include <gtest/gtest.h>

#include "cpu/valuepred/oracle_mdp_helpers.hh"

using namespace gem5::valuepred;

TEST(OracleMDP, ByteOverlapMatchesExhaustiveByteSets)
{
    for (unsigned a = 0; a < 24; ++a)
        for (unsigned b = 0; b < 24; ++b)
            for (unsigned an = 1; an <= 8; ++an)
                for (unsigned bn = 1; bn <= 8; ++bn) {
                    bool overlap = false;
                    bool covers = true;
                    for (unsigned j = 0; j < bn; ++j) {
                        bool found = false;
                        for (unsigned i = 0; i < an; ++i)
                            found |= a + i == b + j;
                        overlap |= found;
                        covers &= found;
                    }
                    ASSERT_EQ(oracleOverlap(a, an, b, bn), overlap);
                    ASSERT_EQ(oracleCovers(a, an, b, bn), covers);
                }
}

TEST(OracleMDP, ScalarLoadExtensionAndFloatBoxing)
{
    EXPECT_EQ(oracleLoadValue(0x80, 1, false, false), 0xffffffffffffff80ULL);
    EXPECT_EQ(oracleLoadValue(0x80, 1, true, false), 0x80);
    EXPECT_EQ(oracleLoadValue(0x8000, 2, false, false), 0xffffffffffff8000ULL);
    EXPECT_EQ(oracleLoadValue(0x80000000, 4, false, false), 0xffffffff80000000ULL);
    EXPECT_EQ(oracleLoadValue(0xffffffff, 4, true, false), 0xffffffff);
    EXPECT_EQ(oracleLoadValue(0x3f800000, 4, false, true), 0xffffffff3f800000ULL);
    EXPECT_EQ(oracleLoadValue(0x123456789abcdef0, 8, false, true), 0x123456789abcdef0);
}
