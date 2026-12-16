/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <tuple>
#include <utility>
#include <vector>

#include "base/gtest/cur_tick_fake.hh"
#include "cpu/pred/btb/ftq.hh"
#include "cpu/pred/btb/mbtb.hh"
#include "cpu/pred/btb/prefetch/btb_predecoder.hh"
#include "cpu/pred/btb/prefetch/btb_prefetcher_base.hh"

namespace gem5::branch_prediction::btb_pred::test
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

TEST(BtbPrefetchFrameworkTest, PredecoderRiscvAndShadowAndTraceModes)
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

TEST(BtbPrefetchFrameworkTest, ExplicitLineEntryOverridesCachedSkipZero)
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

TEST(BtbPrefetchFrameworkTest, ShadowControlTargetPreservesCachedSkipZero)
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

TEST(BtbPrefetchFrameworkTest, MidLineControlTargetOverridesCachedDecode)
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

TEST(BtbPrefetchFrameworkTest, ConflictingControlTargetDoesNotTeachNextLine)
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

TEST(BtbPrefetchFrameworkTest, RvcCrossLinePhaseSyncAndStraddleProtection)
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

    // 3. 32B fall-through straddle protection:
    //    Put a 32-bit ADDI at base0 + 0x1e straddling 32B window end (base0 +
    // 0x20),
    //    with high halfword at base0 + 0x20 encoding phantom C.J +0x40, plus
    // real C.JR at +0x28.
    writeLe16(line0, 0x1e, 0x0013U);
    writeLe16(line0, 0x20, phantomCJ);
    writeLe16(line0, 0x28, encodeCJr(1));

    BtbPredecoder shadowPre;
    std::vector<BranchInfo> shadowOut;
    shadowPre.decodeRiscvShadowRegionsSynced(
        /*fullAsid=*/5, /*codeEpoch=*/0, base0, line0, true, phantomCJ,
        /*entryInThisLine=*/true, /*entryStartPC=*/base0 + 0x08,
        /*entryIsControlTarget=*/true, /*exitInThisLine=*/true,
        /*actualExitEndPC=*/base0 + 0x20,
        /*doHead=*/true, /*doTail=*/true, shadowOut);
    // Unknown line entry phase skips the head and the false C.J at +0x20.
    // only real C.JR at +0x28 emitted!
    ASSERT_EQ(shadowOut.size(), 1u);
    EXPECT_EQ(shadowOut[0].pc, base0 + 0x28);
    EXPECT_TRUE(shadowOut[0].isReturn);
}

TEST(BtbPrefetchFrameworkTest, FtqTruncateAfterInFlightPreservesFetchHead)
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

TEST(BtbPrefetchFrameworkTest, MbtbMarksOnlyMergedEntries)
{
    constexpr Addr start = 0x8000;
    MBTB mbtb(128, 20, 4, 2);
    const auto mbtbIdx = mbtb.getComponentIdx();
    mbtb.setComponentIdx(mbtbIdx);
    mbtb.setSuppressSideBufferAlloc(true);
    BranchInfo native;
    native.pc = start + 4;
    native.target = start + 128;
    native.size = 4;
    native.isCond = native.isDirect = true;
    auto side = native;
    side.pc = start + 8;
    mbtb.insertPrefetchEntry(BTBEntry(native), 0, false, 0);
    mbtb.setSideS3LookupHook(
        [&](ThreadID, Addr, uint8_t, std::vector<BTBEntry> &entries) {
            BTBEntry merged(side);
            merged.source = 99;
            entries.push_back(merged);
        });

    std::vector<FullBTBPrediction> preds(4);
    mbtb.putPCHistory(start, {}, preds);
    ASSERT_EQ(preds.back().btbEntries.size(), 2u);
    EXPECT_FALSE(preds.back().btbEntries.front().fromPrefetchSideBuffer);
    EXPECT_TRUE(preds.back().btbEntries.back().fromPrefetchSideBuffer);
    EXPECT_EQ(preds.back().btbEntries.back().source,
              static_cast<int>(mbtbIdx));

    FetchTarget target{};
    target.startPC = start;
    target.predMetas[mbtbIdx] = mbtb.getPredictionMeta(0);
    mbtb.update(PredictionUpdateContext(target),
                PreparedUpdate({BranchOutcome(0, 1, 1, side, true, false)}));
    const auto nativeEntries = mbtb.lookupEntriesNoSideEffect(start, 0, 0);
    ASSERT_EQ(nativeEntries.size(), 1u);
    EXPECT_EQ(nativeEntries.front().branch.pc, native.pc);
}

TEST(BtbPrefetchFrameworkTest, MbtbInvalidatesAndReusesSlot)
{
    GTestTickHandler tick;
    constexpr Addr start = 0x8000;
    MBTB mbtb(128, 20, 4, 2);
    const auto mbtbIdx = mbtb.getComponentIdx();
    mbtb.setComponentIdx(mbtbIdx);
    BranchInfo ind;
    ind.pc = start + 0x0b;
    ind.target = 0;
    ind.size = 4;
    ind.isIndirect = true;

    // Populate way 0, invalidate it, then re-prefetch and commit-update.
    mbtb.insertPrefetchEntry(BTBEntry(ind), 0, false, 0);
    EXPECT_TRUE(mbtb.invalidateEntryByPC(ind.pc, 0, 0));
    mbtb.insertPrefetchEntry(BTBEntry(ind), 0, false, 0);

    std::vector<FullBTBPrediction> preds(4);
    mbtb.putPCHistory(start, {}, preds);
    FetchTarget target{};
    target.startPC = start;
    target.predMetas[mbtbIdx] = mbtb.getPredictionMeta(0);

    auto resolved = ind;
    resolved.target = 0x9000;
    mbtb.update(PredictionUpdateContext(target),
                PreparedUpdate({BranchOutcome(0, 1, 1, resolved, true,
                                              false)}));

    preds.assign(4, FullBTBPrediction());
    mbtb.putPCHistory(start, {}, preds);
    ASSERT_EQ(preds.back().btbEntries.size(), 1u);
    EXPECT_EQ(preds.back().btbEntries.front().branch.pc, ind.pc);
    EXPECT_EQ(preds.back().btbEntries.front().branch.target, 0x9000u);
}

TEST(BtbPrefetchFrameworkTest, TraceDecodeCompletenessForEmptyLine)
{
    using Mode = BtbPredecoder::TracePredecodeMode;
    BtbPredecoder decoder;
    BtbPredecodeRequest req;
    req.line.lineVaddr = 0x8000;

    decoder.configureTraceMode(true, Mode::OnlineSeen);
    const auto online = decoder.decodeLine(req, true, nullptr, false, 0);
    EXPECT_TRUE(online.branches.empty());
    EXPECT_FALSE(online.fullyDecoded);

    decoder.configureTraceMode(true, Mode::StaticPreScan);
    decoder.setTracePrescanComplete(false);
    const auto incomplete = decoder.decodeLine(req, true, nullptr, false, 0);
    EXPECT_TRUE(incomplete.branches.empty());
    EXPECT_FALSE(incomplete.fullyDecoded);

    decoder.setTracePrescanComplete(true);
    const auto complete = decoder.decodeLine(req, true, nullptr, false, 0);
    EXPECT_TRUE(complete.branches.empty());
    EXPECT_TRUE(complete.fullyDecoded);
}

TEST(BtbPrefetchFrameworkTest, UnsyncedShadowReportsMissingTailParcel)
{
    constexpr Addr base = 0x8000;
    std::array<uint8_t, BtbPredecoder::kLineSize> bytes{};
    for (size_t off = 0; off < bytes.size(); off += 4) {
        bytes[off] = 0x13;     // ADDI along the byte-zero chain.
        bytes[off + 2] = 0x6f; // JAL along the Tail chain.
    }

    BtbPredecoder decoder;
    BtbPredecodeRequest req;
    req.line.lineVaddr = base;
    req.line.exitInThisLine = true;
    req.line.actualExitEndPC = base + 2;
    req.shadowRegions = req.doTail = true;

    const auto missing = decoder.decodeLine(req, false, bytes.data(),
                                            false, 0);
    EXPECT_FALSE(missing.fullyDecoded);
    EXPECT_TRUE(missing.missingCrossLineTail);
    ASSERT_EQ(missing.branches.size(), 15u);
    EXPECT_EQ(missing.branches.front().pc, base + 2);
    EXPECT_EQ(missing.branches.back().pc, base + 58);

    const auto completed = decoder.decodeLine(req, false, bytes.data(),
                                              true, 0x0000);
    EXPECT_TRUE(completed.fullyDecoded);
    EXPECT_FALSE(completed.missingCrossLineTail);
    ASSERT_EQ(completed.branches.size(), 16u);
    EXPECT_EQ(completed.branches.back().pc, base + 62);
}

TEST(BtbPrefetchFrameworkTest, OnlinePredecodeUsesCommittedBranches)
{
    constexpr Addr line = 0x8000;
    BtbPredecoder decoder;
    decoder.configureTraceMode(true,
                               BtbPredecoder::TracePredecodeMode::OnlineSeen);
    BranchOutcome direct;
    direct.branch.pc = line + 4;
    direct.branch.target = line + 128;
    direct.branch.size = 4;
    direct.branch.isCond = direct.branch.isDirect = true;
    BranchOutcome unresolved = direct;
    unresolved.branch.pc += 4;
    unresolved.branch.target = unresolved.branch.pc + 4;
    EXPECT_EQ(decoder.numIndexedBranches(), 0u);
    decoder.recordCommittedBranches({direct, unresolved});
    std::vector<BranchInfo> branches;
    decoder.lookupTraceLine(line, branches);
    ASSERT_EQ(branches.size(), 1u);
    EXPECT_EQ(branches.front().target, direct.branch.target);
}

TEST(BtbPrefetchFrameworkTest, RvcTailCompletionKeepsPhaseByAsidAndEpoch)
{
    constexpr Addr line = 0x8000;
    constexpr uint16_t asid = 0x1234;
    constexpr uint32_t epoch = 7;
    std::array<uint8_t, 64> bytes{};
    for (unsigned i = 0; i < bytes.size(); i += 2) {
        bytes[i] = 1; // C.NOP
    }
    bytes[62] = 0x6f;
    bytes[63] = 0x10; // Low parcel of JAL x0, +4096.

    BtbPredecoder decoder;
    std::vector<BranchInfo> branches;
    bool complete = false;
    bool missing = false;
    decoder.decodeRiscvLineSynced(
        asid, epoch, line, bytes.data(), false, 0, true, line, true,
        branches, complete, missing);
    EXPECT_TRUE(missing);
    EXPECT_FALSE(complete);
    EXPECT_TRUE(branches.empty());

    decoder.decodeRiscvLineSynced(
        asid, epoch, line, bytes.data(), true, 0, true, line, true,
        branches, complete, missing);
    EXPECT_FALSE(missing);
    EXPECT_TRUE(complete);
    ASSERT_EQ(branches.size(), 1u);
    EXPECT_EQ(branches.front().pc, line + 62);
    EXPECT_EQ(branches.front().target, line + 62 + 4096);

    bool skip0 = false;
    EXPECT_TRUE(
        decoder.lookupRvcLineEntryPhase(asid, line + 64, skip0, epoch));
    EXPECT_TRUE(skip0);
    EXPECT_FALSE(decoder.lookupRvcLineEntryPhase(0x4321, line + 64, skip0,
                                                 epoch));
    EXPECT_FALSE(decoder.lookupRvcLineEntryPhase(asid, line + 64, skip0,
                                                 epoch + 1));
}

TEST(BtbPrefetchFrameworkTest, FtqTruncationPreservesReadersAndSibling)
{
    FetchTargetQueue ftq(2, 16);
    for (ThreadID tid = 0; tid < 2; ++tid) {
        for (Addr i = 0; i < 5; ++i) {
            FetchTarget target{};
            target.tid = tid;
            target.startPC = 0x8000 + tid * 0x1000 + i * 64;
            ftq.insert(std::move(target));
        }
        ftq.finishTarget(tid);
    }
    ftq.finishTarget(1);
    ftq.truncateAfterInFlight(3, 0);
    EXPECT_EQ(ftq.fetchId(0), 2u);
    EXPECT_EQ(ftq.backId(0), 3u);
    EXPECT_EQ(ftq.fetching(0).startPC, 0x8040);
    EXPECT_EQ(ftq.fetchId(1), 3u);
    EXPECT_EQ(ftq.backId(1), 5u);
    EXPECT_EQ(ftq.fetching(1).startPC, 0x9080);
}

TEST(BtbPrefetchFrameworkTest, DispatchFalseBranchInvalidationWithoutRvcSync)
{
    struct Plugin : BaseBtbPrefetcher
    {
        bool usesRvcPredecodeSync() const override { return false; }
        void onInvalidateFalseBranch(ThreadID tid, uint8_t hash, Addr pc)
            override
        {
            ++calls;
            invalidated = {tid, hash, pc};
        }
        unsigned calls = 0;
        std::tuple<ThreadID, uint8_t, Addr> invalidated{};
    } plugin;

    constexpr ThreadID tid = 1;
    constexpr uint8_t hash = 3;
    constexpr uint16_t asid = 3;
    constexpr Addr line = 0x8000;
    constexpr Addr pc = line + 8;
    constexpr uint32_t epoch = 7;
    const auto expected = std::make_tuple(tid, hash, pc);

    BtbPredecoder decoder;
    decoder.recordRvcLineEntryPhase(asid, line, true, epoch);
    bool skip0 = false;
    ASSERT_TRUE(decoder.lookupRvcLineEntryPhase(asid, line, skip0, epoch));
    ASSERT_TRUE(skip0);
    ASSERT_FALSE(plugin.usesRvcPredecodeSync());

    unsigned storageCalls = 0;
    dispatchFalseBranchInvalidation(
        plugin, decoder, tid, hash, pc, true,
        [&](ThreadID storageTid, uint8_t storageHash, Addr storagePc) {
            ++storageCalls;
            EXPECT_EQ(std::make_tuple(storageTid, storageHash, storagePc),
                      expected);
        });

    EXPECT_EQ(storageCalls, 1u);
    EXPECT_EQ(plugin.calls, 1u);
    EXPECT_EQ(plugin.invalidated, expected);
    skip0 = false;
    EXPECT_TRUE(decoder.lookupRvcLineEntryPhase(asid, line, skip0, epoch));
    EXPECT_TRUE(skip0);
}

TEST(BtbPrefetchFrameworkTest, DecodeLineSyncedHandlesTopAddressLine)
{
    constexpr Addr line = ~Addr(BtbPredecoder::kLineSize - 1);
    std::array<uint8_t, BtbPredecoder::kLineSize> bytes{};
    for (size_t off = 0; off < bytes.size(); off += 2) {
        bytes[off] = 0x01; // C.NOP
    }
    // JAL x0, -16 at line + 2.
    bytes[2] = 0x6f;
    bytes[3] = 0xf0;
    bytes[4] = 0x1f;
    bytes[5] = 0xff;

    BtbPredecoder decoder;
    std::vector<BranchInfo> branches;
    bool complete = false;
    bool missing = false;
    decoder.decodeRiscvLineSynced(
        1, 1, line, bytes.data(), false, 0, true, line + 2, true,
        branches, complete, missing);
    EXPECT_FALSE(missing);
    ASSERT_EQ(branches.size(), 1u);
    EXPECT_EQ(branches.front().pc, line + 2);

    std::vector<BranchInfo> tailBranches;
    decoder.decodeRiscvShadowRegionsSynced(
        2, 1, line, bytes.data(), false, 0, false, line, false,
        true, line + 2, false, true, tailBranches, &missing, &complete);
    EXPECT_FALSE(missing);
    ASSERT_EQ(tailBranches.size(), 1u);
    EXPECT_EQ(tailBranches.front().pc, line + 2);
}

} // anonymous namespace
} // namespace gem5::branch_prediction::btb_pred::test
