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
#include <vector>

#include "cpu/pred/btb/prefetch/skia.hh"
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

class SkiaFidelityTest : public testing::Test
{
  protected:
    static constexpr Addr base = 0x8000;
    static constexpr uint16_t asid = 0x34;
    static constexpr uint8_t asidHash = 7;
    static constexpr uint32_t epoch = 42;

    SkiaBtbPrefetcher::Config cfg;

    TestPrefetcher<SkiaBtbPrefetcher> skia;
    BtbPredecoder decoder;
    std::array<uint8_t, BtbPredecoder::kLineSize> bytes{};
    std::vector<BranchInfo> candidates;
    std::vector<BTBEntry> resident;
    MockBtbHost callbacks;

    void SetUp() override
    {
        callbacks.hooks.getThreadCodeEpoch = [](ThreadID) { return epoch; };
        // A line of C.NOP instructions, with individual parcels overridden.
        for (size_t i = 0; i < bytes.size(); i += 2) {
            putParcel(i, 0x0001);
        }
        callbacks.decode = [&](const BtbPredecodeRequest &) {
            return BtbPredecodeResult{candidates, false, false};
        };
        callbacks.hooks.lookupMbtbNoSideEffect =
            [&](ThreadID, uint8_t hash, Addr start) {
                EXPECT_EQ(hash, asidHash);
                std::vector<BTBEntry> entries;
                for (const BTBEntry &entry : resident) {
                    if (entry.branch.pc == start) {
                        entries.push_back(entry);
                    }
                }
                return entries;
            };
    }

    void putParcel(size_t offset, uint16_t parcel)
    {
        bytes.at(offset) = parcel & 0xff;
        bytes.at(offset + 1) = parcel >> 8;
    }

    void useSyncedDecoder()
    {
        callbacks.decode = [&](const BtbPredecodeRequest &req) {
            const auto &line = req.line;
            EXPECT_EQ(line.tid, 0);
            EXPECT_EQ(line.fullAsid, asid);
            EXPECT_EQ(line.codeEpoch, epoch);
            EXPECT_EQ(line.linePaddr, line.lineVaddr + 0x10000);
            EXPECT_FALSE(line.nextLineResidentInL1I);
            EXPECT_TRUE(req.shadowRegions);
            return decoder.decodeLine(req, true, bytes.data(), false, 0);
        };
    }

    void create(bool sync = true)
    {
        skia = TestPrefetcher<SkiaBtbPrefetcher>(
            std::make_unique<SkiaBtbPrefetcher>(cfg, 64, sync));
        skia.bind(callbacks);
    }

    static BtbLineAvailableEvent event(Addr line = base)
    {
        BtbLineAvailableEvent ev;
        ev.isFdip = true;
        ev.hasFtqContext = true;
        ev.lineVaddr = line;
        ev.linePaddr = line + 0x10000;
        ev.entryInThisLine = true;
        ev.entryStartPC = line;
        ev.predEndPC = line + BtbPredecoder::kLineSize;
        ev.actualExitEndPC = ev.predEndPC;
        ev.asidHash = asidHash;
        ev.fullAsid = asid;
        ev.codeEpoch = epoch;
        return ev;
    }

    static BranchInfo direct(Addr pc, Addr target = 0x123456789abcdef0)
    {
        BranchInfo branch;
        branch.pc = pc;
        branch.target = target;
        branch.isDirect = true;
        branch.size = 4;
        return branch;
    }

    static BranchInfo ret(Addr pc)
    {
        BranchInfo branch;
        branch.pc = pc;
        branch.isIndirect = true;
        branch.isReturn = true;
        branch.size = 2;
        return branch;
    }

    void admit(const BranchInfo &branch)
    {
        candidates = {branch};
        skia->onLineAvailable(event(branch.pc & BtbPredecoder::kLineMask));
    }

    std::vector<BTBEntry> lookup(Addr start, uint8_t hash = asidHash)
    {
        std::vector<BTBEntry> entries;
        skia->onS3Lookup(0, start, hash, entries);
        return entries;
    }

    void enqueue(FetchTargetId id, const BranchInfo &branch, bool selected)
    {
        FullBTBPrediction pred;
        pred.asidHash = asidHash;
        for (const auto &entry : lookup(branch.pc)) {
            pred.btbEntries.emplace_back(entry);
        }
        skia->onFtqEnqueue(0, id, branch.pc, asid, pred, false, selected);
    }

    void commit(FetchTargetId id, const BranchInfo &branch, bool selected,
                bool nativeHit = false)
    {
        BranchOutcome outcome;
        outcome.branch.pc = branch.pc;
        outcome.branch.target = branch.target;
        outcome.taken = true;
        outcome.branch.isDirect = branch.isDirect;
        outcome.branch.isIndirect = branch.isIndirect;
        outcome.branch.isReturn = branch.isReturn;
        outcome.sideBufferSelected = selected;
        outcome.nativeMbtbHit = nativeHit;
        skia->onCommitBlock(0, id, branch.pc, asidHash, {outcome});
    }
};

TEST_F(SkiaFidelityTest, ReportsPaperAndRvcStorageSeparately)
{
    create(false);
    EXPECT_EQ(skia->computeStorageBytes(), 12548u);
    EXPECT_EQ(skia->computeAuxAdaptationBytes(), 0u);

    create();
    EXPECT_EQ(skia->computeStorageBytes(), 12548u);
    EXPECT_EQ(skia->computeAuxAdaptationBytes(), 2816u);
    EXPECT_EQ(skia->getStats().storageBytes, 12548u);
    EXPECT_EQ(skia->getStats().auxAdaptationBytes, 2816u);
}

TEST_F(SkiaFidelityTest, AdmitsHeadAndTailFromExactControlBoundaries)
{
    useSyncedDecoder();
    create();
    putParcel(4, 0xa001);  // C.J
    putParcel(20, 0x8082); // C.JR ra at the exact Tail start
    decoder.recordRvcLineEntryPhase(asid, base, false, epoch);

    auto ev = event();
    ev.entryInThisLine = true;
    ev.entryStartPC = base + 8;
    ev.exitInThisLine = true;
    ev.actualExitEndPC = base + 20;
    skia->onLineAvailable(ev);

    const auto entries = lookup(base);
    ASSERT_EQ(entries.size(), 2u);
    EXPECT_EQ(entries[0].branch.pc, base + 4);
    EXPECT_TRUE(entries[0].branch.isDirect);
    EXPECT_EQ(entries[1].branch.pc, base + 20);
    EXPECT_TRUE(entries[1].branch.isReturn);
}

TEST_F(SkiaFidelityTest, RecoversColdTailFromControlEntryAtLineStart)
{
    useSyncedDecoder();
    create();
    putParcel(8, 0x006f);
    putParcel(10, 0x0000); // 32-bit JAL at +8
    putParcel(12, 0x8082); // C.JR ra at +12

    auto ev = event();
    ev.entryInThisLine = true;
    ev.exitInThisLine = true;
    ev.actualExitEndPC = base + 12;
    skia->onLineAvailable(ev);

    const auto entries = lookup(base);
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].branch.pc, base + 12);
}

TEST_F(SkiaFidelityTest, CrossLineExitAdmitsTailOnlyInExitLine)
{
    useSyncedDecoder();
    create();
    putParcel(56, 0xa001);

    auto ev = event();
    ev.entryStartPC = base + 32;
    ev.entryInThisLine = true;
    ev.exitInThisLine = false;
    ev.predEndPC = base + 48; // Would wrongly admit the jump as Tail.
    ev.actualExitEndPC = base + 66;
    skia->onLineAvailable(ev);
    EXPECT_TRUE(lookup(base + 32).empty());

    putParcel(2, 0x8082);
    ev.lineVaddr += 64;
    ev.linePaddr += 64;
    ev.entryInThisLine = false;
    ev.exitInThisLine = true;
    skia->onLineAvailable(ev);
    const auto entries = lookup(base + 32);
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].branch.pc, base + 66);
}

TEST_F(SkiaFidelityTest, RejectsHeadChainStraddlingControlEntry)
{
    useSyncedDecoder();
    create();
    decoder.recordRvcLineEntryPhase(asid, base, false, epoch);
    putParcel(2, 0xa001); // Head C.J on a chain that will be rejected.
    putParcel(6, 0x0013); // Low parcel claims a 32-bit instruction.
    putParcel(8, 0x0001); // Actual control entry lies inside that parcel pair.
    putParcel(12, 0x8082);

    auto ev = event();
    ev.entryInThisLine = true;
    ev.entryStartPC = base + 8;
    ev.exitInThisLine = true;
    ev.actualExitEndPC = base + 12;
    skia->onLineAvailable(ev);

    const auto entries = lookup(base);
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].branch.pc, base + 12);
}

TEST_F(SkiaFidelityTest, AdmitsTailAfterCompressedBranch)
{
    useSyncedDecoder();
    create();
    putParcel(8, 0xa001);  // C.J
    putParcel(10, 0x8082);
    auto ev = event();
    ev.predTaken = true;
    ev.predBranchPC = base + 8;
    ev.predBranchSize = 2;
    ev.exitInThisLine = true;
    ev.actualExitEndPC = ev.predBranchPC + ev.predBranchSize;
    skia->onLineAvailable(ev);

    auto entries = lookup(base);
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].branch.pc, base + 10);
}

TEST_F(SkiaFidelityTest, AdmitsOnlyUsefulFdipBranchTypesAndKeepsZeroTarget)
{
    create();
    auto call = direct(base + 8);
    call.isCall = true;
    auto cond = direct(base + 16);
    cond.isCond = true;
    auto indirect = ret(base + 20);
    indirect.isReturn = false;
    auto mbtbBranch = direct(base + 24);
    resident.emplace_back(mbtbBranch);
    candidates = {direct(base + 4, 0), call, ret(base + 12), cond, indirect,
                  mbtbBranch};

    auto ev = event();
    ev.isFdip = false;
    skia->onLineAvailable(ev);
    EXPECT_EQ(skia->getStats().linesScanned, 0u);
    ev.isFdip = true;
    skia->onLineAvailable(ev);

    const auto entries = lookup(base);
    ASSERT_EQ(entries.size(), 3u);
    EXPECT_EQ(entries[0].branch.pc, base + 4);
    EXPECT_EQ(entries[0].branch.target, 0u);
    EXPECT_TRUE(entries[0].branch.isDirect);
    EXPECT_TRUE(entries[1].branch.isCall);
    EXPECT_EQ(entries[1].branch.target, call.target);
    EXPECT_TRUE(entries[2].branch.isReturn);
    EXPECT_EQ(skia->getStats().branchesFilteredOut, 3u);
}

TEST_F(SkiaFidelityTest, FiniteTagAliasesAtStoredOffsetInBothTables)
{
    cfg.rSbbSets = cfg.uSbbSets;
    create();
    const Addr stride = 64ULL * cfg.uSbbSets * (1ULL << 10);
    admit(direct(base + 6));
    admit(ret(base + 40));

    auto entries = lookup(base + stride);
    ASSERT_EQ(entries.size(), 2u);
    EXPECT_EQ(entries[0].branch.pc, base + stride + 6);
    EXPECT_EQ(entries[0].branch.target, direct(base).target);
    EXPECT_EQ(entries[1].branch.pc, base + stride + 40);
    EXPECT_TRUE(entries[1].branch.isReturn);
    EXPECT_TRUE(lookup(base + stride + 42).empty());
    EXPECT_TRUE(lookup(base + stride / 2).empty());
    EXPECT_TRUE(lookup(base + stride, asidHash ^ 1).empty());

    admit(direct(base + stride + 6, 0x9876));
    admit(ret(base + stride + 40));
    EXPECT_EQ(skia->getStats().sideBufferInserts, 2u);
    skia->onInvalidateFalseBranch(0, asidHash, base + stride + 8);
    entries = lookup(base);
    ASSERT_EQ(entries.size(), 2u);
    EXPECT_EQ(entries[0].branch.target, 0x9876u);

    cfg.strictTagMatch = false;
    create();
    admit(direct(base + 6));
    admit(ret(base + 40));
    EXPECT_TRUE(lookup(base + stride).empty());
    EXPECT_EQ(lookup(base).size(), 2u);
}

TEST_F(SkiaFidelityTest, CrossLineLookupRespectsWindowAndNativeEntries)
{
    create();
    admit(direct(base + 30));
    admit(direct(base + 41)); // Byte offsets preserve odd trace PCs.
    admit(ret(base + 66));
    admit(ret(base + 96));
    auto entries = lookup(base + 32);
    ASSERT_EQ(entries.size(), 2u);
    EXPECT_EQ(entries[0].branch.pc, base + 41);
    EXPECT_EQ(entries[1].branch.pc, base + 66);

    std::vector<BTBEntry> native{BTBEntry(direct(base + 41, 0x8765))};
    skia->onS3Lookup(0, base + 32, asidHash, native);
    ASSERT_EQ(native.size(), 2u);
    EXPECT_EQ(native[0].branch.target, 0x8765u);
    EXPECT_EQ(native[1].branch.pc, base + 66);
}

TEST_F(SkiaFidelityTest, SquashedAndNativeHitsStayColdInBothTables)
{
    cfg.uSbbSets = cfg.rSbbSets = 1;
    cfg.uSbbWays = cfg.rSbbWays = 2;
    for (bool isReturn : {false, true}) {
        SCOPED_TRACE(isReturn);
        create();
        const auto branch = isReturn ? ret : +[](Addr pc) {
            return direct(pc);
        };
        const BranchInfo warm = branch(base + 4);
        const BranchInfo cold = branch(base + 68);
        admit(warm);
        admit(cold);
        enqueue(1, warm, true);
        commit(1, warm, true);
        enqueue(2, cold, true);
        skia->onSquash(0, 1, base);
        commit(2, cold, true);
        enqueue(3, cold, false);
        commit(3, cold, false, true);
        ASSERT_EQ(lookup(cold.pc).size(), 1u); // Cold way is now MRU.

        admit(branch(base + 132));
        EXPECT_EQ(lookup(warm.pc).size(), 1u);
        EXPECT_TRUE(lookup(cold.pc).empty());
    }
}

TEST_F(SkiaFidelityTest, ReplacedEntryCannotInheritRetirementCredit)
{
    cfg.uSbbSets = 1;
    cfg.uSbbWays = 2;
    create();
    const auto warm = direct(base + 4);
    const auto replaced = direct(base + 68);
    admit(warm);
    enqueue(1, warm, true);
    commit(1, warm, true);
    admit(replaced);
    enqueue(2, replaced, true);
    skia->onInvalidateFalseBranch(0, asidHash, replaced.pc);
    admit(replaced);
    commit(2, replaced, true);
    ASSERT_EQ(lookup(replaced.pc).size(), 1u);

    admit(direct(base + 132));
    EXPECT_EQ(lookup(warm.pc).size(), 1u);
    EXPECT_TRUE(lookup(replaced.pc).empty());
}

TEST_F(SkiaFidelityTest, FalseBranchInvalidationPurgesMatchingWaysOnly)
{
    create(false);
    admit(direct(base + 4));
    admit(ret(base + 8));
    admit(direct(base + 12));
    skia->onInvalidateFalseBranch(0, asidHash ^ 1, base + 4);
    EXPECT_EQ(lookup(base).size(), 3u);

    const Addr uAlias = base + 4 + 64ULL * cfg.uSbbSets * 1024;
    const Addr rAlias = base + 8 + 64ULL * cfg.rSbbSets * 1024;
    skia->onInvalidateFalseBranch(0, asidHash, uAlias);
    skia->onInvalidateFalseBranch(0, asidHash, rAlias);

    const auto entries = lookup(base);
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].branch.pc, base + 12);
    EXPECT_EQ(skia->getStats().falseBranchesInvalidated, 2u);
}

TEST_F(SkiaFidelityTest, CodeSyncFlushesOwnerAndRejectsStaleFdipEvents)
{
    uint32_t codeEpoch = epoch;
    callbacks.hooks.getThreadCodeEpoch = [&](ThreadID) { return codeEpoch; };
    create();
    admit(direct(base + 4));
    admit(ret(base + 8));
    auto ev = event();
    ev.fullAsid = 0x43; // Same four-bit hash, different full ASID.
    candidates = {direct(base + 12)};
    skia->onLineAvailable(ev);
    skia->onCodeSyncBarrier(0, asid, ++codeEpoch);

    candidates = {direct(base + 4), ret(base + 8)};
    skia->onLineAvailable(event());
    const auto entries = lookup(base);
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].branch.pc, base + 12);
}

} // namespace
} // namespace test
} // namespace btb_pred
} // namespace branch_prediction
} // namespace gem5
