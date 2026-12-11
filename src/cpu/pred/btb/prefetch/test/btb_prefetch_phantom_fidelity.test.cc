/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <iterator>
#include <vector>

#include "cpu/pred/btb/prefetch/phantom.hh"
#include "cpu/pred/btb/prefetch/test/mock_btb_host.hh"

namespace gem5::branch_prediction::btb_pred::test
{
namespace
{

constexpr Addr TRAIN_PC = 0x80500004;
constexpr Addr STRIDE = 0x200;

class PhantomFidelityTest : public ::testing::Test
{
  protected:
    struct Request
    {
        ThreadID tid;
        uint32_t index;
        uint64_t id;
    };

    struct Line
    {
        uint32_t index;
        uint8_t bytes[64];
    };

    void
    start(bool bindRead = true)
    {
        plugin = TestPrefetcher<PhantomBtbPrefetcher>(
            std::make_unique<PhantomBtbPrefetcher>(cfg));
        cb.hooks.curCycle = [&] { return cycle; };
        cb.hooks.getThreadFullAsid = [&](ThreadID) { return asid; };
        if (bindRead) {
            plugin->setTestL2([&](ThreadID tid, uint32_t index, uint64_t id,
                                  const uint8_t *payload) {
                if (payload) {
                    lines.push_back({index, {}});
                    std::copy_n(payload, 64, lines.back().bytes);
                    return true;
                }
                requests.push_back({tid, index, id});
                return queueAvailable;
            });
        }
        cb.hooks.insertMbtbEntryEx = [&](
            ThreadID, uint8_t, const BTBEntry &entry, bool lowPriority) {
            EXPECT_TRUE(lowPriority);
            promotions.push_back(entry.branch.pc);
        };
        plugin.bind(cb);
    }

    static BranchOutcome
    direct(Addr pc)
    {
        BranchOutcome branch;
        branch.branch.pc = pc;
        branch.branch.target = pc + 0x2a;
        branch.taken = true;
        branch.branch.isDirect = true;
        branch.branch.size = 4;
        return branch;
    }

    void
    commit(std::vector<BranchOutcome> branches)
    {
        for (auto &branch : branches) {
            branch.fullAsid = asid;
            branch.ftqId = ftqId;
        }
        plugin->onCommitBlock(0, ftqId++, branches.front().branch.pc,
                             foldAsidHash16To4(asid), branches);
    }

    void
    train(Addr first = TRAIN_PC, Addr stride = STRIDE, unsigned count = 6)
    {
        std::vector<BranchOutcome> branches;
        for (unsigned i = 0; i < count; ++i) {
            branches.push_back(direct(first + i * stride));
        }
        commit(std::move(branches));
    }

    void
    demand(Addr pc)
    {
        plugin->onDemandBranchMiss(0, ftqId++, asid, pc);
    }

    void
    respond(const Request &request, const Line &line, bool hit = true)
    {
        plugin->onPhantomL2ReadResp(request.tid, request.index, request.id,
                                    hit, line.bytes);
    }

    std::vector<BTBEntry>
    lookup(Addr pc)
    {
        std::vector<BTBEntry> entries;
        plugin->onS3Lookup(0, pc, foldAsidHash16To4(asid), entries);
        return entries;
    }

    PhantomBtbPrefetcher::Config cfg;

    MockBtbHost cb;
    TestPrefetcher<PhantomBtbPrefetcher> plugin;
    std::vector<Line> lines;
    std::vector<Request> requests;
    std::vector<Addr> promotions;
    uint16_t asid = 0x1234;
    uint64_t cycle = 1;
    FetchTargetId ftqId = 1;
    bool queueAvailable = true;
};

TEST_F(PhantomFidelityTest, PackedLineRoundTripsSixSv39BranchRecords)
{
    start();
    EXPECT_EQ(plugin->getStats().storageBytes, 713u);
    EXPECT_GT(plugin->getStats().auxAdaptationBytes, 0u);

    std::array branches{
        direct(0x000055558ab2fd8cULL), direct(0xffffffc000000004ULL),
        direct(0x00007fffa13ca788ULL), direct(0xffffffc000000802ULL),
        direct(0xffffffc0000ffe04ULL), direct(0x000055558ab2ff04ULL)
    };
    branches[0].branch.target = 0xffffffc000000002ULL;
    branches[0].branch.size = 2;
    branches[0].branch.isCond = true;
    branches[0].taken = false;
    branches[1].branch.target = 0x00007fffa13ca7feULL;
    branches[2].branch.target = 0xffffffc000100000ULL;
    branches[2].branch.isCall = true;
    branches[3].branch.target = 0x000055558bc00002ULL;
    branches[3].branch.size = 2;
    branches[3].branch.isIndirect = true;
    branches[3].branch.isDirect = false;
    branches[4].branch.target = 0xffffffc002000002ULL;
    branches[4].branch.isIndirect = true;
    branches[4].branch.isDirect = false;
    branches[4].branch.isCall = true;
    branches[5].branch.target = 0x00007fffa13cbffeULL;
    branches[5].branch.size = 2;
    branches[5].branch.isIndirect = true;
    branches[5].branch.isDirect = false;
    branches[5].branch.isReturn = true;

    commit({branches.begin(), branches.end()});
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(sizeof(lines[0].bytes), 64u);
    EXPECT_EQ(lines[0].bytes[0] & 0x7, 6u);
    demand(branches[0].branch.pc);
    ASSERT_EQ(requests.size(), 1u);
    ASSERT_EQ(requests[0].index, lines[0].index);
    respond(requests[0], lines[0]);

    for (const auto &branch : branches) {
        SCOPED_TRACE(branch.branch.pc);
        const auto supplied = lookup(branch.branch.pc);
        ASSERT_EQ(supplied.size(), 1u);
        const auto &entry = supplied[0];
        EXPECT_EQ(entry.branch.pc, branch.branch.pc);
        EXPECT_EQ(entry.branch.target, branch.branch.target);
        EXPECT_EQ(entry.branch.size, branch.branch.size);
        EXPECT_EQ(entry.branch.isCond, branch.branch.isCond);
        EXPECT_EQ(entry.branch.isDirect, branch.branch.isDirect);
        EXPECT_EQ(entry.branch.isIndirect, branch.branch.isIndirect);
        EXPECT_EQ(entry.branch.isCall, branch.branch.isCall);
        EXPECT_EQ(entry.branch.isReturn, branch.branch.isReturn);
        EXPECT_EQ(entry.ctr, branch.branch.isCond ? -1 : 0);
    }
}

TEST_F(PhantomFidelityTest, DemandReadsSingleRegionAndFiltersNativeArrivals)
{
    start();
    const Addr native_pc = TRAIN_PC + STRIDE;
    cb.hooks.lookupMbtbNoSideEffect = [&](ThreadID, uint8_t, Addr pc) {
        return pc == native_pc ?
            std::vector<BTBEntry>{BTBEntry(direct(pc).branch)} :
            std::vector<BTBEntry>{};
    };
    plugin.bind(cb);

    EXPECT_TRUE(lookup(0x2000).empty());
    train();
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(plugin->getStats().backingStoreWrites, 1u);
    EXPECT_TRUE(requests.empty());
    // A different branch in the same region triggers the same temporal group.
    demand(TRAIN_PC + 0x76);
    ASSERT_EQ(requests.size(), 1u);
    ASSERT_EQ(requests[0].index, lines[0].index);
    EXPECT_TRUE(lookup(TRAIN_PC).empty());
    respond(requests[0], lines[0]);
    EXPECT_EQ(plugin->getStats().redundantArrivals, 1u);
    EXPECT_EQ(plugin->getStats().sideBufferInserts, 5u);
    EXPECT_TRUE(lookup(native_pc).empty());
    EXPECT_EQ(lookup(TRAIN_PC).size(), 1u);
}

TEST_F(PhantomFidelityTest, ChainsToLastMissAndIgnoresNativeBtbHits)
{
    start();
    auto mbtb_hit = direct(TRAIN_PC - 0x400);
    mbtb_hit.nativeMbtbHit = true;
    auto ubtb_hit = direct(TRAIN_PC - 0x200);
    ubtb_hit.nativeUbtbHit = true;
    commit({mbtb_hit, ubtb_hit});
    train(TRAIN_PC, STRIDE, 5);
    EXPECT_TRUE(lines.empty());
    train(TRAIN_PC + 5 * STRIDE, STRIDE, 1);
    ASSERT_EQ(lines.size(), 1u);
    train(TRAIN_PC + 0x2000);
    ASSERT_EQ(lines.size(), 2u);

    const Addr previous_last = TRAIN_PC + 5 * STRIDE;
    demand(previous_last + 8);
    ASSERT_EQ(requests.size(), 1u);
    EXPECT_EQ(requests[0].index, lines[1].index);
    EXPECT_NE(requests[0].index, lines[0].index);
    respond(requests[0], lines[1]);
    EXPECT_EQ(lookup(TRAIN_PC + 0x2000).size(), 1u);
    EXPECT_TRUE(lookup(mbtb_hit.branch.pc).empty());
    EXPECT_TRUE(lookup(ubtb_hit.branch.pc).empty());
}

TEST_F(PhantomFidelityTest, RealL2MissReleasesMshrWithoutFallbackFill)
{
    cfg.mshrEntries = 1;
    start();
    train();
    ASSERT_EQ(lines.size(), 1u);
    demand(TRAIN_PC);
    ASSERT_EQ(requests.size(), 1u);
    respond(requests[0], Line{}, false);
    cycle += cfg.l2LatencyCycles + 1;
    plugin->tick(0);
    EXPECT_TRUE(lookup(TRAIN_PC).empty());
    EXPECT_EQ(plugin->getStats().sideBufferInserts, 0u);
    demand(TRAIN_PC);
    ASSERT_EQ(requests.size(), 2u);
    EXPECT_NE(requests[0].id, requests[1].id);
    respond(requests[1], lines[0]);
    EXPECT_EQ(lookup(TRAIN_PC).size(), 1u);
}

TEST_F(PhantomFidelityTest, FullAsidSeparatesTrainingAndLineValidation)
{
    start();
    const uint16_t old_asid = asid;
    train();
    train(TRAIN_PC + 0x4000, STRIDE, 3);
    ASSERT_EQ(lines.size(), 1u);

    // These ASIDs collide in both the 4-bit frontend hash and low 10 bits.
    asid ^= 0x4400;
    ASSERT_EQ(foldAsidHash16To4(old_asid), foldAsidHash16To4(asid));
    train(TRAIN_PC + 0x8000, STRIDE, 3);
    ASSERT_EQ(lines.size(), 1u);
    demand(TRAIN_PC);
    ASSERT_EQ(requests.size(), 1u);
    ASSERT_EQ(requests[0].index, lines[0].index);
    respond(requests[0], lines[0]);
    EXPECT_TRUE(lookup(TRAIN_PC).empty());
    EXPECT_EQ(plugin->getStats().sideBufferInserts, 0u);

    train(TRAIN_PC + 0x8000 + 3 * STRIDE, STRIDE, 3);
    ASSERT_EQ(lines.size(), 2u);
    demand(TRAIN_PC + 0x8000);
    ASSERT_EQ(requests.size(), 2u);
    ASSERT_EQ(requests[1].index, lines[1].index);
    respond(requests[1], lines[1]);
    EXPECT_TRUE(lookup(TRAIN_PC + 0x4000).empty());
    EXPECT_EQ(lookup(TRAIN_PC + 0x8000).size(), 1u);
    asid = old_asid;
    EXPECT_TRUE(lookup(TRAIN_PC + 0x8000 + STRIDE).empty());
}

TEST_F(PhantomFidelityTest, RejectsAliasedRegionAndUnmatchedResponse)
{
    start();
    train();
    ASSERT_EQ(lines.size(), 1u);
    const Addr alias = TRAIN_PC +
        (Addr(cfg.virtualGroups) << cfg.regionShift);
    demand(alias);
    ASSERT_EQ(requests.size(), 1u);
    ASSERT_EQ(requests[0].index, lines[0].index);
    respond(requests[0], lines[0]);
    EXPECT_EQ(plugin->getStats().sideBufferInserts, 0u);

    demand(TRAIN_PC);
    ASSERT_EQ(requests.size(), 2u);
    Request wrong_index = requests[1];
    ++wrong_index.index;
    respond(wrong_index, lines[0]);
    respond(requests[0], lines[0]);
    EXPECT_EQ(plugin->getStats().sideBufferInserts, 0u);
    respond(requests[1], lines[0]);
    EXPECT_EQ(plugin->getStats().sideBufferInserts, 6u);
}

TEST_F(PhantomFidelityTest, SquashDropsOldReadAndPromotionUsesOnePort)
{
    start();
    train(TRAIN_PC, 4);
    ASSERT_EQ(lines.size(), 1u);
    demand(TRAIN_PC);
    ASSERT_EQ(requests.size(), 1u);
    plugin->onSquash(0, ftqId, TRAIN_PC);
    demand(TRAIN_PC);
    ASSERT_EQ(requests.size(), 2u);
    respond(requests[0], lines[0]);
    EXPECT_TRUE(lookup(TRAIN_PC).empty());
    respond(requests[1], lines[0]);

    EXPECT_EQ(lookup(TRAIN_PC).size(), 6u);
    EXPECT_EQ(lookup(TRAIN_PC).size(), 5u);
    EXPECT_EQ(promotions, (std::vector<Addr>{TRAIN_PC}));
    ++cycle;
    EXPECT_EQ(lookup(TRAIN_PC).size(), 5u);
    EXPECT_EQ(promotions, (std::vector<Addr>{TRAIN_PC, TRAIN_PC + 4}));
    EXPECT_EQ(plugin->getStats().promotionsToMbtb, 2u);
}

TEST_F(PhantomFidelityTest, InvalidatesFalseBranchInBufferAndPartialGroup)
{
    start();
    train();
    ASSERT_EQ(lines.size(), 1u);
    demand(TRAIN_PC);
    ASSERT_EQ(requests.size(), 1u);
    respond(requests[0], lines[0]);

    const Addr false_pc = TRAIN_PC + STRIDE;
    commit({direct(false_pc), direct(TRAIN_PC + 0x4000)});
    plugin->onInvalidateFalseBranch(0, foldAsidHash16To4(asid), false_pc);
    EXPECT_EQ(plugin->getStats().falseBranchesInvalidated, 2u);
    EXPECT_TRUE(lookup(false_pc).empty());
    EXPECT_EQ(lookup(TRAIN_PC + 2 * STRIDE).size(), 1u);

    train(TRAIN_PC + 0x4000 + STRIDE, STRIDE, 4);
    EXPECT_EQ(lines.size(), 1u);
    train(TRAIN_PC + 0x4000 + 5 * STRIDE, STRIDE, 1);
    ASSERT_EQ(lines.size(), 2u);
    demand(TRAIN_PC + 5 * STRIDE + 2);
    ASSERT_EQ(requests.size(), 2u);
    respond(requests[1], lines[1]);
    EXPECT_TRUE(lookup(false_pc).empty());
    EXPECT_EQ(lookup(TRAIN_PC + 0x4000).size(), 1u);
}

TEST_F(PhantomFidelityTest, CodeSyncClearsTrainedAndInflightState)
{
    start();
    train();
    ASSERT_EQ(lines.size(), 1u);
    demand(TRAIN_PC);
    ASSERT_EQ(requests.size(), 1u);
    respond(requests[0], lines[0]);
    demand(TRAIN_PC + 2);
    ASSERT_EQ(requests.size(), 2u);
    train(TRAIN_PC + 0x2000, STRIDE, 3);

    plugin->onCodeSyncBarrier(0, asid, 1);
    respond(requests[1], lines[0]);
    EXPECT_TRUE(lookup(TRAIN_PC).empty());
    train(TRAIN_PC + 0x8000, STRIDE, 3);
    EXPECT_EQ(lines.size(), 1u);
}

TEST_F(PhantomFidelityTest, RejectedReadCanRetryWithoutTimerFallback)
{
    cfg.mshrEntries = 1;
    start();
    train();
    ASSERT_EQ(lines.size(), 1u);
    queueAvailable = false;
    demand(TRAIN_PC);
    ASSERT_EQ(requests.size(), 1u);
    cycle += cfg.l2LatencyCycles + 1;
    plugin->tick(0);
    EXPECT_TRUE(lookup(TRAIN_PC).empty());

    queueAvailable = true;
    demand(TRAIN_PC);
    ASSERT_EQ(requests.size(), 2u);
    respond(requests[1], lines[0]);
    EXPECT_EQ(lookup(TRAIN_PC).size(), 1u);
}

TEST_F(PhantomFidelityTest, MissingL2ReadBindingUsesTimedFallback)
{
    start(false);
    train();
    EXPECT_TRUE(lines.empty());
    demand(TRAIN_PC);
    cycle += cfg.l2LatencyCycles - 1;
    plugin->tick(0);
    EXPECT_TRUE(lookup(TRAIN_PC).empty());
    ++cycle;
    plugin->tick(0);
    EXPECT_EQ(lookup(TRAIN_PC).size(), 1u);
}

TEST_F(PhantomFidelityTest, UnencodableAddressDoesNotBecomeSv48Alias)
{
    start();
    const Addr wide_pc = 0x0001000000002004ULL;
    auto wide_target = direct(TRAIN_PC + 2 * STRIDE);
    wide_target.branch.target = wide_pc;
    commit({direct(TRAIN_PC), direct(wide_pc), wide_target,
            direct(TRAIN_PC + 3 * STRIDE), direct(TRAIN_PC + 4 * STRIDE),
            direct(TRAIN_PC + 5 * STRIDE)});
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0].bytes[0] & 0x7, 4u);
    demand(TRAIN_PC);
    ASSERT_EQ(requests.size(), 1u);
    respond(requests[0], lines[0]);
    EXPECT_EQ(plugin->getStats().sideBufferInserts, 4u);
    EXPECT_TRUE(lookup(0x2004).empty());
    EXPECT_TRUE(lookup(wide_target.branch.pc).empty());
    EXPECT_EQ(lookup(TRAIN_PC).size(), 1u);
}

} // namespace
} // namespace gem5::branch_prediction::btb_pred::test
