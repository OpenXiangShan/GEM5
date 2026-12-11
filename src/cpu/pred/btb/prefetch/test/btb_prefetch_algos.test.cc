/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <gtest/gtest.h>

#include <cstring>
#include <map>
#include <vector>

#include "cpu/pred/btb/ftq.hh"
#include "cpu/pred/btb/mbtb.hh"
#include "cpu/pred/btb/prefetch/boomerang.hh"
#include "cpu/pred/btb/prefetch/btb_predecoder.hh"
#include "cpu/pred/btb/prefetch/divconq.hh"
#include "cpu/pred/btb/prefetch/ferret.hh"
#include "cpu/pred/btb/prefetch/phantom.hh"
#include "cpu/pred/btb/prefetch/skia.hh"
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

uint32_t
encodeJal(unsigned rd, int32_t offset)
{
    const uint32_t u = static_cast<uint32_t>(offset);
    const uint32_t b20 = (u >> 20) & 0x1;
    const uint32_t b10_1 = (u >> 1) & 0x3ff;
    const uint32_t b11 = (u >> 11) & 0x1;
    const uint32_t b19_12 = (u >> 12) & 0xff;
    return (b20 << 31) | (b10_1 << 21) | (b11 << 20) |
           (b19_12 << 12) | ((rd & 0x1f) << 7) | 0x6fU;
}

uint32_t
encodeJalr(unsigned rd, unsigned rs1, int32_t imm12 = 0)
{
    const uint32_t u = static_cast<uint32_t>(imm12) & 0xfffU;
    return (u << 20) | ((rs1 & 0x1f) << 15) | ((rd & 0x1f) << 7) | 0x67U;
}

uint32_t
encodeBeq(unsigned rs1, unsigned rs2, int32_t offset)
{
    const uint32_t u = static_cast<uint32_t>(offset);
    const uint32_t b12 = (u >> 12) & 0x1;
    const uint32_t b10_5 = (u >> 5) & 0x3f;
    const uint32_t b4_1 = (u >> 1) & 0xf;
    const uint32_t b11 = (u >> 11) & 0x1;
    return (b12 << 31) | (b10_5 << 25) | ((rs2 & 0x1f) << 20) |
           ((rs1 & 0x1f) << 15) | (b4_1 << 8) | (b11 << 7) | 0x63U;
}

uint16_t
encodeCJr(unsigned rs1)
{
    return static_cast<uint16_t>((0x8U << 12) | ((rs1 & 0x1f) << 7) | 0x2U);
}

uint16_t
encodeCJ(int32_t offset)
{
    const uint32_t u = static_cast<uint32_t>(offset);
    uint16_t bits = 0;
    bits |= ((u >> 11) & 1U) << 12;
    bits |= ((u >> 4) & 1U) << 11;
    bits |= ((u >> 8) & 3U) << 9;
    bits |= ((u >> 10) & 1U) << 8;
    bits |= ((u >> 6) & 1U) << 7;
    bits |= ((u >> 7) & 1U) << 6;
    bits |= ((u >> 1) & 7U) << 3;
    bits |= ((u >> 5) & 1U) << 2;
    return static_cast<uint16_t>((0x5U << 13) | bits | 0x1U);
}

void
writeLe16(uint8_t *buf, size_t off, uint16_t v)
{
    std::memcpy(buf + off, &v, sizeof(v));
}

void
writeLe32(uint8_t *buf, size_t off, uint32_t v)
{
    std::memcpy(buf + off, &v, sizeof(v));
}

BranchOutcome
makeOutcome(ThreadID tid, FetchTargetId ftqId, InstSeqNum seq,
            const BranchInfo &br, bool taken, Addr actualTarget)
{
    BranchInfo actual = br;
    if (taken) {
        actual.target = actualTarget;
    }
    return BranchOutcome(tid, ftqId, seq, actual, taken, false);
}

} // namespace

TEST(BtbPrefetchAlgosTest, PredecoderRiscvAndShadowAndTraceModes)
{
    uint8_t line[64];
    for (size_t i = 0; i < 64; i += 2) {
        writeLe16(line, i, 0x0001); // C.NOP (2B)
    }

    const Addr base = 0x80001000ULL;
    // Head [0x00, 0x10): C.J +0x40 at +0x04
    writeLe16(line, 0x04, encodeCJ(0x40));
    // Active region [0x10, 0x20): BEQ +0x80 at +0x14
    writeLe32(line, 0x14, encodeBeq(10, 11, 0x80));
    // Tail [0x20, 0x40): JAL x1, +0x200 (call) at +0x24,
    // JALR x1, x6, 0 (indirect call) at +0x28, C.JR x1 (ret) at +0x30,
    // and cross-line 32b JAL x0, +0x100 straddling offset 62..65
    writeLe32(line, 0x24, encodeJal(1, 0x200));
    writeLe32(line, 0x28, encodeJalr(1, 6, 0));
    writeLe16(line, 0x30, encodeCJr(1));
    const uint32_t crossJal = encodeJal(0, 0x100);
    writeLe16(line, 62, static_cast<uint16_t>(crossJal & 0xffffU));
    const uint16_t nextParcel = static_cast<uint16_t>(crossJal >> 16);

    std::vector<BranchInfo> fullDecoded;
    BtbPredecoder::decodeRiscvLine(base, line, true, nextParcel, fullDecoded);
    ASSERT_EQ(fullDecoded.size(), 6u);
    EXPECT_EQ(fullDecoded[0].pc, base + 0x04);
    EXPECT_TRUE(fullDecoded[0].isDirect && !fullDecoded[0].isCond);
    EXPECT_EQ(fullDecoded[0].target, base + 0x44);

    EXPECT_EQ(fullDecoded[1].pc, base + 0x14);
    EXPECT_TRUE(fullDecoded[1].isCond && fullDecoded[1].isDirect);

    EXPECT_EQ(fullDecoded[2].pc, base + 0x24);
    EXPECT_TRUE(fullDecoded[2].isCall && fullDecoded[2].isDirect);

    EXPECT_EQ(fullDecoded[3].pc, base + 0x28);
    EXPECT_TRUE(fullDecoded[3].isCall && fullDecoded[3].isIndirect);

    EXPECT_EQ(fullDecoded[4].pc, base + 0x30);
    EXPECT_TRUE(fullDecoded[4].isReturn && fullDecoded[4].isIndirect);

    EXPECT_EQ(fullDecoded[5].pc, base + 62);
    EXPECT_EQ(fullDecoded[5].size, 4);
    EXPECT_EQ(fullDecoded[5].target, base + 62 + 0x100);

    // Shadow decode excluding active [base + 0x10, base + 0x20)
    std::vector<BranchInfo> shadowDecoded;
    BtbPredecoder::decodeRiscvShadowRegions(
        base, line, true, nextParcel, base + 0x10, base + 0x20,
        /*doHead=*/true, /*doTail=*/true, shadowDecoded);
    ASSERT_EQ(shadowDecoded.size(), 4u);
    for (const auto &br : shadowDecoded) {
        EXPECT_NE(br.pc, base + 0x14);
    }

    // Trace dictionary lookup parity
    BtbPredecoder tracePre;
    tracePre.configureTraceMode(
        true, BtbPredecoder::TracePredecodeMode::OnlineSeen);
    for (const auto &br : fullDecoded) {
        tracePre.recordTraceBranch(br);
    }
    std::vector<BranchInfo> traceShadow;
    tracePre.lookupTraceShadowRegions(
        base, base + 0x10, base + 0x20, true, true, traceShadow);
    ASSERT_EQ(traceShadow.size(), 5u);
}

TEST(BtbPrefetchAlgosTest, ExplicitLineEntryOverridesCachedSkipZero)
{
    uint8_t line[64];
    for (size_t i = 0; i < 64; i += 2) {
        writeLe16(line, i, 0x0001);
    }
    const Addr base = 0x80001000;
    writeLe16(line, 0, encodeCJ(0x40));
    BtbPredecoder predecoder;
    predecoder.recordRvcLineEntryPhase(1, base, true, 0);
    std::vector<BranchInfo> decoded;
    bool full = false;
    bool missing = false;
    predecoder.decodeRiscvLineSynced(
        1, 0, base, line, false, 0, true, base, true,
        decoded, full, missing);
    ASSERT_EQ(decoded.size(), 1u);
    EXPECT_EQ(decoded.front().pc, base);
    EXPECT_FALSE(full);
    bool skip0 = false;
    EXPECT_TRUE(predecoder.lookupRvcLineEntryPhase(1, base, skip0, 0));
    EXPECT_TRUE(skip0);
}

TEST(BtbPrefetchAlgosTest, ShadowControlTargetPreservesCachedSkipZero)
{
    uint8_t prevLine[64];
    uint8_t line[64];
    for (size_t i = 0; i < 64; i += 2) {
        writeLe16(prevLine, i, 0x0001); // C.NOP
        writeLe16(line, i, 0x0001);
    }
    const Addr base = 0x80001000;
    const Addr prevBase = base - sizeof(prevLine);
    const uint16_t asid = 1;
    const uint32_t epoch = 2;
    const uint16_t highParcel = encodeCJ(0x40);
    writeLe16(prevLine, 62, 0x0013); // Low parcel of a 32-bit ADDI.
    writeLe16(line, 0, highParcel);
    writeLe16(line, 2, encodeCJ(0x20));

    BtbPredecoder predecoder;
    std::vector<BranchInfo> decoded;
    bool full = false;
    bool missing = false;
    predecoder.decodeRiscvLineSynced(
        asid, epoch, prevBase, prevLine, true, highParcel,
        true, prevBase, true, decoded, full, missing);
    ASSERT_TRUE(full);
    bool skip0 = false;
    ASSERT_TRUE(predecoder.lookupRvcLineEntryPhase(asid, base, skip0, epoch));
    ASSERT_TRUE(skip0);

    predecoder.decodeRiscvShadowRegionsSynced(
        asid, epoch, base, line, false, 0, true, base, true,
        true, base + 2, false, true, decoded, &missing, &full);
    EXPECT_FALSE(full);
    EXPECT_FALSE(missing);
    EXPECT_TRUE(predecoder.lookupRvcLineEntryPhase(asid, base, skip0, epoch));
    EXPECT_TRUE(skip0);

    predecoder.decodeRiscvLineSynced(
        asid, epoch, base, line, false, 0,
        false, 0, false, decoded, full, missing);
    EXPECT_TRUE(full);
    ASSERT_EQ(decoded.size(), 1u);
    EXPECT_EQ(decoded.front().pc, base + 2);
}

TEST(BtbPrefetchAlgosTest, MidLineControlTargetOverridesCachedDecode)
{
    uint8_t line[64];
    for (size_t i = 0; i < 64; i += 2) {
        writeLe16(line, i, 0x0001); // C.NOP
    }
    const Addr base = 0x80001000;
    writeLe16(line, 0, encodeCJ(0x20));
    writeLe16(line, 2, 0x0013); // Low parcel of a 32-bit instruction.
    writeLe16(line, 4, encodeCJ(0x40));
    BtbPredecoder predecoder;
    predecoder.recordRvcLineEntryPhase(1, base, false, 0);
    std::vector<BranchInfo> decoded;
    bool full = true;
    bool missing = false;
    predecoder.decodeRiscvLineSynced(
        1, 0, base, line, false, 0, true, base + 4, true,
        decoded, full, missing);
    ASSERT_EQ(decoded.size(), 1u);
    EXPECT_EQ(decoded.front().pc, base + 4);
    EXPECT_EQ(decoded.front().target, base + 0x44);
    EXPECT_FALSE(full);
    EXPECT_FALSE(missing);
}

TEST(BtbPrefetchAlgosTest, ConflictingControlTargetDoesNotTeachNextLine)
{
    uint8_t line[64];
    for (size_t i = 0; i < sizeof(line); i += 2) {
        writeLe16(line, i, 0x0013);
    }
    const Addr base = 0x80001000;
    const Addr nextLine = base + sizeof(line);
    const uint16_t asid = 1;
    const uint32_t epoch = 2;

    for (bool shadow : {false, true}) {
        for (Addr offset : {0u, 4u}) {
            SCOPED_TRACE(testing::Message() << "shadow=" << shadow
                         << ", offset=" << offset);
            BtbPredecoder predecoder;
            predecoder.recordRvcLineEntryPhase(asid, base, true, epoch);
            std::vector<BranchInfo> decoded;
            bool full = false;
            bool missing = false;
            const auto scan = [&](Addr entry, bool controlTarget) {
                if (shadow) {
                    predecoder.decodeRiscvShadowRegionsSynced(
                        asid, epoch, base, line, true, 0, true, entry,
                        controlTarget, false, 0, true, false, decoded,
                        &missing, &full);
                } else {
                    predecoder.decodeRiscvLineSynced(
                        asid, epoch, base, line, true, 0, true, entry,
                        controlTarget, decoded, full, missing);
                }
            };

            scan(base + offset, true);
            EXPECT_FALSE(full);
            bool skip0 = false;
            EXPECT_FALSE(predecoder.lookupRvcLineEntryPhase(
                asid, nextLine, skip0, epoch));

            // The sequential scan starts at +2 and crosses the line at +62.
            scan(base, false);
            EXPECT_TRUE(full);
            ASSERT_TRUE(predecoder.lookupRvcLineEntryPhase(
                asid, nextLine, skip0, epoch));
            EXPECT_TRUE(skip0);
        }
    }
}

TEST(BtbPrefetchAlgosTest, FtqTruncateAfterInFlightPreservesFetchHead)
{
    FetchTargetQueue ftq(1, 16);
    for (int i = 0; i < 5; ++i) {
        FetchTarget t;
        t.tid = 0;
        t.startPC = 0x80000000ULL + i * 64ULL;
        t.predEndPC = t.startPC + 64ULL;
        ftq.insert(std::move(t));
    }
    // Advance the demand read pointer.
    ftq.finishTarget(0);
    ASSERT_EQ(ftq.fetchId(0), 2u);
    ASSERT_EQ(ftq.backId(0), 5u);

    // Rescue in-flight FTQ 3 (> fetchId 2): keep 1..3, drop 4..5, preserve
    // fetchId=2
    ftq.truncateAfterInFlight(3, 0);
    EXPECT_EQ(ftq.fetchId(0), 2u);
    EXPECT_EQ(ftq.backId(0), 3u);
}

TEST(BtbPrefetchAlgosTest, SkiaShadowSideBuffersNeverWriteBackToMbtb)
{
    SkiaBtbPrefetcher::Config cfg;
    cfg.suppressMbtbAlloc = true;
    TestPrefetcher<SkiaBtbPrefetcher> plugin(
        std::make_unique<SkiaBtbPrefetcher>(cfg));
    ASSERT_TRUE(plugin);

    MBTB mbtb(128, 20, 4, 2);
    BtbPredecoder pre;
    pre.configureTraceMode(
        true, BtbPredecoder::TracePredecodeMode::StaticPreScan);

    const Addr lineBase = 0x80010000ULL;
    // Head jump, active cond, tail return + tail cond
    BranchInfo headJump;
    headJump.pc = lineBase + 0x04;
    headJump.target = 0x80020000ULL;
    headJump.size = 4;
    headJump.isDirect = true;
    pre.recordTraceBranch(headJump);

    BranchInfo tailRet;
    tailRet.pc = lineBase + 0x34;
    tailRet.size = 2;
    tailRet.isIndirect = true;
    tailRet.isReturn = true;
    pre.recordTraceBranch(tailRet);

    BranchInfo tailCond;
    tailCond.pc = lineBase + 0x38;
    tailCond.target = 0x80030000ULL;
    tailCond.size = 4;
    tailCond.isCond = true;
    tailCond.isDirect = true;
    pre.recordTraceBranch(tailCond);

    MockBtbHost cb;
    cb.decode = [&](const BtbPredecodeRequest &req) {
        return pre.decodeLine(req, false, nullptr, false, 0);
    };
    plugin.bind(cb);
    EXPECT_EQ(plugin->getStats().storageBytes, 12548u);

    mbtb.setSideS3LookupHook(
        [&](ThreadID tid, Addr start, uint8_t asid,
            std::vector<BTBEntry> &entries) {
            plugin->onS3Lookup(tid, start, asid, entries);
        });
    mbtb.setSuppressSideBufferAlloc(plugin->shouldSuppressMbtbAlloc());

    BtbLineAvailableEvent ev;
    ev.tid = 0;
    ev.asidHash = 3;
    ev.fullAsid = 3;
    ev.ftqId = 5;
    ev.hasFtqContext = true;
    ev.entryInThisLine = true;
    ev.entryStartPC = lineBase + 0x10;
    ev.predEndPC = lineBase + 0x20;
    ev.predTaken = true;
    ev.exitInThisLine = true;
    ev.predBranchPC = lineBase + 0x1c;
    ev.predBranchSize = 4;
    ev.actualExitEndPC = ev.predBranchPC + ev.predBranchSize;
    ev.lineVaddr = lineBase;
    ev.isFdip = true;
    plugin->onLineAvailable(ev);

    EXPECT_EQ(plugin->getStats().branchesAdmitted, 2u);
    EXPECT_EQ(plugin->getStats().branchesFilteredOut, 1u);

    // Lookup headJump via MBTB S3 hook
    std::vector<FullBTBPrediction> stagePreds(4);
    for (int s = 0; s < 4; ++s) {
        stagePreds[s].tid = 0;
        stagePreds[s].asidHash = 3;
        stagePreds[s].bbStart = lineBase;
    }
    boost::dynamic_bitset<> hist(64, 0);
    mbtb.putPCHistory(lineBase, hist, stagePreds);
    ASSERT_FALSE(stagePreds[3].btbEntries.empty());
    EXPECT_EQ(stagePreds[3].btbEntries.front().branch.pc, headJump.pc);

    // Commit taken headJump -> MBTB must remain empty due to Skia suppression!
    FetchTarget stream;
    stream.tid = 0;
    stream.asidHash = 3;
    stream.startPC = lineBase;
    stream.predMetas[0] = mbtb.getPredictionMeta(0);
    PreparedUpdate upd(
        {makeOutcome(0, 5, 1, headJump, true, headJump.target)});
    mbtb.update(PredictionUpdateContext(stream), upd);

    auto nativeEntries = mbtb.lookupEntriesNoSideEffect(lineBase, 0, 3);
    EXPECT_TRUE(nativeEntries.empty());
}

TEST(BtbPrefetchAlgosTest, SmartScoutFilterRescueAndGraduation)
{
    SmartScoutBtbPrefetcher::Config cfg;
    cfg.predecodeCycles = 2;
    TestPrefetcher<SmartScoutBtbPrefetcher> plugin(
        std::make_unique<SmartScoutBtbPrefetcher>(cfg));
    ASSERT_TRUE(plugin);

    uint64_t cycle = 10;
    BtbPredecoder pre;
    pre.configureTraceMode(
        true, BtbPredecoder::TracePredecodeMode::StaticPreScan);
    const Addr lineBase = 0x80040000ULL;

    BranchInfo uncondCall;
    uncondCall.pc = lineBase + 0x08;
    uncondCall.target = 0x80050000ULL;
    uncondCall.size = 4;
    uncondCall.isDirect = true;
    uncondCall.isCall = true;
    pre.recordTraceBranch(uncondCall);

    BranchInfo coldCond;
    coldCond.pc = lineBase + 0x18;
    coldCond.target = 0x80060000ULL;
    coldCond.size = 4;
    coldCond.isCond = true;
    coldCond.isDirect = true;
    pre.recordTraceBranch(coldCond);

    // Train coldCond not-taken twice so DC-Filter drops to 0
    plugin->onCommitBlock(
        0, 1, lineBase, 1,
        {makeOutcome(0, 1, 1, coldCond, false, coldCond.pc + 4)});
    plugin->onCommitBlock(
        0, 2, lineBase, 1,
        {makeOutcome(0, 2, 2, coldCond, false, coldCond.pc + 4)});

    Addr rescuedTarget = 0;
    std::vector<BTBEntry> graduatedToMbtb;

    MockBtbHost cb;
    cb.hooks.curCycle = [&]() { return cycle; };
    cb.hooks.predecodeLine = [&](
        ThreadID, Addr lv, Addr, std::vector<BranchInfo> &out) {
        pre.lookupTraceLine(lv, out);
    };
    cb.hooks.queryTageDirection = [&](
        ThreadID, uint8_t, Addr, const BTBEntry &, bool &taken) {
        taken = false;
        return true;
    };
    cb.hooks.lookupMbtbNoSideEffect = [](ThreadID, uint8_t, Addr) {
        return std::vector<BTBEntry>{};
    };
    cb.hooks.tryEarlyFtqRescue = [&](
        ThreadID, FetchTargetId id, const BTBEntry &br) {
        if (id == 7) {
            rescuedTarget = br.branch.target;
            return true;
        }
        return false;
    };
    cb.hooks.insertMbtbEntry = [&](ThreadID, uint8_t, const BTBEntry &e) {
        graduatedToMbtb.push_back(e);
    };
    plugin.bind(cb);
    EXPECT_EQ(plugin->getStats().storageBytes, 19520u);

    BtbLineAvailableEvent ev;
    ev.tid = 0;
    ev.asidHash = 1;
    ev.fullAsid = 1;
    ev.ftqId = 7;
    ev.hasFtqContext = true;
    ev.entryInThisLine = true;
    ev.entryStartPC = lineBase;
    ev.predEndPC = lineBase + 64;
    ev.predTaken = false;
    ev.exitInThisLine = false;
    ev.actualExitEndPC = ev.predEndPC;
    ev.lineVaddr = lineBase;
    ev.isFdip = true;
    plugin->onLineAvailable(ev);

    // Before 2 cycles: not yet predecoded
    cycle = 11;
    plugin->tick(0);
    EXPECT_EQ(plugin->getStats().ftqEarlyRescues, 0u);

    // At cycle 12: predecodes, filters coldCond, rescues FTQ 7 via uncondCall
    cycle = 12;
    plugin->tick(0);
    EXPECT_EQ(plugin->getStats().ftqEarlyRescues, 1u);
    EXPECT_EQ(rescuedTarget, uncondCall.target);
    EXPECT_EQ(plugin->getStats().branchesAdmitted, 1u);
    EXPECT_EQ(plugin->getStats().branchesFilteredOut, 1u);

    // Commit taken uncondCall -> graduates from UDB into MBTB
    plugin->onCommitBlock(
        0, 7, lineBase, 1,
        {makeOutcome(0, 7, 3, uncondCall, true, uncondCall.target)});
    ASSERT_EQ(graduatedToMbtb.size(), 1u);
    EXPECT_EQ(graduatedToMbtb.front().branch.pc, uncondCall.pc);
}

TEST(BtbPrefetchAlgosTest, BoomerangProbeStallAndPrefetchBuffer)
{
    BoomerangBtbPrefetcher::Config cfg;
    cfg.mode = "full_probe";
    TestPrefetcher<BoomerangBtbPrefetcher> plugin(
        std::make_unique<BoomerangBtbPrefetcher>(cfg));
    ASSERT_TRUE(plugin);

    uint64_t cycle = 1;
    BtbPredecoder pre;
    pre.configureTraceMode(
        true, BtbPredecoder::TracePredecodeMode::StaticPreScan);
    const Addr lineBase = 0x80070000ULL;

    BranchInfo br1;
    br1.pc = lineBase + 0x08;
    br1.target = 0x80080000ULL;
    br1.size = 4;
    br1.isDirect = true;
    pre.recordTraceBranch(br1);

    BranchInfo br2;
    br2.pc = lineBase + 0x20;
    br2.target = 0x80090000ULL;
    br2.size = 4;
    br2.isDirect = true;
    pre.recordTraceBranch(br2);

    std::vector<Addr> prefetchedLines;
    std::vector<BTBEntry> mbtbStore;

    MockBtbHost cb;
    cb.hooks.curCycle = [&]() { return cycle; };
    cb.hooks.predecodeLine = [&](
        ThreadID, Addr lv, Addr, std::vector<BranchInfo> &out) {
        pre.lookupTraceLine(lv, out);
    };
    cb.hooks.issueInstPrefetch = [&](
        ThreadID, Addr lv, Addr, uint8_t, uint8_t, bool) {
        prefetchedLines.push_back(lv);
        return true;
    };
    cb.hooks.lookupMbtbNoSideEffect = [&](ThreadID, uint8_t, Addr) {
        return mbtbStore;
    };
    cb.hooks.insertMbtbEntry = [&](ThreadID, uint8_t, const BTBEntry &e) {
        mbtbStore.push_back(e);
    };
    plugin.bind(cb);
    EXPECT_EQ(plugin->getStats().storageBytes, 336u);

    FullBTBPrediction missPred;
    missPred.bbStart = lineBase;
    plugin->onS3PredictionFinalized(0, lineBase, 2, missPred, false);
    EXPECT_TRUE(plugin->isBlockingBpuForProbe(0));
    EXPECT_EQ(prefetchedLines.size(), 3u); // Probe + Next-2-Blocks

    ++cycle;
    plugin->tick(0);
    EXPECT_EQ(plugin->getStats().bpuProbeStallCycles, 1u);

    BtbLineAvailableEvent probeDone;
    probeDone.tid = 0;
    probeDone.asidHash = 2;
    probeDone.lineVaddr = lineBase;
    probeDone.isAlgoPrefetch = true;
    probeDone.algoTag = 1;
    probeDone.requestId = 1;
    plugin->onLineAvailable(probeDone);

    EXPECT_FALSE(plugin->isBlockingBpuForProbe(0));
    ASSERT_EQ(mbtbStore.size(), 1u);
    EXPECT_EQ(mbtbStore.front().branch.pc, br1.pc);

    // Secondary branch br2 is buffered in PB and supplied on S3 lookup
    std::vector<BTBEntry> s3Entries;
    plugin->onS3Lookup(0, lineBase + 0x10, 2, s3Entries);
    ASSERT_EQ(s3Entries.size(), 1u);
    EXPECT_EQ(s3Entries.front().branch.pc, br2.pc);
}

TEST(BtbPrefetchAlgosTest, DivConqSeqAndDisChainingAndBtbPb)
{
    DivConqBtbPrefetcher::Config cfg;
    TestPrefetcher<DivConqBtbPrefetcher> plugin(
        std::make_unique<DivConqBtbPrefetcher>(cfg));
    ASSERT_TRUE(plugin);
    EXPECT_TRUE(plugin->needsDemandTagObservation());

    BtbPredecoder pre;
    pre.configureTraceMode(
        true, BtbPredecoder::TracePredecodeMode::StaticPreScan);
    const Addr srcLine = 0x800a0000ULL;
    const Addr dstLine = 0x800b0000ULL;

    BranchInfo jump;
    jump.pc = srcLine + 0x10;
    jump.target = dstLine + 0x08;
    jump.size = 4;
    jump.isDirect = true;
    pre.recordTraceBranch(jump);

    BranchInfo dstBr;
    dstBr.pc = dstLine + 0x08;
    dstBr.target = 0x800c0000ULL;
    dstBr.size = 4;
    dstBr.isDirect = true;
    pre.recordTraceBranch(dstBr);

    std::vector<Addr> issuedPrefetches;
    std::vector<BTBEntry> mbtbBackfilled;

    bool dstInL1I = false;
    MockBtbHost cb;
    cb.hooks.predecodeLine = [&](
        ThreadID, Addr lv, Addr, std::vector<BranchInfo> &out) {
        pre.lookupTraceLine(lv, out);
    };
    cb.hooks.issueInstPrefetch = [&](
        ThreadID, Addr lv, Addr, uint8_t, uint8_t, bool) {
        issuedPrefetches.push_back(lv);
        return true;
    };
    cb.hooks.isLineInL1I = [&](Addr paddr, bool) {
        return paddr == srcLine || (dstInL1I && paddr == dstLine);
    };
    cb.hooks.lookupMbtbNoSideEffect = [](ThreadID, uint8_t, Addr) {
        return std::vector<BTBEntry>{};
    };
    cb.hooks.insertMbtbEntry = [&](ThreadID, uint8_t, const BTBEntry &e) {
        mbtbBackfilled.push_back(e);
    };
    plugin.bind(cb);
    EXPECT_EQ(plugin->getStats().storageBytes, 8627u);

    // Demand-fetch jump in srcLine, followed by L1I miss on dstLine -> trains
    // DisTable
    plugin->onDemandInstructionFetched(0, jump.pc, jump);
    plugin->onL1IDemandAccess(0, dstLine, dstLine, false, /*cacheHit=*/false,
                              /*wasPrefetched=*/false, /*wrongPath=*/false,
                             false);
    plugin->onL1IFill(0, srcLine, srcLine, false, false);

    // Next time srcLine is demand-accessed on a hit, DisTable triggers dstLine
    // prefetch
    issuedPrefetches.clear();
    plugin->onL1IDemandAccess(0, srcLine, srcLine, false, /*cacheHit=*/true,
                              /*wasPrefetched=*/false, /*wrongPath=*/false,
                             false);
    plugin->tick(0);
    EXPECT_NE(std::find(issuedPrefetches.begin(), issuedPrefetches.end(),
                        dstLine),
              issuedPrefetches.end());

    // Arrival of dstLine populates BTB PB and supplies S3 lookup
    dstInL1I = true;
    BtbLineAvailableEvent ev;
    ev.tid = 0;
    ev.asidHash = 0;
    ev.lineVaddr = dstLine;
    ev.linePaddr = dstLine;
    ev.isAlgoPrefetch = true;
    ev.algoTag = 3;
    plugin->onLineAvailable(ev);

    std::vector<BTBEntry> s3Entries;
    plugin->onS3Lookup(0, dstLine, 0, s3Entries);
    ASSERT_EQ(s3Entries.size(), 1u);
    EXPECT_EQ(s3Entries.front().branch.pc, dstBr.pc);
    EXPECT_EQ(mbtbBackfilled.size(), 1u);
}

TEST(BtbPrefetchAlgosTest, FerretAltChainToUbtbAndMarkovBaseline)
{
    // 1. BTB-Ferret (586 B)
    {
        FerretBtbPrefetcher::Config cfg;
        TestPrefetcher<FerretBtbPrefetcher> plugin(
            std::make_unique<FerretBtbPrefetcher>(cfg));
        ASSERT_TRUE(plugin);

        uint64_t cycle = 1;
        std::map<Addr, BTBEntry> ubtb;
        std::map<Addr, BTBEntry> mbtbMap;

        BTBEntry condA;
        condA.valid = true;
        condA.branch.pc = 0x80100008ULL;
        condA.branch.target = 0x80200000ULL;
        condA.branch.size = 4;
        condA.branch.isCond = true;
        condA.branch.isDirect = true;
        condA.ctr = 1;
        mbtbMap[0x80100000ULL] = condA;

        BTBEntry altSucc;
        altSucc.valid = true;
        altSucc.branch.pc = 0x80100018ULL;
        altSucc.branch.target = 0x80300000ULL;
        altSucc.branch.size = 4;
        altSucc.branch.isDirect = true;
        mbtbMap[0x8010000cULL] = altSucc;

        MockBtbHost cb;
        cb.hooks.curCycle = [&]() { return cycle; };
        cb.hooks.lookupMbtbNoSideEffect = [&](ThreadID, uint8_t, Addr blk) {
            std::vector<BTBEntry> res;
            if (mbtbMap.count(blk)) {
                res.push_back(mbtbMap[blk]);
            }
            return res;
        };
        cb.hooks.lookupUbtbNoSideEffect =
            [&](ThreadID, uint8_t, Addr blk) {
                auto it = ubtb.find(blk);
                return it == ubtb.end() ? BTBEntry{} : it->second;
            };
        cb.hooks.insertUbtbEntry =
            [&](ThreadID, uint8_t, Addr blk, const BTBEntry &entry) {
                ubtb[blk] = entry;
            };
        plugin.bind(cb);
        EXPECT_EQ(plugin->getStats().storageBytes, 586u);

        // Observe both taken and not-taken on condA so Alt bit becomes 1
        BranchInfo condInfo = condA.branch;
        plugin->onCommitBlock(
            0, 1, 0x80100000ULL, 0,
            {makeOutcome(0, 1, 1, condInfo, true, condA.branch.target)});
        plugin->onCommitBlock(
            0, 2, 0x80100000ULL, 0,
            {makeOutcome(0, 2, 2, condInfo, false, condA.branch.pc + 4)});

        // S3 hit on condA (predicted taken) while S1 missed -> initiates chain
        // for alternate fallthrough path 0x8010000c
        FullBTBPrediction pred;
        pred.bbStart = 0x80100000ULL;
        pred.btbEntries.push_back(condA);
        pred.btbEntries.back().taken = true;
        plugin->onS3PredictionFinalized(0, 0x80100000ULL, 0, pred, false);

        for (int step = 0; step < 5; ++step) {
            ++cycle;
            plugin->tick(0);
        }
        EXPECT_GE(plugin->getStats().chainInits, 1u);
        EXPECT_GE(plugin->getStats().sideBufferInserts, 1u);

        // The alternate path hits Ferret's PB and trains the uBTB.
        std::vector<BTBEntry> s1Entries;
        bool supplied = false;
        plugin->onS1Lookup(0, 0x8010000cULL, 0, false, s1Entries, supplied);
        ASSERT_TRUE(supplied);
        ASSERT_EQ(s1Entries.size(), 1);
        EXPECT_EQ(s1Entries.front().branch.pc, altSucc.branch.pc);
        ASSERT_EQ(ubtb.count(0x8010000cULL), 1u);
        EXPECT_EQ(ubtb.at(0x8010000cULL).branch.pc, altSucc.branch.pc);
        EXPECT_GE(plugin->getStats().promotionsToUbtb, 1u);
    }

    // 2. Stateful Markov S3 ablation mode ("mbtb")
    {
        MarkovBtbPrefetcher::Config cfg;
        cfg.transition.targetLevel = "mbtb";
        TestPrefetcher<MarkovBtbPrefetcher> plugin(
            std::make_unique<MarkovBtbPrefetcher>(cfg));
        ASSERT_TRUE(plugin);
        MockBtbHost cb;
        plugin.bind(cb);
        EXPECT_EQ(plugin->getStats().storageBytes, 41248u);

        BranchInfo predBr;
        predBr.pc = 0x80400004ULL;
        predBr.target = 0x80400100ULL;
        predBr.size = 4;
        predBr.isDirect = true;

        BranchInfo missedBr;
        missedBr.pc = 0x80400208ULL;
        missedBr.target = 0x80400300ULL;
        missedBr.size = 4;
        missedBr.isDirect = true;

        std::vector<BTBEntry> emptyS3;
        plugin->onS3Lookup(0, 0x80400000ULL, 0, emptyS3);
        plugin->onCommitBlock(
            0, 1, 0x80400000ULL, 0,
            {makeOutcome(0, 1, 1, predBr, true, predBr.target)});
        plugin->onS3Lookup(0, 0x80400200ULL, 0, emptyS3);
        plugin->onCommitBlock(
            0, 2, 0x80400200ULL, 0,
            {makeOutcome(0, 2, 2, missedBr, true, missedBr.target)});

        // Trigger predecessor block -> Markov prefetches missedBr into PB
        FullBTBPrediction trigPred;
        trigPred.bbStart = 0x80400000ULL;
        plugin->onS3Lookup(0, 0x80400000ULL, 0, emptyS3);
        plugin->onS3PredictionFinalized(0, 0x80400000ULL, 0, trigPred, false);
        plugin->tick(0);

        std::vector<BTBEntry> nextS3;
        plugin->onS3Lookup(0, 0x80400200ULL, 0, nextS3);
        ASSERT_EQ(nextS3.size(), 1u);
        EXPECT_EQ(nextS3.front().branch.pc, missedBr.pc);
    }
}

TEST(BtbPrefetchAlgosTest, PhantomBtbTemporalGroupsAndArrivalRedundancy)
{
    PhantomBtbPrefetcher::Config cfg;
    cfg.useRealL2 = false;
    TestPrefetcher<PhantomBtbPrefetcher> plugin(
        std::make_unique<PhantomBtbPrefetcher>(cfg));
    ASSERT_TRUE(plugin);

    uint64_t cycle = 1;
    std::vector<BTBEntry> mbtbEntriesSim;

    MockBtbHost cb;
    cb.hooks.curCycle = [&]() { return cycle; };
    cb.hooks.lookupMbtbNoSideEffect = [&](ThreadID, uint8_t, Addr blk) {
        std::vector<BTBEntry> res;
        for (const auto &e : mbtbEntriesSim) {
            if (e.branch.pc == blk) {
                res.push_back(e);
            }
        }
        return res;
    };
    cb.hooks.insertMbtbEntry = [&](ThreadID, uint8_t, const BTBEntry &e) {
        mbtbEntriesSim.push_back(e);
    };
    plugin.bind(cb);
    EXPECT_EQ(plugin->getStats().storageBytes, 713u);

    // Commit 6 consecutive MBTB-missed taken branches across distinct regions
    for (unsigned i = 0; i < 6; ++i) {
        const Addr blk = 0x80500000ULL + i * 0x200ULL;
        std::vector<BTBEntry> nativeEmpty;
        plugin->onS3Lookup(0, blk, 0, nativeEmpty);

        BranchInfo br;
        br.pc = blk + 4;
        br.target = blk + 0x200ULL;
        br.size = 4;
        br.isDirect = true;
        plugin->onCommitBlock(
            0, i + 1, blk, 0,
            {makeOutcome(0, i + 1, i + 1, br, true, br.target)});
    }
    EXPECT_EQ(plugin->getStats().backingStoreWrites, 1u);

    // Pre-insert the 2nd branch into MBTB to verify arrival redundancy
    // accounting
    BTBEntry resident;
    resident.valid = true;
    resident.branch.pc = 0x80500204ULL;
    resident.branch.target = 0x80500400ULL;
    resident.branch.size = 4;
    resident.branch.isDirect = true;
    mbtbEntriesSim.push_back(resident);

    // A demand branch miss triggers a 12-cycle virtual group read.
    plugin->onDemandBranchMiss(0, 7, 0, 0x80500004ULL);

    cycle += 13;
    plugin->tick(0);
    EXPECT_EQ(plugin->getStats().redundantArrivals, 1u);
    EXPECT_EQ(plugin->getStats().sideBufferInserts, 5u);

    // Subsequent S3 lookup on region 2 (0x80500400) hits Phantom PB!
    std::vector<BTBEntry> region2Lookup;
    plugin->onS3Lookup(0, 0x80500400ULL, 0, region2Lookup);
    ASSERT_EQ(region2Lookup.size(), 1u);
    EXPECT_EQ(region2Lookup.front().branch.pc, 0x80500404ULL);
}

TEST(BtbPrefetchAlgosTest, RvcCrossLinePhaseSyncAndSelfHealingInvalidation)
{
    uint8_t line0[64];
    uint8_t line1[64];
    for (size_t i = 0; i < 64; i += 2) {
        writeLe16(line0, i, 0x0001); // C.NOP
        writeLe16(line1, i, 0x0001); // C.NOP
    }

    const Addr base0 = 0x80600000ULL;
    const Addr base1 = base0 + 64ULL;

    // Craft a 32-bit non-branch instruction (ADDI x0, x0, imm) at line0 + 62
    // whose upper 16-bit halfword at line1 + 0 matches `C.J +0x40`!
    const uint16_t phantomCJ = encodeCJ(0x40);
    // Low 16 bits of ADDI x0, x0, ... = 0x0013 (opcode 0x13, bits[1:0]==3 ->
    // 4B)
    writeLe16(line0, 62, 0x0013U);
    writeLe16(line1, 0, phantomCJ);
    // Real call in line1 at +0x10
    writeLe32(line1, 0x10, encodeJal(1, 0x180));

    // 1. Naive unsynchronized decodeRiscvLine falsely decodes phantom C.J at
    // base1 + 0!
    std::vector<BranchInfo> naiveOut;
    BtbPredecoder::decodeRiscvLine(base1, line1, false, 0, naiveOut);
    ASSERT_EQ(naiveOut.size(), 2u);
    EXPECT_EQ(naiveOut[0].pc, base1 + 0);

    // 2. Entry-anchored decodeRiscvLineSynced on line0 (jumping into base0 +
    // 0x18)
    //    decodes [base0 + 0x18, base0 + 64) and marks line1 with known0=1,
    // skip0=1!
    BtbPredecoder pre;
    std::vector<BranchInfo> sync0, sync1;
    bool full0 = false, full1 = false;
    bool missingTail = false;
    pre.decodeRiscvLineSynced(
        /*fullAsid=*/3, /*codeEpoch=*/0, base0, line0, true, phantomCJ,
        /*hasAnchor=*/true, base0 + 0x18, /*anchorIsControlTarget=*/true,
        sync0, full0, missingTail);
    EXPECT_FALSE(full0);

    bool skip1 = false;
    ASSERT_TRUE(pre.lookupRvcLineEntryPhase(3, base1, skip1));
    EXPECT_TRUE(skip1);

    // Next encounter of line1 (even with no anchor!) decodes full line1
    // cleanly
    // starting at offset +2, completely skipping the phantom C.J at base1 + 0!
    pre.decodeRiscvLineSynced(
        /*fullAsid=*/3, /*codeEpoch=*/0, base1, line1, false, 0,
        /*hasAnchor=*/false, 0, false, sync1, full1, missingTail);
    EXPECT_TRUE(full1);
    ASSERT_EQ(sync1.size(), 1u);
    EXPECT_EQ(sync1[0].pc, base1 + 0x10);
    EXPECT_TRUE(sync1[0].isCall);

    // 3. Skia 32B fall-through straddle protection:
    //    Put a 32-bit ADDI at base0 + 0x1e straddling 32B window end (base0 +
    // 0x20),
    //    with high halfword at base0 + 0x20 encoding phantom C.J +0x40, plus
    // real C.JR at +0x28.
    writeLe16(line0, 0x1e, 0x0013U);
    writeLe16(line0, 0x20, phantomCJ);
    writeLe16(line0, 0x28, encodeCJr(1));

    BtbPredecoder skiaPre;
    std::vector<BranchInfo> skiaOut;
    skiaPre.decodeRiscvShadowRegionsSynced(
        /*fullAsid=*/5, /*codeEpoch=*/0, base0, line0, true, phantomCJ,
        /*entryInThisLine=*/true, /*entryStartPC=*/base0 + 0x08,
        /*entryIsControlTarget=*/true, /*exitInThisLine=*/true,
        /*actualExitEndPC=*/base0 + 0x20,
        /*doHead=*/true, /*doTail=*/true, skiaOut);
    // Unknown line entry phase skips the head and the false C.J at +0x20.
    // only real C.JR at +0x28 emitted!
    ASSERT_EQ(skiaOut.size(), 1u);
    EXPECT_EQ(skiaOut[0].pc, base0 + 0x28);
    EXPECT_TRUE(skiaOut[0].isReturn);

    // Purge a falsely decoded branch from the Skia shadow buffer.
    SkiaBtbPrefetcher::Config cfg;
    TestPrefetcher<SkiaBtbPrefetcher> skia(
        std::make_unique<SkiaBtbPrefetcher>(cfg));
    MockBtbHost cb;
    cb.decode = [&](const BtbPredecodeRequest &) {
        BranchInfo bogus;
        bogus.pc = base0 + 0x20;
        bogus.target = base0 + 0x60;
        bogus.size = 2;
        bogus.isDirect = true;
        return BtbPredecodeResult{{bogus}, false, false};
    };
    skia.bind(cb);
    BtbLineAvailableEvent ev;
    ev.isFdip = true;
    ev.hasFtqContext = true;
    ev.asidHash = 5;
    ev.fullAsid = 5;
    ev.lineVaddr = base0;
    ev.entryInThisLine = true;
    ev.entryStartPC = base0 + 0x08;
    ev.predEndPC = base0 + 0x18;
    ev.predTaken = true;
    ev.exitInThisLine = true;
    ev.predBranchPC = base0 + 0x14;
    ev.predBranchSize = 4;
    ev.actualExitEndPC = ev.predBranchPC + ev.predBranchSize;
    skia->onLineAvailable(ev);

    std::vector<BTBEntry> hitBefore;
    skia->onS3Lookup(0, base0 + 0x18, 5, hitBefore);
    ASSERT_EQ(hitBefore.size(), 1u);
    EXPECT_EQ(hitBefore[0].branch.pc, base0 + 0x20);

    skia->onInvalidateFalseBranch(0, 5, base0 + 0x20);
    EXPECT_EQ(skia->getStats().falseBranchesInvalidated, 1u);

    std::vector<BTBEntry> hitAfter;
    skia->onS3Lookup(0, base0 + 0x18, 5, hitAfter);
    EXPECT_TRUE(hitAfter.empty());
}

} // namespace test
} // namespace btb_pred
} // namespace branch_prediction
} // namespace gem5
