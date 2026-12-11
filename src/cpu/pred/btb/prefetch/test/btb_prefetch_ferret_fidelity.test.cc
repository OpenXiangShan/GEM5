/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <utility>
#include <vector>

#include "cpu/pred/btb/prefetch/ferret.hh"
#include "cpu/pred/btb/prefetch/test/mock_btb_host.hh"

namespace gem5
{
namespace branch_prediction
{
namespace btb_pred
{
namespace test
{
namespace
{

class FerretFidelityTest : public testing::Test
{
  protected:
    static constexpr int MbtbSource = 3;
    static constexpr int AbtbSource = 2;

    static BTBEntry
    branch(Addr pc, Addr target)
    {
        BranchInfo info;
        info.pc = pc;
        info.target = target;
        info.size = 4;
        info.isDirect = true;
        BTBEntry entry(info);
        entry.source = MbtbSource;
        return entry;
    }

    static BTBEntry
    call(Addr pc)
    {
        auto entry = branch(pc, pc + 0x1000);
        entry.branch.isCall = true;
        entry.branch.size = 2;
        return entry;
    }

    void
    init(bool markov = false, bool modelBackingStore = true)
    {
        callbacks.hooks.curCycle = [&] { return cycle; };
        callbacks.hooks.wasMbtbBusyThisCycle = [&](ThreadID) { return busy; };
        callbacks.mbtbSource = MbtbSource;
        if (modelBackingStore) {
            callbacks.hooks.lookupMbtbNoSideEffect = [&](
                ThreadID, uint8_t, Addr pc) {
                probes.emplace_back(cycle, pc);
                const auto it = backing.find(pc);
                return it == backing.end() ? std::vector<BTBEntry>{} :
                    std::vector<BTBEntry>{it->second};
            };
        }
        callbacks.hooks.insertUbtbEntry = [&](ThreadID, uint8_t, Addr,
                                        const BTBEntry &entry) {
            l1Promotions.push_back(entry);
        };
        callbacks.hooks.insertMbtbEntry = [&](
            ThreadID, uint8_t, const BTBEntry &entry) {
            l2Promotions.push_back(entry);
        };
        plugin = markov ?
            TestPrefetcher<BaseBtbPrefetcher>(
                std::make_unique<MarkovBtbPrefetcher>(markovConfig)) :
            TestPrefetcher<BaseBtbPrefetcher>(
                std::make_unique<FerretBtbPrefetcher>(config));
        plugin.bind(callbacks);
    }

    void
    tick(uint64_t at, ThreadID tid = 0)
    {
        cycle = at;
        plugin->tick(tid);
    }

    void
    predict(Addr block, const BTBEntry &entry, bool taken = true,
            uint8_t asid = 0, ThreadID tid = 0, bool ubtbHit = false)
    {
        FullBTBPrediction pred;
        pred.bbStart = block;
        pred.btbEntries.push_back(entry);
        pred.btbEntries.back().taken = taken;
        plugin->onS3PredictionFinalized(tid, block, asid, pred, ubtbHit);
    }

    bool
    s1(Addr block, BTBEntry &entry, uint8_t asid = 0)
    {
        std::vector<BTBEntry> entries;
        bool supplied = false;
        plugin->onS1Lookup(0, block, asid, false, entries, supplied);
        if (supplied) {
            EXPECT_EQ(entries.size(), 1u);
            entry = entries.front();
        }
        return supplied;
    }

    void
    commit(Addr block, const BTBEntry &entry, bool taken = true,
           uint8_t asid = 0)
    {
        BranchOutcome outcome;
        outcome.branch.pc = entry.branch.pc;
        outcome.branch.target = entry.branch.target;
        outcome.branch.size = entry.branch.size;
        outcome.branch.isCond = entry.branch.isCond;
        outcome.branch.isDirect = entry.branch.isDirect;
        outcome.branch.isCall = entry.branch.isCall;
        outcome.branch.isReturn = entry.branch.isReturn;
        outcome.taken = taken;
        outcome.ftqId = ++ftqId;
        plugin->onCommitBlock(0, ftqId, block, asid, {outcome});
    }

    void
    trainAlt(const BTBEntry &entry, uint8_t asid = 0)
    {
        commit(entry.branch.pc, entry, true, asid);
        commit(entry.branch.pc, entry, false, asid);
    }

    FerretBtbPrefetcher::Config config;
    MarkovBtbPrefetcher::Config markovConfig;

    MockBtbHost callbacks;
    TestPrefetcher<BaseBtbPrefetcher> plugin;
    std::map<Addr, BTBEntry> backing;
    std::vector<std::pair<uint64_t, Addr>> probes;
    std::vector<BTBEntry> l1Promotions;
    std::vector<BTBEntry> l2Promotions;
    uint64_t cycle = 0;
    FetchTargetId ftqId = 0;
    bool busy = false;
};

TEST_F(FerretFidelityTest, DemandPrioritySinglePortAndPipelinedCompletion)
{
    ASSERT_EQ(config.mbtbLatencyCycles, 3u);
    init();
    backing[0x102] = branch(0x104, 0x900);
    backing[0x142] = branch(0x144, 0xa00);
    backing[0x182] = branch(0x184, 0xb00);
    predict(0x100, call(0x100));
    predict(0x140, call(0x140), true, 0, 1);
    predict(0x180, call(0x180));

    busy = true;
    tick(1);
    tick(1, 1);
    EXPECT_TRUE(probes.empty());

    busy = false;
    tick(2);
    tick(2);
    tick(2, 1);
    ASSERT_EQ(probes.size(), 1u);
    EXPECT_EQ(probes.front().second, 0x102u);
    tick(3, 1);
    ASSERT_EQ(probes.size(), 2u);
    EXPECT_EQ(probes.back().second, 0x142u);

    busy = true;
    tick(4);
    BTBEntry entry;
    EXPECT_FALSE(s1(0x102, entry));
    tick(5);
    ASSERT_TRUE(s1(0x102, entry));
    EXPECT_EQ(entry.branch.pc, 0x104u);
    EXPECT_EQ(probes.size(), 2u);

    busy = false;
    tick(6);
    ASSERT_EQ(probes.size(), 3u);
    EXPECT_EQ(probes.back().second, 0x182u);
}

TEST_F(FerretFidelityTest, OnlyNativeMbtbHitCanInitiateChain)
{
    init();
    auto root = call(0x100);
    root.source = AbtbSource;
    predict(0x100, root);
    tick(1);
    EXPECT_TRUE(probes.empty());

    root.source = MbtbSource;
    predict(0x100, root, true, 0, 0, true);
    tick(2);
    EXPECT_TRUE(probes.empty());

    predict(0x100, root);
    tick(3);
    ASSERT_EQ(probes.size(), 1u);
    EXPECT_EQ(probes.front().second, 0x102u);
}

TEST_F(FerretFidelityTest, NativeLookupIdentifiesSourceWithoutCallback)
{
    init();
    callbacks.mbtbSource = -1;
    plugin.bind(callbacks);
    std::vector<BTBEntry> native;
    plugin->onS3Lookup(0, 0x100, 0, native);
    auto root = call(0x100);
    root.source = AbtbSource;
    predict(0x100, root);
    tick(1);
    EXPECT_TRUE(probes.empty());

    native = {call(0x100)};
    plugin->onS3Lookup(0, 0x100, 0, native);
    predict(0x100, native.front());
    tick(2);
    ASSERT_EQ(probes.size(), 1u);
    EXPECT_EQ(probes.front().second, 0x102u);
}

TEST_F(FerretFidelityTest, AlternateAndCompressedCallPathsShareChainBudget)
{
    ASSERT_EQ(config.chain.maxLen, 14u);
    init();
    auto root = branch(0x100, 0x800);
    root.branch.isCond = true;
    root.branch.size = 2;
    trainAlt(root);
    auto fork = branch(0x104, 0x200);
    fork.branch.isCond = true;
    trainAlt(fork);
    backing[0x102] = fork;

    // The fork queues both arms. A return terminates its own arm.
    auto ret = branch(0x108, 0);
    ret.branch.isReturn = true;
    backing[0x108] = ret;
    for (Addr pc = 0x200; pc < 0xc00; pc += 0x40) {
        backing[pc] = branch(pc, pc + 0x40);
    }

    predict(0x100, root);
    for (unsigned at = 1; at < 100; ++at) {
        tick(at);
    }
    ASSERT_EQ(probes.size(), 14u);
    EXPECT_EQ(probes[0].second, 0x102u);
    EXPECT_EQ(probes[1].second, 0x200u);
    EXPECT_EQ(probes[2].second, 0x108u);
    EXPECT_EQ(plugin->getStats().chainSteps, 14u);

    const auto rootCall = call(0xc00);
    predict(0xc00, rootCall);
    tick(100);
    ASSERT_EQ(probes.size(), 15u);
    EXPECT_EQ(probes.back().second, rootCall.branch.pc + rootCall.branch.size);
}

TEST_F(FerretFidelityTest, AltHistoryIsScopedByAsidAndInvalidation)
{
    init();
    auto root = branch(0x100, 0x900);
    root.branch.isCond = true;
    commit(0x100, root, true, 1);
    commit(0x100, root, false, 2);
    predict(0x100, root, true, 1);
    predict(0x100, root, true, 2);
    tick(1);
    EXPECT_TRUE(probes.empty());

    commit(0x100, root, false, 1);
    predict(0x100, root, true, 1);
    plugin->onInvalidateFalseBranch(0, 1, root.branch.pc);
    predict(0x100, root, true, 1);
    tick(2);
    EXPECT_TRUE(probes.empty());
    EXPECT_EQ(plugin->getStats().chainInits, 1u);
}

TEST_F(FerretFidelityTest, FalseBranchPurgesQueuedPendingAndReadyEntries)
{
    init();
    backing[0x102] = branch(0x104, 0);
    backing[0x142] = branch(0x144, 0);
    backing[0x182] = branch(0x184, 0);
    for (auto &[pc, entry] : backing) {
        entry.branch.isReturn = true;
    }
    predict(0x100, call(0x100));
    predict(0x140, call(0x140));
    predict(0x180, call(0x180), true, 7);

    tick(1);
    tick(2);
    busy = true;
    tick(4);
    ASSERT_EQ(plugin->getStats().sideBufferInserts, 1u);
    plugin->onInvalidateFalseBranch(0, 0, 0x104);
    plugin->onInvalidateFalseBranch(0, 0, 0x144);
    plugin->onInvalidateFalseBranch(0, 0, 0x184);
    plugin->onInvalidateFalseBranch(0, 7, 0x184);
    busy = false;
    tick(5);

    EXPECT_EQ(plugin->getStats().falseBranchesInvalidated, 3u);
    EXPECT_EQ(plugin->getStats().sideBufferInserts, 1u);
    EXPECT_EQ(probes.size(), 2u);
    BTBEntry entry;
    EXPECT_FALSE(s1(0x102, entry));
    EXPECT_FALSE(s1(0x142, entry));
    EXPECT_FALSE(s1(0x182, entry, 7));
}

TEST_F(FerretFidelityTest, PromotedEntryShadowsUntilFalseBranchInvalidation)
{
    init();
    auto target = branch(0x104, 0);
    target.branch.isReturn = true;
    backing[0x102] = target;
    predict(0x100, call(0x100));
    tick(1);
    tick(4);
    BTBEntry entry;
    ASSERT_TRUE(s1(0x102, entry));
    ASSERT_EQ(l1Promotions.size(), 1u);

    predict(0x100, call(0x100));
    tick(5);
    EXPECT_EQ(probes.size(), 1u);
    plugin->onInvalidateFalseBranch(0, 0, target.branch.pc);
    predict(0x100, call(0x100));
    tick(6);
    EXPECT_EQ(probes.size(), 2u);
}

TEST_F(FerretFidelityTest, DemandHitAndCommitSynchronizeShadow)
{
    init();
    const auto target = branch(0x104, 0x800);
    callbacks.hooks.lookupUbtbNoSideEffect = [&](
        ThreadID, uint8_t, Addr block) {
        return block == 0x142 ? branch(0x144, 0x800) : BTBEntry{};
    };
    plugin.bind(callbacks);
    commit(0x142, branch(0x144, 0x800));
    callbacks.hooks.lookupUbtbNoSideEffect = {};
    plugin.bind(callbacks);

    bool supplied = false;
    std::vector<BTBEntry> native{target};
    plugin->onS1Lookup(0, 0x102, 0, true, native, supplied);
    EXPECT_FALSE(supplied);
    predict(0x100, call(0x100));
    predict(0x140, call(0x140));
    tick(1);
    EXPECT_TRUE(probes.empty());
    EXPECT_EQ(plugin->getStats().redundantArrivals, 2u);
}

TEST_F(FerretFidelityTest, MarkovFetchesFreshPayloadAndPromotesOnlyToUbtb)
{
    ASSERT_EQ(markovConfig.transition.targetLevel, "ubtb");
    markovConfig.transition.lookback = 1;
    init(true);
    EXPECT_FALSE(plugin->shouldBypassEarlyFastTrain());
    const auto from = branch(0x104, 0x200);
    const auto to = branch(0x208, 0x300);
    predict(0x100, from);
    tick(1);
    EXPECT_TRUE(probes.empty());

    commit(0x100, from);
    commit(0x200, to);
    backing[0x200] = to;
    backing[0x200].branch.target = 0x900;
    predict(0x100, from, true, 0, 0, true);
    tick(2);
    EXPECT_TRUE(probes.empty());
    predict(0x100, from);

    busy = true;
    tick(3);
    EXPECT_TRUE(probes.empty());
    busy = false;
    tick(4);
    tick(4);
    ASSERT_EQ(probes.size(), 1u);
    EXPECT_EQ(probes.front().second, 0x200u);

    // Keep the issue-time data even if the backing entry changes in flight.
    backing[0x200].branch.target = 0xa00;
    tick(6);
    BTBEntry entry;
    EXPECT_FALSE(s1(0x200, entry));
    busy = true;
    tick(7);
    std::vector<BTBEntry> s3;
    plugin->onS3Lookup(0, 0x200, 0, s3);
    EXPECT_TRUE(s3.empty());
    ASSERT_TRUE(s1(0x200, entry));
    EXPECT_EQ(entry.branch.target, 0x900u);
    ASSERT_EQ(l1Promotions.size(), 1u);
    EXPECT_EQ(l1Promotions.front().branch.target, 0x900u);
    EXPECT_TRUE(l2Promotions.empty());
}

TEST_F(FerretFidelityTest, MarkovLookbackSurvivesWrongPathAndSquash)
{
    ASSERT_EQ(markovConfig.transition.lookback, 4u);
    init(true);
    callbacks.hooks.getThreadFullAsid = [](ThreadID) { return 0x11; };
    plugin.bind(callbacks);
    const auto from = branch(0x104, 0x200);
    commit(0x100, from);
    for (const Addr block : {0x200, 0x300, 0x400}) {
        commit(block, branch(block + 4, block + 0x100));
    }
    EXPECT_EQ(plugin->getStats().backingStoreWrites, 0u);

    FullBTBPrediction wrongPred;
    wrongPred.btbEntries.push_back(branch(0x704, 0x800));
    plugin->onFtqEnqueue(0, 5, 0x700, 0x22, wrongPred, false, false);
    std::vector<BTBEntry> wrong{branch(0x704, 0x800)};
    plugin->onS3Lookup(0, 0x700, 0, wrong);
    predict(0x700, wrong.front());
    plugin->onSquash(0, 4, 0x500);

    backing[0x500] = branch(0x504, 0x900);
    commit(0x500, backing[0x500]);
    predict(0x700, wrong.front());
    tick(1);
    EXPECT_TRUE(probes.empty());
    predict(0x100, from);
    tick(2);
    ASSERT_EQ(probes.size(), 1u);
    EXPECT_EQ(probes.front().second, 0x500u);
    EXPECT_EQ(plugin->getStats().backingStoreWrites, 1u);
}

TEST_F(FerretFidelityTest, MarkovQueuesHigherFrequencySuccessorFirst)
{
    markovConfig.transition.lookback = 1;
    init(true);
    const auto root = branch(0x104, 0x200);
    commit(0x100, root);
    commit(0x200, branch(0x204, 0x100));

    for (unsigned repeat = 0; repeat < 5; ++repeat) {
        commit(0x100, root);
        commit(0x300, branch(0x304, 0x100));
    }

    predict(0x100, root);
    tick(1);
    tick(2);
    ASSERT_EQ(probes.size(), 2u);
    EXPECT_EQ(probes[0].second, 0x300u);
    EXPECT_EQ(probes[1].second, 0x200u);
}

TEST_F(FerretFidelityTest, ExplicitMbtbAblationSuppliesLegacyS3Payload)
{
    markovConfig.transition.targetLevel = "mbtb";
    init(true, false);
    EXPECT_TRUE(plugin->shouldBypassEarlyFastTrain());
    const auto from = branch(0x104, 0x200);
    const auto to = branch(0x204, 0x900);
    commit(0x100, from);
    commit(0x200, to);

    std::vector<BTBEntry> pred;
    plugin->onS3Lookup(0, 0x100, 0, pred);
    EXPECT_TRUE(pred.empty());
    bool supplied = true;
    plugin->onS1Lookup(0, 0x200, 0, false, pred, supplied);
    EXPECT_FALSE(supplied);
    EXPECT_EQ(plugin->getStats().lookupsS1, 0u);
    EXPECT_EQ(plugin->getStats().hitsS1, 0u);
    EXPECT_EQ(plugin->getStats().promotionsToUbtb, 0u);
    plugin->onS3Lookup(0, 0x200, 0, pred);
    ASSERT_EQ(pred.size(), 1u);
    EXPECT_EQ(pred.front().branch.target, to.branch.target);
    EXPECT_EQ(l2Promotions.size(), 1u);
}

TEST_F(FerretFidelityTest, PaperStorageFormula)
{
    init();
    EXPECT_EQ(plugin->computeStorageBytes(), 288u + 52u + 6u + 240u);
    EXPECT_GT(plugin->computeAuxAdaptationBytes(), 0u);

    init(true);
    constexpr uint64_t tableBytes = 512 * 4 * (16 + 2 * (64 + 2)) / 8;
    EXPECT_EQ(plugin->computeStorageBytes(), tableBytes + 32 * 9 + 8 * 6);
}

} // namespace
} // namespace test
} // namespace btb_pred
} // namespace branch_prediction
} // namespace gem5
