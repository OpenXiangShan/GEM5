/*
 * Copyright (c) 2026 XiangShan
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include <gtest/gtest.h>

#include <array>

#include "mem/cache/cache_blk.hh"
#include "mem/cache/replacement_policies/lru_rp.hh"
#include "params/LRURP.hh"
#include "sim/cur_tick.hh"

using namespace gem5;

namespace
{

class CleanFirstLRUTest : public ::testing::Test
{
  protected:
    Tick tick = 0;
    Tick *oldTick = nullptr;
    std::array<CacheBlk, 4> blocks;

    void
    SetUp() override
    {
        oldTick = Gem5Internal::_curTickPtr;
        Gem5Internal::_curTickPtr = &tick;
    }

    void
    TearDown() override
    {
        Gem5Internal::_curTickPtr = oldTick;
    }

    void
    checkVictim(bool clean_first, unsigned dirty_mask, unsigned expected)
    {
        LRURPParams params{};
        params.name = "lru";
        params.eventq_index = 0;
        params.clean_first = clean_first;
        replacement_policy::LRU policy(params);
        for (unsigned i = 0; i < blocks.size(); ++i) {
            blocks[i].replacementData = policy.instantiateEntry();
            tick = i + 1;
            blocks[i].insert(i, false);
            policy.reset(blocks[i].replacementData);
            if (dirty_mask & (1U << i)) {
                blocks[i].setCoherenceBits(CacheBlk::DirtyBit);
            }
        }
        // Candidate order differs from age order.
        EXPECT_EQ(policy.getVictim(
            {&blocks[3], &blocks[1], &blocks[0], &blocks[2]}),
            &blocks[expected]);
    }
};

TEST_F(CleanFirstLRUTest, RejectsNonCacheCandidates)
{
    LRURPParams params{};
    params.name = "lru";
    params.eventq_index = 0;
    params.clean_first = true;
    replacement_policy::LRU policy(params);
    ReplaceableEntry other;
    EXPECT_ANY_THROW(policy.getVictim({&other}));
    EXPECT_ANY_THROW(policy.getVictim({&blocks[0], &other}));
}

TEST_F(CleanFirstLRUTest, DisabledEvictsOldestRegardlessOfDirtyBit)
{
    checkVictim(false, 0b0001, 0);
}

TEST_F(CleanFirstLRUTest, PrefersOldestCleanOverOlderDirty)
{
    checkVictim(true, 0b0011, 2);
}

TEST_F(CleanFirstLRUTest, AllDirtyFallsBackToOldest)
{
    checkVictim(true, 0b1111, 0);
}

TEST_F(CleanFirstLRUTest, AllCleanEvictsOldest)
{
    checkVictim(true, 0b0000, 0);
}

} // anonymous namespace
