// Copyright (c) 2026 Institute of Computing Technology, CAS
// SPDX-License-Identifier: BSD-3-Clause

#include <gtest/gtest.h>

#include <array>
#include <functional>

#include "mem/cache/replacement_policies/leeway_rp.hh"
#include "params/LeewayRP.hh"
#include "sim/eventq.hh"

namespace gem5
{
namespace replacement_policy
{
namespace
{

LeewayRPParams
testParams()
{
    LeewayRPParams p;
    p.name = "leeway_test";
    p.eventq_index = 0;
    p.enable_bypass = false;
    p.l1_copy_protection = true;
    return p;
}

double
stat(const Leeway &policy, const std::string &name)
{
    const auto *info = dynamic_cast<const statistics::ScalarInfo *>(
        policy.resolveStat(name));
    EXPECT_NE(info, nullptr);
    return info ? info->value() : -1;
}

class LeewayTest : public ::testing::Test
{
  protected:
    static constexpr unsigned NumWays = 4;
    std::array<std::array<ReplaceableEntry, NumWays>, 2> entries;
    std::array<ReplacementCandidates, 2> candidates;
    RequestPtr request;
    std::unique_ptr<Packet> prefetch;

    void SetUp() override
    {
        curEventQueue(getEventQueue(0));
        request = std::make_shared<Request>(0x1000, 64, 0, 0);
        prefetch = std::make_unique<Packet>(request, MemCmd::HardPFResp);
    }

    void bind(Leeway &policy)
    {
        policy.bindCache(entries.size(), NumWays);
        for (unsigned set = 0; set < entries.size(); ++set) {
            for (unsigned way = 0; way < NumWays; ++way) {
                auto &entry = entries[set][way];
                entry.setPosition(set, way);
                entry.replacementData = policy.instantiateEntry();
                policy.bindEntry(entry);
                candidates[set].push_back(&entry);
            }
        }
    }

    void trainNoReusePrefetchSignature(Leeway &policy)
    {
        auto &sample = entries[0][0].replacementData;
        policy.reset(sample, prefetch.get());
        policy.observeEviction(sample);
        policy.invalidate(sample);

        for (auto &entry : entries[1])
            policy.reset(entry.replacementData, prefetch.get());
    }
};

TEST_F(LeewayTest, InvalidBeforeLruAndWritebackDoesNotPromote)
{
    Leeway policy(testParams());
    bind(policy);
    Packet writeback(request, MemCmd::WritebackDirty);
    for (auto *entry : candidates[0]) {
        EXPECT_EQ(policy.getVictim(candidates[0]), entry);
        policy.reset(entry->replacementData);
    }

    auto &oldest = entries[0][0].replacementData;
    policy.touch(oldest, &writeback);
    EXPECT_EQ(policy.getVictim(candidates[0]), &entries[0][0]);
    policy.touch(oldest);
    EXPECT_EQ(policy.getVictim(candidates[0]), &entries[0][1]);

    auto &middle = entries[0][2].replacementData;
    policy.invalidate(middle);
    EXPECT_EQ(policy.getVictim(candidates[0]), &entries[0][2]);
    policy.reset(middle);
    EXPECT_EQ(policy.getVictim(candidates[0]), &entries[0][1]);
}

TEST_F(LeewayTest, CommittedEvictionTrainsBopAndReuseExtendsPrediction)
{
    Leeway policy(testParams());
    bind(policy);
    auto &sample = entries[0][0].replacementData;
    auto &predicted_dead = entries[1][2].replacementData;
    policy.reset(sample, prefetch.get());
    policy.invalidate(sample);

    for (unsigned way = 0; way < NumWays; ++way) {
        auto &data = entries[1][way].replacementData;
        if (way == 2)
            policy.reset(data, prefetch.get());
        else
            policy.reset(data);
    }
    EXPECT_EQ(policy.getVictim(candidates[1]), &entries[1][0]);

    policy.reset(sample, prefetch.get());
    policy.observeEviction(sample);
    policy.invalidate(sample);
    policy.invalidate(predicted_dead);
    policy.reset(predicted_dead, prefetch.get());
    EXPECT_EQ(policy.getVictim(candidates[1]), &entries[1][2]);

    policy.touch(predicted_dead, prefetch.get());
    EXPECT_EQ(policy.getVictim(candidates[1]), &entries[1][0]);
}

TEST_F(LeewayTest, MergedDemandDoesNotUseThePrefetchSignature)
{
    Leeway policy(testParams());
    bind(policy);
    auto &sample = entries[0][0].replacementData;
    policy.reset(sample, prefetch.get());
    policy.observeEviction(sample);
    policy.invalidate(sample);

    for (auto *entry : candidates[1])
        policy.reset(entry->replacementData);

    auto &merged = entries[1][2].replacementData;
    request->setPC(0);
    prefetch->setSamplerDemand();
    policy.invalidate(merged);
    policy.reset(merged, prefetch.get());
    EXPECT_EQ(policy.getVictim(candidates[1]), &entries[1][0]);
}

TEST_F(LeewayTest, L1ResidentDeadCandidateIsSkipped)
{
    Leeway policy(testParams());
    bind(policy);
    trainNoReusePrefetchSignature(policy);

    unsigned probes = 0;
    policy.setL1CopyProbe([&probes](const ReplaceableEntry *candidate) {
        ++probes;
        return candidate->getSet() == 1 && candidate->getWay() == 0;
    });

    EXPECT_EQ(policy.getVictim(candidates[1]), &entries[1][1]);
    EXPECT_EQ(probes, NumWays);
    EXPECT_EQ(stat(policy, "l1CopyChecks"), NumWays);
    EXPECT_EQ(stat(policy, "l1CopyProtectedDead"), 1);
    EXPECT_EQ(stat(policy, "deadVictims"), 1);
    EXPECT_EQ(stat(policy, "l1CopyLruFallbacks"), 0);
}

TEST_F(LeewayTest, AllL1ResidentDeadCandidatesFallBackToLru)
{
    Leeway policy(testParams());
    bind(policy);
    trainNoReusePrefetchSignature(policy);
    policy.setL1CopyProbe([](const ReplaceableEntry *candidate) {
        return candidate->getSet() == 1;
    });

    EXPECT_EQ(policy.getVictim(candidates[1]), &entries[1][0]);
    EXPECT_EQ(stat(policy, "l1CopyChecks"), NumWays);
    EXPECT_EQ(stat(policy, "l1CopyProtectedDead"), NumWays);
    EXPECT_EQ(stat(policy, "lruVictims"), 1);
    EXPECT_EQ(stat(policy, "l1CopyLruFallbacks"), 1);
}

} // anonymous namespace
} // namespace replacement_policy
} // namespace gem5
