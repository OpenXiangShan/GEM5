/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <vector>

#include "cpu/pred/btb/prefetch/divconq.hh"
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

constexpr Addr Line = 64;
constexpr uint8_t Seq = 3;
constexpr uint8_t Dis = 4;

BranchInfo
direct(Addr pc, Addr target, bool conditional = false)
{
    BranchInfo br;
    br.pc = pc;
    br.target = target;
    br.size = 4;
    br.isDirect = true;
    br.isCond = conditional;
    return br;
}

class DivConqFidelityTest : public ::testing::Test
{
  protected:
    struct Request
    {
        Addr line;
        Addr anchor;
        uint8_t tag;
        uint8_t depth;
    };

    void
    SetUp() override
    {
        callbacks.hooks.predecodeLine = [&](ThreadID, Addr va, Addr,
                                      std::vector<BranchInfo> &out) {
            out = decoded[va];
        };
        callbacks.hooks.issueInstPrefetch = [&](ThreadID, Addr va, Addr pc,
                                          uint8_t tag, uint8_t depth, bool) {
            requests.push_back({va, pc, tag, depth});
            return true;
        };
        resetPlugin();
    }

    void
    resetPlugin(bool sync = true)
    {
        plugin = TestPrefetcher<DivConqBtbPrefetcher>(
            std::make_unique<DivConqBtbPrefetcher>(cfg, 64, sync));
        plugin.bind(callbacks);
    }

    void
    drain()
    {
        for (unsigned i = 0; i < 16; ++i) {
            plugin->tick(0);
        }
    }

    void
    demand(Addr line, bool hit = false, bool split = false,
           bool wasPrefetched = false)
    {
        plugin->onL1IDemandAccess(0, line, line, false, hit, wasPrefetched,
                                   false, split);
    }

    void
    train(const BranchInfo &branch)
    {
        decoded[branch.pc & ~(Line - 1)].push_back(branch);
        BranchOutcome outcome;
        outcome.branch.pc = branch.pc;
        outcome.branch.target = branch.target;
        outcome.branch.size = branch.size;
        outcome.branch.isDirect = branch.isDirect;
        outcome.taken = true;
        plugin->onCommitBlock(0, 1, branch.pc, 0, {outcome});
    }

    void
    arrive(Addr line, uint8_t tag = Seq, uint8_t depth = 1,
           Addr anchor = 0)
    {
        BtbLineAvailableEvent event;
        event.lineVaddr = line;
        event.linePaddr = line;
        event.isAlgoPrefetch = true;
        event.algoTag = tag;
        event.chainDepth = depth;
        event.entryStartPC = anchor;
        plugin->onLineAvailable(event);
    }

    bool
    issued(Addr line, uint8_t tag, uint8_t depth) const
    {
        return std::any_of(requests.begin(), requests.end(),
            [=](const Request &request) {
                return request.line == line && request.tag == tag &&
                    request.depth == depth;
            });
    }

    std::vector<BTBEntry>
    lookup(Addr start)
    {
        std::vector<BTBEntry> entries;
        plugin->onS3Lookup(0, start, 0, entries);
        return entries;
    }

    DivConqBtbPrefetcher::Config cfg;

    MockBtbHost callbacks;
    TestPrefetcher<DivConqBtbPrefetcher> plugin;
    std::map<Addr, std::vector<BranchInfo>> decoded;
    std::vector<Request> requests;
};

TEST_F(DivConqFidelityTest, ColdBitsEvictionAndFrozenResidentMask)
{
    constexpr Addr a = 0x80000000;
    constexpr Addr b = a + Line;
    constexpr Addr physicalB = 0x1000;
    demand(a);
    drain();
    ASSERT_EQ(requests.size(), 4);
    for (unsigned i = 1; i <= 4; ++i) {
        EXPECT_TRUE(issued(a + i * Line, Seq, 1));
    }

    plugin->onL1IFill(0, a, a, false, false);
    plugin->onL1IFill(0, b, physicalB, false, true);
    BtbLineAvailableEvent fill;
    fill.lineVaddr = b;
    fill.linePaddr = physicalB;
    fill.isAlgoPrefetch = true;
    fill.algoTag = Seq;
    fill.chainDepth = 1;
    plugin->onLineAvailable(fill);

    // The oldest fills still have metadata after 1,022 additional fills.
    for (unsigned i = 0; i < 1022; ++i) {
        const Addr line = 0x90000000 + i * Line;
        plugin->onL1IFill(0, line, line, false, false);
    }
    plugin->onL1IEvict(physicalB, false, true);

    requests.clear();
    demand(a, true);
    drain();
    EXPECT_TRUE(issued(b, Seq, 1));

    plugin->onAlgoPrefetchFailed(0, b, Seq);
    plugin->onL1IEvict(a, false, false);
    plugin->onL1IFill(0, a, a, false, false);
    requests.clear();
    demand(a, true);
    drain();
    EXPECT_FALSE(issued(b, Seq, 1));

    demand(b, false, true);
    plugin->onL1IEvict(a, false, false);
    plugin->onL1IFill(0, a, a, false, false);
    requests.clear();
    demand(a, true);
    drain();
    EXPECT_TRUE(issued(b, Seq, 1));
}

TEST_F(DivConqFidelityTest, FirstDemandUseProtectsSequentialBit)
{
    constexpr Addr a = 0x81000000;
    constexpr Addr b = a + Line;
    demand(a);
    drain();
    plugin->onL1IFill(0, b, b, false, true);
    arrive(b);
    demand(b, true, false, true);
    plugin->onL1IEvict(b, false, true);

    requests.clear();
    demand(a);
    drain();
    EXPECT_TRUE(issued(b, Seq, 1));
}

TEST_F(DivConqFidelityTest, SplitContinuationDoesNotTrainDis)
{
    constexpr Addr a = 0x80000000;
    constexpr Addr target = 0x81000000;
    const auto branch = direct(a + 62, target);
    decoded[a] = {branch};

    plugin->onDemandInstructionFetched(0, branch.pc, branch);
    // Use its exact target so the split veto is the only reason to skip it.
    demand(target, false, true);
    demand(a, true);
    drain();
    EXPECT_FALSE(issued(target, Dis, 1));

    demand(target);
    demand(a, true);
    drain();
    EXPECT_TRUE(issued(target, Dis, 1));
}

TEST_F(DivConqFidelityTest, ReplaysIndirectCallAndReturnByExactPc)
{
    constexpr Addr a = 0x1200080000000;
    constexpr Addr b = a + 0x1000;
    constexpr Addr target = a + 0x8000;
    std::vector<Addr> lookedUp;
    callbacks.hooks.lookupBranchTargetForDis =
        [&](ThreadID, uint8_t, Addr pc, const BranchInfo &branch, Addr &out) {
            EXPECT_EQ(pc, branch.pc);
            EXPECT_TRUE(branch.isIndirect);
            lookedUp.push_back(pc);
            EXPECT_EQ(branch.isReturn, pc == b + 14);
            EXPECT_EQ(branch.isCall, pc == a + 14);
            out = pc == a + 14 ? target + 14 : target + Line + 18;
            return true;
        };
    resetPlugin();

    for (const Addr source : {a, b}) {
        BranchInfo branch;
        branch.pc = source + 14;
        branch.size = 2;
        branch.isIndirect = true;
        branch.isCall = source == a;
        branch.isReturn = source == b;
        decoded[source] = {direct(source + 2, target + 0x1000), branch};
        plugin->onDemandInstructionFetched(0, branch.pc, branch);
        demand(target + 0x2000);
        demand(source, true);
        drain();
    }
    EXPECT_EQ(lookedUp, (std::vector<Addr>{a + 14, b + 14}));
    EXPECT_TRUE(issued(target, Dis, 1));
    EXPECT_TRUE(issued(target + Line, Dis, 1));
    const auto it = std::find_if(requests.begin(), requests.end(),
        [=](const Request &request) { return request.line == target; });
    ASSERT_NE(it, requests.end());
    EXPECT_EQ(it->anchor, target + 14);
}

TEST_F(DivConqFidelityTest, LegacyBtbFallbackRequiresExactBranch)
{
    constexpr Addr a = 0x80001000;
    constexpr Addr target = 0x80008000;
    BranchInfo branch;
    branch.pc = a + 42;
    branch.size = 4;
    branch.isIndirect = true;
    decoded[a] = {branch};
    callbacks.hooks.lookupMbtbNoSideEffect = [=](
        ThreadID, uint8_t, Addr block) {
        EXPECT_EQ(block, a + 32);
        return std::vector<BTBEntry>{BTBEntry(direct(a + 44, target + Line))};
    };
    callbacks.hooks.lookupUbtbNoSideEffect = [=](
        ThreadID, uint8_t, Addr block) {
        EXPECT_EQ(block, a + 32);
        auto entry = BTBEntry(branch);
        entry.branch.target = target + 6;
        return entry;
    };
    resetPlugin();
    plugin->onDemandInstructionFetched(0, branch.pc, branch);
    demand(target);
    demand(a, true);
    drain();
    EXPECT_TRUE(issued(target, Dis, 1));
    EXPECT_FALSE(issued(target + Line, Dis, 1));
}

TEST_F(DivConqFidelityTest, SequentialAndDisArrivalsHaveDifferentChainRules)
{
    constexpr Addr a = 0x10000;
    constexpr Addr b = 0x20000;
    constexpr Addr c = 0x30000;
    constexpr Addr d = 0x40000;
    constexpr Addr e = 0x50000;
    train(direct(a + 4 * Line + 4, b + 10));
    train(direct(b + 10, c + 10));
    train(direct(c + 10, d + 10));
    train(direct(d + 10, e + 10));
    demand(a);
    drain();

    requests.clear();
    arrive(a + 4 * Line);
    drain();
    ASSERT_EQ(requests.size(), 1);
    EXPECT_TRUE(issued(b, Dis, 2));

    requests.clear();
    arrive(b, Dis, 2, b + 10);
    drain();
    ASSERT_EQ(requests.size(), 2);
    EXPECT_TRUE(issued(b + Line, Seq, 3));
    EXPECT_TRUE(issued(c, Dis, 3));

    requests.clear();
    arrive(c, Dis, 3, c + 10);
    drain();
    ASSERT_EQ(requests.size(), 2);
    EXPECT_TRUE(issued(c + Line, Seq, 4));
    EXPECT_TRUE(issued(d, Dis, 4));

    requests.clear();
    arrive(d, Dis, 4, d + 10);
    drain();
    EXPECT_TRUE(requests.empty());
}

TEST_F(DivConqFidelityTest, DisTargetUpgradesInFlightSequentialCandidate)
{
    constexpr Addr a = 0x80000000;
    constexpr Addr b = a + 4 * Line;
    constexpr Addr src = 0x80008000;
    Addr anchor = 0;
    callbacks.hooks.predecodeLineSynced =
        [&](ThreadID, uint16_t, uint32_t, Addr va, Addr, bool, bool trusted,
            Addr pc, bool control, std::vector<BranchInfo> &out, bool &full,
            bool &missing) {
            if (va == b) {
                EXPECT_TRUE(trusted);
                EXPECT_TRUE(control);
                anchor = pc;
            }
            out = decoded[va];
            full = true;
            missing = false;
        };
    resetPlugin();
    train(direct(src + 4, b + 18));
    demand(a);
    drain();
    ASSERT_TRUE(issued(b, Seq, 1));

    demand(src, true);
    requests.clear();
    arrive(b);
    drain();
    EXPECT_EQ(anchor, b + 18);
    EXPECT_TRUE(issued(b + Line, Seq, 2));
}

TEST_F(DivConqFidelityTest, MissingRvcTailCompletesAndReplaysDis)
{
    constexpr Addr a = 0x80000000;
    constexpr Addr target = a + 4096 + 62;
    std::array<uint8_t, Line> bytes{};
    for (size_t i = 0; i < bytes.size(); i += 2) {
        bytes[i] = 0x01; // c.nop
    }
    bytes[4] = 0x09;
    bytes[5] = 0xa0; // c.j
    bytes[62] = 0x6f;
    bytes[63] = 0x10; // Low parcel of jal x0, +4096
    BtbPredecoder predecoder;
    cfg.rluEntries = 1; // The arriving successor can evict the source.
    std::vector<bool> completion;
    callbacks.hooks.predecodeLineSynced =
        [&](ThreadID, uint16_t asid, uint32_t epoch, Addr va, Addr,
            bool next, bool anchor, Addr pc, bool control,
            std::vector<BranchInfo> &out, bool &full, bool &missing) {
            if (va == a) {
                predecoder.decodeRiscvLineSynced(
                    asid, epoch, va, bytes.data(), next, 0, anchor, pc,
                    control, out, full, missing);
                EXPECT_EQ(missing, !next);
                completion.push_back(full);
            }
        };
    resetPlugin();
    train(direct(a + 62, target));
    arrive(a, Dis, 1, a);
    drain();
    ASSERT_EQ(completion, std::vector<bool>{false});
    auto before = lookup(a);
    ASSERT_EQ(before.size(), 1);
    EXPECT_EQ(before.front().branch.pc, a + 4);
    EXPECT_FALSE(issued(target & ~(Line - 1), Dis, 2));

    arrive(a + Line);
    drain();
    EXPECT_EQ(completion, (std::vector<bool>{false, true}));
    auto after = lookup(a);
    ASSERT_EQ(after.size(), 2);
    EXPECT_EQ(after.front().branch.pc, a + 4);
    EXPECT_EQ(after.back().branch.pc, a + 62);
    EXPECT_EQ(after.back().branch.target, target);
    EXPECT_TRUE(issued(target & ~(Line - 1), Dis, 2));
}

TEST_F(DivConqFidelityTest, IncompleteEmptyLineIsDecodedAgain)
{
    constexpr Addr a = 0x80000000;
    BtbPredecoder predecoder;
    predecoder.configureTraceMode(
        true, BtbPredecoder::TracePredecodeMode::OnlineSeen);
    callbacks.decode = [&](const BtbPredecodeRequest &req) {
        BtbPredecodeResult result;
        predecoder.lookupTraceLine(req.line.lineVaddr, result.branches);
        return result;
    };
    arrive(a);
    EXPECT_TRUE(lookup(a).empty());
    BranchOutcome outcome;
    outcome.branch = direct(a + 4, a + 0x4000);
    outcome.taken = true;
    predecoder.recordCommittedBranches({outcome});
    arrive(a);
    const auto entries = lookup(a);
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries.front().branch.pc, a + 4);
}

TEST_F(DivConqFidelityTest, PartialScansMergeAndFalseBranchStaysPurged)
{
    constexpr Addr a = 0x80000000;
    const auto first = direct(a + 16, a + 0x4000);
    const auto later = direct(a + 48, a + 0x8000);
    callbacks.hooks.predecodeLineSynced =
        [&](ThreadID, uint16_t, uint32_t, Addr, Addr, bool, bool,
            Addr pc, bool, std::vector<BranchInfo> &out, bool &, bool &) {
            out = pc == first.pc ? std::vector<BranchInfo>{first, later} :
                                  std::vector<BranchInfo>{later};
        };
    resetPlugin();
    train(later);
    arrive(a, Dis, 4, first.pc);
    arrive(a, Dis, 4, later.pc);
    EXPECT_EQ(lookup(a).size(), 2);

    plugin->onInvalidateFalseBranch(0, 0, later.pc);
    arrive(a, Dis, 4, later.pc);
    const auto entries = lookup(a);
    ASSERT_EQ(entries.size(), 1);
    EXPECT_EQ(entries.front().branch.pc, first.pc);
    requests.clear();
    demand(a, true);
    drain();
    EXPECT_FALSE(issued(later.target, Dis, 1));
}

TEST_F(DivConqFidelityTest, PbPromotesOnlyInWindowUnconditionalOrTageTaken)
{
    constexpr Addr a = 0x80000000;
    decoded[a] = {direct(a + 4, a + 0x1000), // Outside the window.
                  direct(a + 18, a + 0x2000, true),
                  direct(a + 28, a + 0x3000, true),
                  direct(a + 44, a + 0x4000),
                  direct(a + 60, a + 0x5000)}; // Fifth branch is not stored.
    std::vector<Addr> promoted;
    callbacks.hooks.queryTageDirection =
        [&](ThreadID, uint8_t, Addr start, const BTBEntry &br, bool &taken) {
            EXPECT_EQ(start, a + 16);
            EXPECT_EQ(br.ctr, -1);
            taken = br.branch.pc == a + 28;
            return true;
        };
    callbacks.hooks.insertMbtbEntryEx =
        [&](ThreadID, uint8_t, const BTBEntry &br, bool lowPriority) {
            EXPECT_TRUE(lowPriority);
            promoted.push_back(br.branch.pc);
        };
    resetPlugin();

    arrive(a);
    const auto entries = lookup(a + 16);
    ASSERT_EQ(entries.size(), 3);
    EXPECT_EQ(entries[0].branch.pc, a + 18);
    EXPECT_EQ(entries[0].ctr, -1);
    EXPECT_EQ(entries[1].branch.pc, a + 28);
    EXPECT_EQ(entries[1].ctr, -1);
    EXPECT_EQ(promoted, (std::vector<Addr>{a + 28, a + 44}));

    BranchOutcome taken;
    taken.branch.pc = a + 18;
    taken.branch.size = 4;
    taken.branch.target = a + 0x2000;
    taken.taken = true;
    plugin->onCommitBlock(0, 1, a + 16, 0, {taken});
    EXPECT_EQ(promoted.back(), a + 18);
}

TEST_F(DivConqFidelityTest, StaleFailureDoesNotEraseNewRequest)
{
    constexpr Addr a = 0x80000000;
    uint64_t nextId = 0;
    callbacks.issue = [&](const InstPrefetchRequest &req) {
        requests.push_back({req.lineVaddr, req.triggerPC, req.algoTag,
                            req.depth});
        return ++nextId;
    };
    demand(a);
    drain();
    ASSERT_EQ(requests.size(), 4u);
    const auto first = requests.front();
    plugin->onAlgoPrefetchFailed(0, first.line, first.tag, 1);
    requests.clear();
    demand(a);
    drain();
    ASSERT_EQ(requests.size(), 1u);
    plugin->onAlgoPrefetchFailed(0, first.line, first.tag, 1);
    requests.clear();
    demand(a);
    drain();
    EXPECT_TRUE(requests.empty());
}

TEST_F(DivConqFidelityTest, FailedRequestCanBeRetriedImmediately)
{
    constexpr Addr a = 0x80000000;
    demand(a);
    drain();
    ASSERT_EQ(requests.size(), 4);
    plugin->onAlgoPrefetchFailed(0, a + Line, Seq);
    plugin->onAlgoPrefetchFailed(0, a + 2 * Line, Dis);

    requests.clear();
    demand(a);
    drain();
    ASSERT_EQ(requests.size(), 1);
    EXPECT_TRUE(issued(a + Line, Seq, 1));
}

TEST_F(DivConqFidelityTest, MergedAcknowledgementWaitsForRealFill)
{
    constexpr Addr a = 0x80000000;
    std::set<Addr> resident;
    callbacks.hooks.isLineInL1I = [&](Addr phys, bool) {
        return resident.count(phys) != 0;
    };
    resetPlugin();
    const auto branch = direct(a + Line + 4, a + 0x1000);
    train(branch);
    demand(a);
    drain();
    ASSERT_TRUE(issued(a + Line, Seq, 1));

    requests.clear();
    arrive(a + Line);
    drain();
    EXPECT_TRUE(lookup(a + Line).empty());
    EXPECT_TRUE(requests.empty());

    resident.insert(a + Line);
    plugin->onL1IFill(0, a + Line, a + Line, false, false);
    drain();
    EXPECT_EQ(lookup(a + Line).size(), 1);
    EXPECT_TRUE(issued(branch.target, Dis, 2));
}

TEST_F(DivConqFidelityTest, DemandFillDoesNotRestartSequentialBurst)
{
    constexpr Addr a = 0x80000000;
    const auto branch = direct(a + 4, a + 0x1000);
    train(branch);
    demand(a);
    drain();
    ASSERT_EQ(requests.size(), 4);
    for (unsigned i = 1; i <= 4; ++i) {
        plugin->onAlgoPrefetchFailed(0, a + i * Line, Seq);
    }

    requests.clear();
    plugin->onL1IFill(0, a, a, false, false);
    BtbLineAvailableEvent event;
    event.lineVaddr = a;
    event.linePaddr = a;
    event.isDemand = true;
    plugin->onLineAvailable(event);
    drain();
    ASSERT_EQ(requests.size(), 1);
    EXPECT_TRUE(issued(branch.target, Dis, 1));
}

TEST_F(DivConqFidelityTest, FdipArrivalProvidesPbWithoutStartingAChain)
{
    constexpr Addr a = 0x80000000;
    train(direct(a + 4, a + 0x1000));
    BtbLineAvailableEvent event;
    event.lineVaddr = a;
    event.linePaddr = a;
    event.isFdip = true;
    plugin->onLineAvailable(event);
    drain();
    EXPECT_EQ(lookup(a).size(), 1);
    EXPECT_TRUE(requests.empty());
}

TEST_F(DivConqFidelityTest, CodeBarrierInvalidatesDecodedAndPendingState)
{
    constexpr Addr a = 0x80000000;
    const auto old = direct(a + 8, a + 0x1000);
    decoded[a] = {old};
    arrive(a);
    ASSERT_EQ(lookup(a).size(), 1);
    callbacks.hooks.getThreadFullAsid = [](ThreadID) { return 19; };
    callbacks.hooks.getThreadCodeEpoch = [](ThreadID) { return 1; };
    plugin->onCodeSyncBarrier(0, 19, 1);
    EXPECT_TRUE(lookup(a).empty());

    arrive(a); // Old address-space generation.
    EXPECT_TRUE(lookup(a).empty());

    const auto replacement = direct(a + 12, a + 0x2000);
    decoded[a] = {replacement};
    BtbLineAvailableEvent event;
    event.lineVaddr = a;
    event.linePaddr = a;
    event.fullAsid = 19;
    event.codeEpoch = 1;
    event.isDemand = true;
    plugin->onLineAvailable(event);
    const auto entries = lookup(a);
    ASSERT_EQ(entries.size(), 1);
    EXPECT_EQ(entries.front().branch.pc, replacement.pc);
}

TEST_F(DivConqFidelityTest, ReportsPaperComponentsAndRvcAdaptation)
{
    EXPECT_EQ(plugin->computeStorageBytes(), 7680 + 640 + 307);
    EXPECT_EQ(plugin->computeAuxAdaptationBytes(),
              BtbPredecoder::rvcPhaseTableHardwareBytes());
    resetPlugin(false);
    EXPECT_EQ(plugin->computeAuxAdaptationBytes(), 0);
}

} // namespace
} // namespace test
} // namespace btb_pred
} // namespace branch_prediction
} // namespace gem5
