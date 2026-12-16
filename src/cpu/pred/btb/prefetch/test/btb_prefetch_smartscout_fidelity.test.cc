/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <memory>
#include <vector>

#include "cpu/pred/btb/prefetch/btb_predecoder.hh"
#include "cpu/pred/btb/prefetch/smartscout.hh"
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

class SmartScoutFidelityTest : public testing::Test
{
  protected:
    static constexpr uint8_t AsidHash = 3;

    SmartScoutBtbPrefetcher::Config cfg;

    MockBtbHost callbacks;
    TestPrefetcher<SmartScoutBtbPrefetcher> plugin;

    uint64_t cycle = 0;
    std::map<Addr, std::vector<BranchInfo>> decodedLines;
    std::vector<Addr> scannedLines;

    void
    SetUp() override
    {
        cfg.predecodeCycles = 0;
        callbacks.hooks.curCycle = [this] { return cycle; };
        callbacks.hooks.predecodeLine = [this](ThreadID, Addr line, Addr,
                                        std::vector<BranchInfo> &out) {
            scannedLines.push_back(line);
            out = decodedLines[line];
        };
    }

    void
    start(bool sync = true)
    {
        plugin = TestPrefetcher<SmartScoutBtbPrefetcher>(
            std::make_unique<SmartScoutBtbPrefetcher>(cfg, 64, sync));
        plugin.bind(callbacks);
    }

    static BranchInfo
    direct(Addr pc, bool conditional = false)
    {
        BranchInfo branch;
        branch.pc = pc;
        branch.target = pc + 0x80;
        branch.isDirect = true;
        branch.isCond = conditional;
        branch.size = 4;
        return branch;
    }

    static BranchInfo
    indirect(Addr pc, bool isReturn, Addr target = 0)
    {
        BranchInfo branch;
        branch.pc = pc;
        branch.target = target;
        branch.isIndirect = true;
        branch.isReturn = isReturn;
        branch.isCall = !isReturn;
        branch.size = isReturn ? 2 : 4;
        return branch;
    }

    static BtbLineAvailableEvent
    lineEvent(Addr pc, FetchTargetId ftqId = 0)
    {
        BtbLineAvailableEvent ev;
        ev.lineVaddr = pc & BtbPredecoder::kLineMask;
        ev.asidHash = AsidHash;
        ev.fullAsid = 0x12;
        ev.isFdip = true;
        ev.ftqId = ftqId;
        ev.hasFtqContext = ftqId != 0;
        ev.entryInThisLine = ev.hasFtqContext;
        ev.entryStartPC = ev.lineVaddr;
        ev.predEndPC = ev.lineVaddr + BtbPredecoder::kLineSize;
        ev.actualExitEndPC = ev.predEndPC;
        return ev;
    }

    void
    fill(const BranchInfo &br)
    {
        const auto ev = lineEvent(br.pc);
        decodedLines[ev.lineVaddr] = {br};
        plugin->onLineAvailable(ev);
    }

    void
    commit(const BranchInfo &br, bool taken, bool tageBias = false)
    {
        BranchOutcome outcome;
        outcome.branch.pc = br.pc;
        outcome.branch.target = br.target;
        outcome.taken = taken;
        outcome.branch.isDirect = br.isDirect;
        outcome.branch.isIndirect = br.isIndirect;
        outcome.branch.isReturn = br.isReturn;
        outcome.branch.isCall = br.isCall;
        outcome.branch.isCond = br.isCond;
        outcome.branch.size = br.size;
        outcome.tageTakenBias = tageBias;
        plugin->onCommitBlock(0, 1, br.pc, AsidHash, {outcome});
    }

    std::vector<BTBEntry>
    lookup(Addr pc, uint8_t asidHash = AsidHash)
    {
        std::vector<BTBEntry> entries;
        plugin->onS3Lookup(0, pc, asidHash, entries);
        return entries;
    }
};

TEST_F(SmartScoutFidelityTest, BloomTrainingAndTageVeto)
{
    bool tageTaken = false;
    unsigned tageProbes = 0;
    callbacks.hooks.queryTageDirection =
        [&](ThreadID, uint8_t, Addr, const BTBEntry &, bool &taken) {
            ++tageProbes;
            taken = tageTaken;
            return true;
        };
    start();
    EXPECT_EQ(plugin->getStats().configuredStorageBytes, 19520);
    EXPECT_EQ(plugin->getStats().configuredAuxBytes, 2816);

    const auto branch = direct(0x1008, true);
    const auto biased = direct(0x1088, true);
    fill(branch);
    EXPECT_TRUE(lookup(branch.pc).empty());
    EXPECT_EQ(tageProbes, 0);

    commit(branch, true);
    fill(branch);
    EXPECT_TRUE(lookup(branch.pc).empty());
    EXPECT_EQ(tageProbes, 1);

    tageTaken = true;
    fill(biased);
    EXPECT_TRUE(lookup(biased.pc).empty());
    commit(biased, false, true);
    fill(biased);
    auto entries = lookup(biased.pc);
    ASSERT_EQ(entries.size(), 1);
    EXPECT_TRUE(entries.front().branch.isCond);
    EXPECT_FALSE(entries.front().branch.isUncond());
    EXPECT_EQ(entries.front().ctr, -1);

    commit(biased, false);
    EXPECT_TRUE(lookup(biased.pc).empty());
    fill(biased);
    EXPECT_EQ(lookup(biased.pc).size(), 1);

    fill(branch);
    EXPECT_EQ(lookup(branch.pc).size(), 1);
    EXPECT_TRUE(lookup(branch.pc, AsidHash + 1).empty());
}

TEST_F(SmartScoutFidelityTest, BloomRequiresAllHashes)
{
    const auto trained = direct(0x1008, true);
    // With ASID 3 these PCs share the first Bloom bit (30849).
    // The second and third indices differ in the 32,768-bit filter.
    const auto alias = direct(0xe0c6, true);

    start();
    fill(trained);
    EXPECT_TRUE(lookup(trained.pc).empty());
    commit(trained, true);
    fill(trained);
    ASSERT_EQ(lookup(trained.pc).size(), 1);
    fill(alias);
    EXPECT_TRUE(lookup(alias.pc).empty());

    cfg.bloomHashes = 1;
    start();
    commit(trained, true);
    fill(alias);
    ASSERT_EQ(lookup(alias.pc).size(), 1);

    plugin->onInvalidateFalseBranch(0, AsidHash, alias.pc);
    callbacks.hooks.queryTageDirection =
        [](ThreadID, uint8_t, Addr, const BTBEntry &, bool &taken) {
            taken = false;
            return true;
        };
    plugin.bind(callbacks);
    fill(alias);
    EXPECT_TRUE(lookup(alias.pc).empty());
}

TEST_F(SmartScoutFidelityTest, BloomResetIsOptInAndFilterCanBeDisabled)
{
    cfg.bloomResetCommits = 2;
    start(false);
    EXPECT_EQ(plugin->getStats().configuredAuxBytes, 0);

    const auto branch = direct(0x1008, true);
    commit(branch, true);
    commit(branch, false);
    fill(branch);
    ASSERT_EQ(lookup(branch.pc).size(), 1);
    commit(branch, false);
    fill(branch);
    EXPECT_TRUE(lookup(branch.pc).empty());

    cfg.enableFilter = false;
    start(false);
    fill(branch);
    const auto entries = lookup(branch.pc);
    ASSERT_EQ(entries.size(), 1);
    EXPECT_EQ(entries.front().ctr, -1);
}

TEST_F(SmartScoutFidelityTest, UdbProtectsCommittedWaysAgainstMruColdWay)
{
    cfg.enableFilter = false;
    start();
    const Addr base = 0x1008;
    const Addr stride = cfg.udbSets * 2;
    const auto cold = direct(base + 3 * stride, true);
    const auto incoming = direct(base + 4 * stride);

    for (unsigned i = 0; i < 3; ++i) {
        const auto branch = direct(base + i * stride, true);
        fill(branch);
        commit(branch, true);
    }
    fill(cold);
    const auto coldEntries = lookup(cold.pc);
    ASSERT_EQ(coldEntries.size(), 1);
    EXPECT_EQ(coldEntries.front().ctr, -1);

    fill(incoming);
    EXPECT_TRUE(lookup(cold.pc).empty());
    for (unsigned i = 0; i < 3; ++i) {
        const auto entries = lookup(base + i * stride);
        ASSERT_EQ(entries.size(), 1);
        EXPECT_EQ(entries.front().ctr, 0);
    }
    EXPECT_EQ(lookup(incoming.pc).size(), 1);
    EXPECT_EQ(plugin->getStats().sideBufferEvicts, 1);
}

TEST_F(SmartScoutFidelityTest, RibSuppliesMetadataAfterTakenCommit)
{
    start();
    const auto ret = indirect(0x1010, true, 0x123456789abc);
    const auto call = indirect(0x1018, false);
    const auto ev = lineEvent(ret.pc);
    decodedLines[ev.lineVaddr] = {ret, call};
    plugin->onLineAvailable(ev);

    auto resolved = call;
    resolved.target = 0xfeed00001234;
    commit(resolved, true);
    auto entries = lookup(ev.lineVaddr);
    ASSERT_EQ(entries.size(), 2);
    EXPECT_EQ(entries[0].branch.pc, ret.pc);
    EXPECT_EQ(entries[1].branch.pc, call.pc);
    EXPECT_TRUE(entries[0].branch.isReturn);
    EXPECT_TRUE(entries[1].branch.isCall);
    for (const auto &entry : entries) {
        EXPECT_EQ(entry.branch.target, 0);
        EXPECT_TRUE(entry.branch.isIndirect);
        EXPECT_FALSE(entry.branch.isDirect);
        EXPECT_TRUE(entry.branch.isUncond());
    }
    EXPECT_EQ(entries[0].branch.size, 2);
    EXPECT_EQ(entries[1].branch.size, 4);

    // RAS and ITTAGE refine the supplied candidate independently of RIB.
    for (unsigned i = 0; i < entries.size(); ++i) {
        FullBTBPrediction prediction;
        prediction.btbEntries.emplace_back(entries[i]);
        const Addr target = i == 0 ? ret.target : resolved.target;
        prediction.btbEntries.front().branch.target = target;
        EXPECT_EQ(prediction.getTarget(64), target);
        EXPECT_EQ(entries[i].branch.target, 0);
    }
}

TEST_F(SmartScoutFidelityTest, SideBuffersUseFiniteTagsAndLineOffsets)
{
    cfg.udbSets = 1;
    cfg.ribSets = 1;
    start();
    const auto jump = direct(0x1008);
    const auto ret = indirect(0x1018, true);
    const Addr tagPeriod = 2 * (1 << 12);
    const auto ev = lineEvent(jump.pc);
    decodedLines[ev.lineVaddr] = {jump, ret};
    plugin->onLineAvailable(ev);

    const auto entries = lookup(ev.lineVaddr + tagPeriod);
    ASSERT_EQ(entries.size(), 2);
    EXPECT_EQ(entries[0].branch.pc, jump.pc + tagPeriod);
    EXPECT_EQ(entries[1].branch.pc, ret.pc + tagPeriod);

    // Flipping the ASID hash bit aliases each tag at the next halfword.
    // The different offsets still prevent matches there.
    EXPECT_TRUE(lookup(ev.lineVaddr, AsidHash ^ 1).empty());
}

TEST_F(SmartScoutFidelityTest, MainBtbExcludesAndGraduatesBothBuffers)
{
    const auto jump = direct(0x1008);
    auto ret = indirect(0x1018, true);
    std::vector<BTBEntry> mainEntries{BTBEntry(jump), BTBEntry(ret)};
    callbacks.hooks.lookupMbtbNoSideEffect =
        [&](ThreadID, uint8_t, Addr) { return mainEntries; };
    callbacks.hooks.insertMbtbEntry = [&](
        ThreadID, uint8_t, const BTBEntry &entry) {
        mainEntries.push_back(entry);
    };
    start();
    const auto ev = lineEvent(jump.pc);
    decodedLines[ev.lineVaddr] = {jump, ret};

    plugin->onLineAvailable(ev);
    EXPECT_TRUE(lookup(ev.lineVaddr).empty());
    EXPECT_EQ(plugin->getStats().redundantArrivals, 2);

    mainEntries.clear();
    plugin->onLineAvailable(ev);
    ASSERT_EQ(lookup(ev.lineVaddr).size(), 2);
    ret.target = 0x8000;
    commit(ret, true);
    ASSERT_EQ(mainEntries.size(), 1);
    EXPECT_EQ(mainEntries.front().branch.pc, ret.pc);
    EXPECT_EQ(mainEntries.front().branch.target, ret.target);
    EXPECT_EQ(plugin->getStats().promotionsToMbtb, 1);

    // A native entry can also appear independently of the promotion callback.
    mainEntries.emplace_back(jump);
    plugin->onS3Lookup(0, ev.lineVaddr, AsidHash, mainEntries);
    EXPECT_EQ(mainEntries.size(), 2);
    EXPECT_TRUE(lookup(ev.lineVaddr).empty());
}

TEST_F(SmartScoutFidelityTest, SquashDropsOnlyYoungerContextualDecodes)
{
    cfg.predecodeCycles = 2;
    start();
    plugin->onLineAvailable(lineEvent(0x1000, 6));
    plugin->onLineAvailable(lineEvent(0x1040, 7));
    plugin->onLineAvailable(lineEvent(0x1080, 8));
    auto noContext = lineEvent(0x10c0, 9);
    noContext.hasFtqContext = false;
    noContext.entryInThisLine = false;
    plugin->onLineAvailable(noContext);
    auto otherThread = lineEvent(0x1100, 9);
    otherThread.tid = 1;
    plugin->onLineAvailable(otherThread);

    plugin->onSquash(0, 7, 0x5000);
    cycle = 1;
    plugin->tick(0);
    EXPECT_TRUE(scannedLines.empty());
    cycle = 2;
    plugin->tick(0);
    EXPECT_EQ(scannedLines, (std::vector<Addr>{0x1000, 0x1040, 0x10c0}));
    plugin->tick(1);
    EXPECT_EQ(scannedLines,
              (std::vector<Addr>{0x1000, 0x1040, 0x10c0, 0x1100}));
}

TEST_F(SmartScoutFidelityTest, RescuePurgesYoungerDecodesReadyInSameCycle)
{
    cfg.predecodeCycles = 2;
    auto ev = lineEvent(0x1000, 7);
    ev.entryStartPC = 0x1004;
    ev.predEndPC = 0x1030;
    ev.actualExitEndPC = ev.predEndPC;
    const auto earliest = direct(0x1008);
    decodedLines[ev.lineVaddr] = {
        direct(0x1010), direct(0x1000), earliest, direct(0x1030)
    };

    callbacks.hooks.tryEarlyFtqRescue =
        [&](ThreadID tid, FetchTargetId id, const BTBEntry &branch) {
            EXPECT_EQ(tid, 0);
            EXPECT_EQ(id, 7);
            EXPECT_EQ(branch.branch.pc, earliest.pc);
            EXPECT_EQ(branch.branch.target, earliest.target);
            return id == 7;
        };
    start();
    plugin->onLineAvailable(ev);
    plugin->onLineAvailable(lineEvent(0x1080, 8));
    plugin->onLineAvailable(lineEvent(0x10c0, 6));
    cycle = 2;
    plugin->tick(0);

    EXPECT_EQ(plugin->getStats().ftqEarlyRescues, 1);
    EXPECT_EQ(scannedLines, (std::vector<Addr>{0x1000, 0x10c0}));
}

TEST_F(SmartScoutFidelityTest, FalseBranchInvalidationPurgesBothTablesAndQueue)
{
    cfg.predecodeCycles = 2;
    const auto ev = lineEvent(0x1000, 7);
    const auto jump = direct(0x1008);
    const auto ret = indirect(0x1018, true);
    decodedLines[ev.lineVaddr] = {jump, ret};
    start();
    plugin->onLineAvailable(ev);
    cycle = 2;
    plugin->tick(0);
    ASSERT_EQ(lookup(ev.lineVaddr).size(), 2);

    plugin->onLineAvailable(ev);
    plugin->onLineAvailable(lineEvent(0x1040, 8));
    plugin->onInvalidateFalseBranch(0, AsidHash, jump.pc);
    plugin->onInvalidateFalseBranch(0, AsidHash, ret.pc);
    EXPECT_EQ(plugin->getStats().falseBranchesInvalidated, 2);
    EXPECT_TRUE(lookup(ev.lineVaddr).empty());
    cycle = 4;
    plugin->tick(0);
    EXPECT_EQ(scannedLines, (std::vector<Addr>{0x1000, 0x1040}));
    EXPECT_TRUE(lookup(ev.lineVaddr).empty());
}

TEST_F(SmartScoutFidelityTest, CodeSyncInvalidatesBothSideTables)
{
    cfg.predecodeCycles = 2;
    const auto ev = lineEvent(0x1000, 7);
    decodedLines[ev.lineVaddr] = {direct(0x1008), indirect(0x1018, true)};
    start();
    plugin->onLineAvailable(ev);
    cycle = 2;
    plugin->tick(0);
    ASSERT_EQ(lookup(ev.lineVaddr).size(), 2u);
    plugin->onCodeSyncBarrier(0, ev.fullAsid, ev.codeEpoch + 1);
    EXPECT_TRUE(lookup(ev.lineVaddr).empty());
}

TEST_F(SmartScoutFidelityTest, PredecodeUsesLineContextAfterCodeSync)
{
    cfg.predecodeCycles = 2;
    auto ev = lineEvent(0x1000, 7);
    ev.fullAsid = 0xcafa;
    ev.codeEpoch = 12;
    ev.linePaddr = 0x5000;
    ev.entryStartPC += 2;
    ev.entryIsControlTarget = false;

    unsigned count = 0;
    callbacks.hooks.predecodeLineSynced = [&](
        ThreadID tid, uint16_t asid, uint32_t epoch, Addr va, Addr pa,
        bool nextResident, bool hasAnchor, Addr anchor, bool isControlTarget,
        std::vector<BranchInfo> &out, bool &fullyDecoded, bool &missingTail) {
        ++count;
        EXPECT_EQ(tid, ev.tid);
        EXPECT_EQ(asid, ev.fullAsid);
        EXPECT_EQ(epoch, ev.codeEpoch);
        EXPECT_EQ(va, ev.lineVaddr);
        EXPECT_EQ(pa, ev.linePaddr);
        EXPECT_EQ(nextResident, ev.nextLineResidentInL1I);
        EXPECT_EQ(hasAnchor,
                  (ev.entryStartPC & BtbPredecoder::kLineMask) == va);
        EXPECT_EQ(anchor, ev.entryStartPC);
        EXPECT_EQ(isControlTarget, ev.entryIsControlTarget);
        out.push_back(direct(va + 8));
        fullyDecoded = nextResident;
        missingTail = !nextResident;
    };
    start();
    plugin->onLineAvailable(ev);
    plugin->onCodeSyncBarrier(ev.tid, ev.fullAsid, ++ev.codeEpoch);
    cycle = 2;
    plugin->tick(0);
    EXPECT_EQ(count, 0);

    plugin->onLineAvailable(ev);
    cycle = 4;
    plugin->tick(0);
    ASSERT_EQ(count, 1);
    EXPECT_EQ(lookup(ev.lineVaddr).size(), 1);

    ev.fullAsid = 0; // Keep a nonzero hash to detect any ASID substitution.
    ev.lineVaddr += 64;
    ev.linePaddr += 64;
    ev.entryInThisLine = false;
    ev.nextLineResidentInL1I = true;
    plugin->onLineAvailable(ev);
    cycle = 6;
    plugin->tick(0);
    EXPECT_EQ(count, 2);
    EXPECT_TRUE(scannedLines.empty());
}

TEST_F(SmartScoutFidelityTest,
       RescueRetriesNextCandidateWhenEarlierBranchRejected)
{
    cfg.predecodeCycles = 2;
    auto ev = lineEvent(0x1000, 7);
    ev.entryStartPC = 0x1000;
    ev.predEndPC = 0x1040;
    ev.predTaken = false;
    const auto first = direct(0x1008);
    const auto second = direct(0x1018);
    decodedLines[ev.lineVaddr] = {first, second};
    // Even if live MBTB filled second before predecode finished, the in-flight
    // FTQ entry still depends on host->tryEarlyFtqRescue snapshot filtering.
    callbacks.hooks.lookupMbtbNoSideEffect =
        [&](ThreadID, uint8_t, Addr) {
            return std::vector<BTBEntry>{BTBEntry(first), BTBEntry(second)};
        };

    std::vector<Addr> attempted;
    callbacks.hooks.tryEarlyFtqRescue =
        [&](ThreadID, FetchTargetId, const BTBEntry &entry) {
            attempted.push_back(entry.branch.pc);
            return entry.branch.pc == second.pc;
        };
    start();
    plugin->onLineAvailable(ev);
    cycle = 2;
    plugin->tick(0);

    EXPECT_EQ(attempted, (std::vector<Addr>{first.pc, second.pc}));
    EXPECT_EQ(plugin->getStats().ftqEarlyRescues, 1u);
    EXPECT_EQ(plugin->getStats().redundantArrivals, 2u);
}

} // namespace
} // namespace test
} // namespace btb_pred
} // namespace branch_prediction
} // namespace gem5
