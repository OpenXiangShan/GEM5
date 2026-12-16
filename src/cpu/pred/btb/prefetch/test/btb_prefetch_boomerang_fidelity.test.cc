/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "cpu/pred/btb/prefetch/boomerang.hh"
#include "cpu/pred/btb/prefetch/test/mock_btb_host.hh"

namespace gem5
{
namespace branch_prediction
{
namespace btb_pred
{
namespace test
{

class BoomerangFidelityTest : public ::testing::Test
{
  protected:
    static constexpr Addr line = 0x80010000;
    static constexpr uint8_t asidHash = 3;

    struct Request
    {
        Addr lineVaddr;
        Addr triggerPC;
        uint8_t tag;
        bool probe;
        uint64_t id;
        bool controlTarget;
    };

    BoomerangBtbPrefetcher::Config cfg;

    MockBtbHost cb;
    TestPrefetcher<BoomerangBtbPrefetcher> plugin;
    std::vector<Request> requests;
    std::vector<BranchInfo> decoded;
    std::vector<std::pair<BTBEntry, bool>> inserts;
    std::vector<BTBEntry> resident;
    bool accept = true;
    bool canTranslate = true;
    bool inL1I = true;
    uint16_t fullAsid = 0x403;
    uint32_t codeEpoch = 5;

    void
    SetUp() override
    {
        cb.hooks.getThreadFullAsid = [this](ThreadID) { return fullAsid; };
        cb.hooks.getThreadCodeEpoch = [this](ThreadID) { return codeEpoch; };
        cb.hooks.translateAndCheckL1I = [this](
            ThreadID, Addr vaddr, Addr &paddr, bool &hit)
        {
            paddr = vaddr;
            hit = inL1I;
            return canTranslate;
        };
        cb.issue = [this](const InstPrefetchRequest &req) -> uint64_t {
            const auto id = requests.size() + 1;
            requests.push_back({req.lineVaddr, req.triggerPC, req.algoTag,
                                req.highPriorityProbe, id,
                                req.entryIsControlTarget});
            return accept ? id : 0;
        };
        cb.hooks.predecodeLine = [this](
            ThreadID, Addr, Addr, std::vector<BranchInfo> &out)
        {
            out = decoded;
        };
        cb.hooks.lookupMbtbNoSideEffect = [this](ThreadID, uint8_t, Addr) {
            return resident;
        };
        cb.hooks.insertMbtbEntryEx = [this](
            ThreadID, uint8_t, const BTBEntry &entry, bool lowPriority)
        {
            inserts.emplace_back(entry, lowPriority);
            resident.push_back(entry);
        };
    }

    void
    start(Addr anchor = line, bool controlTarget = true,
          bool sync = true)
    {
        if (!plugin) {
            plugin = TestPrefetcher<BoomerangBtbPrefetcher>(
                std::make_unique<BoomerangBtbPrefetcher>(cfg, 64, sync));
            plugin.bind(cb);
        }
        FullBTBPrediction miss;
        miss.bbStart = anchor;
        plugin->onS3PredictionFinalized(0, anchor, asidHash, miss, false,
                                       controlTarget);
    }

    BtbLineAvailableEvent
    eventFor(const Request &request) const
    {
        BtbLineAvailableEvent ev;
        ev.asidHash = asidHash;
        ev.fullAsid = fullAsid;
        ev.codeEpoch = codeEpoch;
        ev.isAlgoPrefetch = true;
        ev.algoTag = request.tag;
        ev.requestId = request.id;
        ev.entryIsControlTarget = request.controlTarget;
        ev.lineVaddr = ev.linePaddr = request.lineVaddr;
        return ev;
    }

    std::vector<BTBEntry>
    lookup(Addr startPC)
    {
        std::vector<BTBEntry> found;
        plugin->onS3Lookup(0, startPC, asidHash, found);
        return found;
    }

    static BranchInfo
    direct(Addr pc, bool conditional = false)
    {
        BranchInfo br;
        br.pc = pc;
        br.size = 4;
        br.target = pc + 0x80;
        br.isDirect = true;
        br.isCond = conditional;
        return br;
    }
};

TEST_F(BoomerangFidelityTest, WalkContinuesPastBranchesBeforeAnchor)
{
    start(line + 16);
    ASSERT_EQ(requests.size(), 1);
    EXPECT_EQ(requests.front().triggerPC, line + 16);

    decoded = {direct(line + 8)};
    plugin->onLineAvailable(eventFor(requests.front()));
    EXPECT_TRUE(plugin->isBlockingBpuForProbe(0));
    EXPECT_TRUE(inserts.empty());
    ASSERT_EQ(requests.size(), 2);
    EXPECT_EQ(requests.back().lineVaddr, line + 64);
    EXPECT_TRUE(requests.back().probe);

    decoded = {direct(line + 68)};
    plugin->onLineAvailable(eventFor(requests.back()));
    EXPECT_FALSE(plugin->isBlockingBpuForProbe(0));
    ASSERT_EQ(inserts.size(), 1);
    EXPECT_EQ(inserts.front().first.branch.pc, line + 68);

    const auto earlier = lookup(line);
    ASSERT_EQ(earlier.size(), 1);
    EXPECT_EQ(earlier.front().branch.pc, line + 8);
}

TEST_F(BoomerangFidelityTest, WalkStopsAtConfiguredLimit)
{
    cfg.maxWalkLines = 3;
    start();
    for (unsigned step = 0; step < cfg.maxWalkLines; ++step) {
        ASSERT_TRUE(plugin->isBlockingBpuForProbe(0));
        ASSERT_EQ(requests.size(), step + 1);
        EXPECT_EQ(requests.back().lineVaddr, line + 64 * step);
        plugin->onLineAvailable(eventFor(requests.back()));
    }
    EXPECT_FALSE(plugin->isBlockingBpuForProbe(0));
    EXPECT_EQ(requests.size(), cfg.maxWalkLines);
    EXPECT_TRUE(inserts.empty());
}

TEST_F(BoomerangFidelityTest, ProbeFailureAndContinuationRejectionReleaseBpu)
{
    start();
    ASSERT_EQ(requests.size(), 1);
    const auto first = requests.front();
    plugin->onAlgoPrefetchFailed(0, first.lineVaddr + 64, first.tag,
                                 first.id);
    EXPECT_TRUE(plugin->isBlockingBpuForProbe(0));
    plugin->onAlgoPrefetchFailed(0, first.lineVaddr, first.tag, first.id);
    EXPECT_FALSE(plugin->isBlockingBpuForProbe(0));

    start();
    start();
    ASSERT_EQ(requests.size(), 2);
    plugin->onAlgoPrefetchFailed(0, first.lineVaddr, first.tag, first.id);
    EXPECT_TRUE(plugin->isBlockingBpuForProbe(0));
    accept = false;
    plugin->onLineAvailable(eventFor(requests.back()));
    ASSERT_EQ(requests.size(), 3);
    EXPECT_EQ(requests.back().lineVaddr, line + 64);
    EXPECT_FALSE(plugin->isBlockingBpuForProbe(0));
}

TEST_F(BoomerangFidelityTest, FirstIndirectCallTerminatesAndReturnEntersPb)
{
    BranchInfo call;
    call.pc = line + 4;
    call.size = 4;
    call.isIndirect = true;
    call.isCall = true;

    BranchInfo ret = call;
    ret.pc = line + 8;
    ret.isCall = false;
    ret.isReturn = true;

    decoded = {direct(line + 12), ret, call};
    start();
    ASSERT_EQ(requests.size(), 1);
    plugin->onLineAvailable(eventFor(requests.front()));

    EXPECT_FALSE(plugin->isBlockingBpuForProbe(0));
    ASSERT_EQ(inserts.size(), 1);
    EXPECT_EQ(inserts.front().first.branch.pc, call.pc);
    EXPECT_TRUE(inserts.front().first.branch.isIndirect);
    EXPECT_TRUE(inserts.front().first.branch.isCall);
    EXPECT_EQ(inserts.front().first.branch.target, 0);

    const auto secondary = lookup(line);
    ASSERT_EQ(secondary.size(), 2);
    EXPECT_EQ(secondary[0].branch.pc, ret.pc);
    EXPECT_TRUE(secondary[0].branch.isReturn);
    EXPECT_EQ(secondary[0].branch.target, 0);
    EXPECT_TRUE(secondary[1].branch.isDirect);
}

TEST_F(BoomerangFidelityTest, NextTwoOnlyOnInitialL1IMiss)
{
    start();
    ASSERT_EQ(requests.size(), 1);
    EXPECT_TRUE(requests[0].probe);
    plugin->onAlgoPrefetchFailed(0, line, requests[0].tag, requests[0].id);

    requests.clear();
    inL1I = false;
    start(); // Let the failed prediction proceed once before retrying.
    start();
    ASSERT_EQ(requests.size(), 3);
    EXPECT_TRUE(requests[0].probe);
    for (unsigned i = 1; i < requests.size(); ++i) {
        EXPECT_EQ(requests[i].lineVaddr, line + 64 * i);
        EXPECT_FALSE(requests[i].probe);
        EXPECT_NE(requests[i].tag, requests[0].tag);
    }

    // A Next-2 response can fill the PB while the demand probe is pending.
    decoded = {direct(line + 68, true)};
    plugin->onLineAvailable(eventFor(requests[1]));
    EXPECT_TRUE(plugin->isBlockingBpuForProbe(0));
    EXPECT_TRUE(inserts.empty());
    const auto buffered = lookup(line + 64);
    ASSERT_EQ(buffered.size(), 1);
    EXPECT_EQ(buffered.front().ctr, -1);
}

TEST_F(BoomerangFidelityTest, TranslationFailureDoesNotStartProbe)
{
    canTranslate = false;
    start();
    EXPECT_TRUE(requests.empty());
    EXPECT_FALSE(plugin->isBlockingBpuForProbe(0));
}

TEST_F(BoomerangFidelityTest, ConditionalTerminatorStartsWeaklyNotTaken)
{
    auto trained = BTBEntry(direct(line + 8, true));
    trained.ctr = 1;
    resident.push_back(trained);
    decoded = {direct(line + 8, true), direct(line + 12, true)};

    // Section IV-B ends the block at the first branch, regardless of TAGE.
    cb.hooks.queryTageDirection = [](
        ThreadID, uint8_t, Addr, const BTBEntry &, bool &taken)
    {
        taken = false;
        return true;
    };
    start();
    ASSERT_EQ(requests.size(), 1);
    plugin->onLineAvailable(eventFor(requests.front()));
    EXPECT_FALSE(plugin->isBlockingBpuForProbe(0));
    EXPECT_TRUE(inserts.empty());
    EXPECT_EQ(resident.front().ctr, 1);

    const auto buffered = lookup(line);
    ASSERT_EQ(buffered.size(), 1);
    EXPECT_EQ(buffered.front().branch.pc, line + 12);
    EXPECT_EQ(buffered.front().ctr, -1);

    decoded = {direct(line + 68, true), direct(line + 72, true)};
    start(line + 64);
    ASSERT_EQ(requests.size(), 2);
    plugin->onLineAvailable(eventFor(requests.back()));
    EXPECT_FALSE(plugin->isBlockingBpuForProbe(0));
    ASSERT_EQ(inserts.size(), 2);
    EXPECT_EQ(inserts.back().first.branch.pc, line + 68);
    EXPECT_EQ(inserts.back().first.ctr, -1);
    EXPECT_TRUE(inserts.back().second);
}

TEST_F(BoomerangFidelityTest, SquashDropsStaleProbeAndNextTwoResponses)
{
    inL1I = false;
    start();
    ASSERT_EQ(requests.size(), 3);
    const auto staleProbe = eventFor(requests[0]);
    const auto staleNext = eventFor(requests[1]);
    plugin->onSquash(0, 0, line);
    EXPECT_FALSE(plugin->isBlockingBpuForProbe(0));

    inL1I = true;
    start();
    ASSERT_EQ(requests.size(), 4);
    const auto current = eventFor(requests.back());
    EXPECT_NE(staleProbe.algoTag, current.algoTag);

    decoded = {direct(line + 4)};
    plugin->onLineAvailable(staleProbe);
    decoded = {direct(line + 68)};
    plugin->onLineAvailable(staleNext);
    EXPECT_TRUE(plugin->isBlockingBpuForProbe(0));
    EXPECT_TRUE(inserts.empty());
    EXPECT_EQ(plugin->getStats().linesScanned, 0);

    decoded = {direct(line + 4), direct(line + 8, true)};
    plugin->onLineAvailable(current);
    EXPECT_FALSE(plugin->isBlockingBpuForProbe(0));
    EXPECT_EQ(plugin->getStats().sideBufferInserts, 1);
    plugin->onInvalidateFalseBranch(0, asidHash, line + 8);
    EXPECT_EQ(plugin->getStats().falseBranchesInvalidated, 1);
    EXPECT_TRUE(lookup(line).empty());
}

TEST_F(BoomerangFidelityTest, CodeSyncReleasesProbeAndClearsBuffer)
{
    inL1I = false;
    start();
    ASSERT_EQ(requests.size(), 3);
    const auto stale = eventFor(requests.front());
    const auto nextTwo = eventFor(requests[1]);
    decoded = {direct(line + 68)};
    plugin->onLineAvailable(nextTwo);
    EXPECT_TRUE(plugin->isBlockingBpuForProbe(0));
    ASSERT_EQ(plugin->getStats().sideBufferInserts, 1);

    // Passive FDIP fills are ignored in full_probe mode.
    auto fdip = stale;
    fdip.isAlgoPrefetch = false;
    fdip.isFdip = true;
    decoded = {direct(line + 4)};
    plugin->onLineAvailable(fdip);
    EXPECT_EQ(plugin->getStats().sideBufferInserts, 1);

    plugin->onCodeSyncBarrier(0, fullAsid, ++codeEpoch);
    EXPECT_FALSE(plugin->isBlockingBpuForProbe(0));
    plugin->onLineAvailable(nextTwo);
    EXPECT_TRUE(lookup(line + 64).empty());

    inL1I = true;
    start();
    ASSERT_EQ(requests.size(), 4);
    auto wrongAsid = eventFor(requests.back());
    wrongAsid.fullAsid ^= 0x100;
    plugin->onLineAvailable(wrongAsid);
    plugin->onLineAvailable(stale);
    EXPECT_TRUE(plugin->isBlockingBpuForProbe(0));
    EXPECT_TRUE(inserts.empty());
    plugin->onLineAvailable(eventFor(requests.back()));
    EXPECT_FALSE(plugin->isBlockingBpuForProbe(0));
}

TEST_F(BoomerangFidelityTest, ProbeTimeoutReleasesExternalWaiter)
{
    std::vector<uint64_t> canceled;
    cb.cancel = [&](uint64_t id) {
        canceled.push_back(id);
        EXPECT_FALSE(plugin->isBlockingBpuForProbe(0));
        const auto &req = requests.front();
        plugin->onAlgoPrefetchFailed(0, req.lineVaddr, req.tag, id);
    };
    start();
    ASSERT_EQ(requests.size(), 1);
    for (unsigned i = 0; i <= 256; ++i) {
        plugin->tick(0);
    }
    EXPECT_FALSE(plugin->isBlockingBpuForProbe(0));
    EXPECT_EQ(canceled, (std::vector<uint64_t>{requests.front().id}));
    EXPECT_FALSE(plugin->retryPredictionAfterProbe(0));
    plugin->tick(0);
    EXPECT_EQ(canceled.size(), 1u);
}

TEST_F(BoomerangFidelityTest, NextBlockSubmissionStopsOnRejection)
{
    inL1I = false;
    cfg.nextBlocks = 8;
    unsigned attempts = 0;
    cb.issue = [&](const InstPrefetchRequest &) -> uint64_t {
        return ++attempts == 1 ? 1 : 0;
    };
    start();
    EXPECT_EQ(attempts, 2u);
}

TEST_F(BoomerangFidelityTest, ColdFallthroughRequiresKnownEntryPhase)
{
    BtbPredecoder predecoder;
    std::array<uint8_t, 64> bytes{};
    for (unsigned i = 0; i < bytes.size(); i += 2) {
        bytes[i] = 0x01;
    }
    bytes[1] = 0xa0;
    bytes[0] = 0x05;
    bytes[3] = 0x80;
    cb.hooks.predecodeLineSynced = [&](
        ThreadID, uint16_t asid, uint32_t epoch, Addr vaddr, Addr,
        bool, bool hasAnchor, Addr anchor, bool ctrl,
        std::vector<BranchInfo> &out, bool &full, bool &missing)
    {
        predecoder.decodeRiscvLineSynced(
            asid, epoch, vaddr, bytes.data(), false, 0, hasAnchor,
            anchor, ctrl, out, full, missing);
    };
    cfg.maxWalkLines = 1;
    start(line, false);
    ASSERT_EQ(requests.size(), 1);
    EXPECT_FALSE(requests.front().controlTarget);
    plugin->onLineAvailable(eventFor(requests.front()));
    EXPECT_TRUE(inserts.empty());

    start(line, true);
    ASSERT_EQ(requests.size(), 2);
    EXPECT_TRUE(requests.back().controlTarget);
    plugin->onLineAvailable(eventFor(requests.back()));
    ASSERT_FALSE(inserts.empty());
    EXPECT_EQ(inserts.front().first.branch.pc, line);
}

TEST_F(BoomerangFidelityTest, BranchlessFallthroughAllowsControlTarget)
{
    BtbPredecoder predecoder;
    std::array<uint8_t, 64> previous{};
    std::array<uint8_t, 64> bytes{};
    for (size_t i = 0; i < bytes.size(); i += 2) {
        previous[i] = bytes[i] = 0x01; // C.NOP
    }
    previous[62] = 0x13; // Low parcel of a straddling ADDI.
    bytes[0] = 0x05;
    bytes[1] = 0xa0; // C.J +32 when entered at an explicit target.

    std::vector<BranchInfo> branches;
    bool full = false;
    bool missing = false;
    predecoder.decodeRiscvLineSynced(
        fullAsid, codeEpoch, line - 64, previous.data(), true, 0xa005,
        true, line - 64, true, branches, full, missing);
    ASSERT_TRUE(full);
    ASSERT_TRUE(branches.empty());

    cb.hooks.predecodeLineSynced = [&](
        ThreadID, uint16_t asid, uint32_t epoch, Addr vaddr, Addr,
        bool, bool hasAnchor, Addr anchor, bool ctrl,
        std::vector<BranchInfo> &out, bool &decodedLine, bool &missingTail) {
        predecoder.decodeRiscvLineSynced(
            asid, epoch, vaddr, bytes.data(), false, 0, hasAnchor, anchor,
            ctrl, out, decodedLine, missingTail);
        EXPECT_EQ(decodedLine, !ctrl);
    };
    cfg.maxWalkLines = 1;
    start(line, false);
    ASSERT_EQ(requests.size(), 1u);
    plugin->onLineAvailable(eventFor(requests.back()));
    EXPECT_TRUE(inserts.empty());

    start(line, false); // Consume skipOnce.
    start(line, false); // The branchless filter still blocks fallthrough.
    ASSERT_EQ(requests.size(), 1u);

    start(line, true);
    ASSERT_EQ(requests.size(), 2u);
    EXPECT_TRUE(requests.back().controlTarget);
    plugin->onLineAvailable(eventFor(requests.back()));
    EXPECT_FALSE(plugin->isBlockingBpuForProbe(0));
    ASSERT_EQ(inserts.size(), 1u);
    EXPECT_EQ(inserts.front().first.branch.pc, line);
    EXPECT_EQ(inserts.front().first.branch.size, 2u);

    bool skip0 = false;
    ASSERT_TRUE(predecoder.lookupRvcLineEntryPhase(
        fullAsid, line, skip0, codeEpoch));
    EXPECT_TRUE(skip0);
    predecoder.decodeRiscvLineSynced(
        fullAsid, codeEpoch, line, bytes.data(), false, 0, true, line,
        false, branches, full, missing);
    EXPECT_TRUE(branches.empty());
    EXPECT_TRUE(full);
    ASSERT_TRUE(predecoder.lookupRvcLineEntryPhase(
        fullAsid, line, skip0, codeEpoch));
    EXPECT_TRUE(skip0);
}

TEST_F(BoomerangFidelityTest, IncompleteEmptyLineCanBeProbedAgain)
{
    cfg.maxWalkLines = 1;
    cb.decode = [](const BtbPredecodeRequest &) {
        return BtbPredecodeResult{};
    };
    start();
    plugin->onLineAvailable(eventFor(requests.back()));
    start();
    start();
    EXPECT_EQ(requests.size(), 2);
}

TEST_F(BoomerangFidelityTest, ContinuationUsesLearnedRvcEntryPhase)
{
    BtbPredecoder predecoder;
    std::array<uint8_t, 64> first{};
    std::array<uint8_t, 64> second{};
    for (unsigned i = 0; i < first.size(); i += 2) {
        first[i] = second[i] = 0x01; // C.NOP
    }
    first[62] = 0x13; // Low parcel of a cross-line ADDI.
    second[0] = 0x01;
    second[1] = 0xa0; // Looks like C.J if treated as an instruction start.
    second[8] = 0x82;
    second[9] = 0x80; // C.JR ra

    cb.hooks.predecodeLineSynced = [&](
        ThreadID, uint16_t asid, uint32_t epoch, Addr vaddr, Addr,
        bool allowNextLineRead, bool hasAnchor, Addr anchor, bool ctrl,
        std::vector<BranchInfo> &out, bool &full, bool &missingTail)
    {
        EXPECT_EQ(asid, fullAsid);
        EXPECT_EQ(epoch, codeEpoch);
        EXPECT_TRUE(hasAnchor);
        EXPECT_EQ(anchor, vaddr == line ? line + 16 : line + 64);
        EXPECT_EQ(ctrl, vaddr == line);
        const auto &bytes = vaddr == line ? first : second;
        const uint16_t highParcel = second[0] | (uint16_t(second[1]) << 8);
        predecoder.decodeRiscvLineSynced(
            asid, epoch, vaddr, bytes.data(), allowNextLineRead, highParcel,
            hasAnchor, anchor, ctrl, out, full, missingTail);
    };

    start(line + 16);
    ASSERT_EQ(requests.size(), 1);
    plugin->onLineAvailable(eventFor(requests.front()));
    EXPECT_TRUE(plugin->isBlockingBpuForProbe(0));
    ASSERT_EQ(requests.size(), 2);
    plugin->onLineAvailable(eventFor(requests.back()));
    EXPECT_FALSE(plugin->isBlockingBpuForProbe(0));
    ASSERT_EQ(inserts.size(), 1);
    EXPECT_EQ(inserts.front().first.branch.pc, line + 72);
    EXPECT_TRUE(inserts.front().first.branch.isReturn);
    EXPECT_EQ(plugin->getStats().storageBytes, 336);
    EXPECT_EQ(plugin->getStats().auxAdaptationBytes,
              BtbPredecoder::rvcPhaseTableHardwareBytes());

    // Change the straddling instruction to JAL x0, +8. Its line must
    // be revisited before the walk can select the return in the next line.
    plugin->onCodeSyncBarrier(0, fullAsid, ++codeEpoch);
    first[62] = 0x6f;
    second[0] = 0x80;
    second[1] = 0x00;
    start(line + 16);
    ASSERT_EQ(requests.size(), 3);
    plugin->onLineAvailable(eventFor(requests.back()));
    EXPECT_TRUE(plugin->isBlockingBpuForProbe(0));
    ASSERT_EQ(requests.size(), 4);
    plugin->onLineAvailable(eventFor(requests.back()));
    EXPECT_FALSE(plugin->isBlockingBpuForProbe(0));
    ASSERT_EQ(inserts.size(), 2);
    EXPECT_EQ(inserts.back().first.branch.pc, line + 62);
    EXPECT_EQ(inserts.back().first.branch.target, line + 70);
}

TEST_F(BoomerangFidelityTest, FdipReturnUsesBufferWithoutRvcStorage)
{
    cfg.mode = "fdip_return";
    start(line, true, false);
    EXPECT_TRUE(requests.empty());
    EXPECT_EQ(plugin->getStats().storageBytes, 336);
    EXPECT_EQ(plugin->getStats().auxAdaptationBytes, 0);

    auto ev = eventFor({line, line, 0, false, 0, true});
    ev.isAlgoPrefetch = false;
    ev.isFdip = true;
    decoded = {direct(line + 4, true)};
    plugin->onLineAvailable(ev);
    EXPECT_TRUE(inserts.empty());
    const auto buffered = lookup(line);
    ASSERT_EQ(buffered.size(), 1);
    EXPECT_EQ(buffered.front().ctr, -1);
}

} // namespace test
} // namespace btb_pred
} // namespace branch_prediction
} // namespace gem5
