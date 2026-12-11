/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <vector>

#include "base/gtest/cur_tick_fake.hh"
#include "cpu/pred/btb/ftq.hh"
#include "cpu/pred/btb/mbtb.hh"
#include "cpu/pred/btb/prefetch/boomerang.hh"
#include "cpu/pred/btb/prefetch/btb_predecoder.hh"
#include "cpu/pred/btb/prefetch/divconq.hh"
#include "cpu/pred/btb/prefetch/phantom.hh"
#include "cpu/pred/btb/prefetch/skia.hh"
#include "cpu/pred/btb/prefetch/test/mock_btb_host.hh"
#include "mem/packet.hh"

namespace gem5::branch_prediction::btb_pred::test
{
namespace
{

TEST(BtbPrefetchXsdevBridgeTest, FunctionalAccessIsolatesSidebandPackets)
{
    GTestTickHandler tick;
    constexpr Addr addr = 0x8000;
    auto metadataReq = std::make_shared<Request>(addr, 64, Request::SECURE, 0);
    Request::XsMetadata meta;
    meta.isSidebandMetadata = true;
    metadataReq->setXsMetadata(meta);
    Packet response(metadataReq, MemCmd::ReadResp);
    std::array<uint8_t, 64> payload{};
    payload.fill(0x5a);
    response.dataStatic(payload.data());

    auto archReq = std::make_shared<Request>(addr + 4, 4, Request::SECURE, 0);
    std::array<uint8_t, 4> bytes{};
    Packet read(archReq, MemCmd::ReadReq);
    read.dataStatic(bytes.data());
    EXPECT_FALSE(read.trySatisfyFunctional(&response));
    EXPECT_FALSE(read.trySatisfyFunctional(
        &response, addr, true, payload.size(), payload.data(), true));
    EXPECT_EQ(bytes[0], 0);

    bytes.fill(0xcc);
    Packet write(archReq, MemCmd::WriteReq);
    write.dataStatic(bytes.data());
    EXPECT_FALSE(write.trySatisfyFunctional(&response));
    EXPECT_EQ(payload[4], 0x5a);

    Packet sidebandRead(metadataReq, MemCmd::ReadReq);
    sidebandRead.allocate();
    EXPECT_FALSE(sidebandRead.trySatisfyFunctional(&write));
    EXPECT_TRUE(sidebandRead.trySatisfyFunctional(&response));
    EXPECT_EQ(sidebandRead.getConstPtr<uint8_t>()[4], 0x5a);
}

TEST(BtbPrefetchXsdevBridgeTest, MbtbMarksOnlyMergedEntries)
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

TEST(BtbPrefetchXsdevBridgeTest,
     MbtbInvalidationClearsGhostEntryBeforeReinsertAndUpdate)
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

TEST(BtbPrefetchXsdevBridgeTest, InvalidatesSkiaWithoutRvcSync)
{
    GTestTickHandler tick;
    constexpr Addr line = 0x8000;
    BranchInfo branch;
    branch.pc = line + 8;
    branch.target = line + 128;
    branch.size = 4;
    branch.isDirect = true;

    SkiaBtbPrefetcher::Config cfg;
    SkiaBtbPrefetcher skia(cfg, 64, false);
    MockBtbHost lineHost;
    lineHost.decode = [&](const BtbPredecodeRequest &) {
        return BtbPredecodeResult{{branch}, true, false};
    };
    skia.setHost(&lineHost);
    ASSERT_FALSE(skia.usesRvcPredecodeSync());

    BtbLineAvailableEvent event;
    event.lineVaddr = line;
    event.isFdip = event.hasFtqContext = event.exitInThisLine = true;
    event.actualExitEndPC = line + 4;
    skia.onLineAvailable(event);
    std::vector<BTBEntry> sideEntries;
    skia.onS3Lookup(0, line, 0, sideEntries);
    ASSERT_EQ(sideEntries.size(), 1u);

    MBTB mbtb(128, 20, 4, 2);
    mbtb.insertPrefetchEntry(BTBEntry(branch), 0, false, 0);
    ASSERT_EQ(mbtb.lookupEntriesNoSideEffect(line, 0, 0).size(), 1u);
    BtbPredecoder decoder;
    dispatchFalseBranchInvalidation(
        skia, decoder, 0, 0, branch.pc, true,
        [&mbtb](ThreadID tid, uint8_t hash, Addr pc) {
            EXPECT_TRUE(mbtb.invalidateEntryByPC(pc, tid, hash));
        });
    EXPECT_TRUE(mbtb.lookupEntriesNoSideEffect(line, 0, 0).empty());
    EXPECT_EQ(skia.getStats().falseBranchesInvalidated, 1u);
    sideEntries.clear();
    skia.onS3Lookup(0, line, 0, sideEntries);
    EXPECT_TRUE(sideEntries.empty());
}

TEST(BtbPrefetchXsdevBridgeTest, TraceDecodeCompletenessForEmptyLine)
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

TEST(BtbPrefetchXsdevBridgeTest, UnsyncedShadowUsesLinePhaseForCompleteness)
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

    const auto complete = decoder.decodeLine(req, false, bytes.data(),
                                            false, 0);
    EXPECT_TRUE(complete.fullyDecoded);
    EXPECT_FALSE(complete.missingCrossLineTail);
    ASSERT_EQ(complete.branches.size(), 15u);
    EXPECT_EQ(complete.branches.front().pc, base + 2);
    EXPECT_EQ(complete.branches.back().pc, base + 58);

    bytes[60] = 0x01; // C.NOP brings the byte-zero chain to +62.
    const auto incomplete = decoder.decodeLine(req, false, bytes.data(),
                                              false, 0);
    EXPECT_FALSE(incomplete.fullyDecoded);
    EXPECT_TRUE(incomplete.missingCrossLineTail);
    EXPECT_EQ(incomplete.branches.size(), complete.branches.size());
}

TEST(BtbPrefetchXsdevBridgeTest, OnlinePredecodeUsesCommittedBranches)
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

TEST(BtbPrefetchXsdevBridgeTest, PhantomL2RejectsMismatchedWriter)
{
    constexpr Addr pc = 0x8004;
    constexpr uint16_t asid = 0x1234;
    auto config = PhantomBtbPrefetcher::Config{};
    config.groupSize = 1;
    config.useRealL2 = true;
    PhantomBtbPrefetcher plugin(config);
    MockBtbHost host;
    uint16_t currentAsid = asid;
    host.hooks.getThreadFullAsid = [&](ThreadID) { return currentAsid; };
    plugin.setHost(&host);

    uint8_t bytes[64]{};
    uint32_t group = 0;
    uint64_t request = 0;
    bool acceptWrite = false;
    plugin.setTestL2([&](ThreadID, uint32_t index, uint64_t id,
                         const uint8_t *payload) {
        group = index;
        if (payload) {
            if (!acceptWrite) {
                return false;
            }
            std::copy_n(payload, sizeof(bytes), bytes);
        } else {
            request = id;
        }
        return true;
    });

    BranchOutcome branch;
    branch.fullAsid = asid;
    branch.branch.pc = pc;
    branch.branch.target = pc + 128;
    branch.branch.size = 4;
    branch.branch.isDirect = branch.taken = true;
    const auto hash = foldAsidHash16To4(asid);
    plugin.onCommitBlock(0, 1, pc, hash, {branch});
    EXPECT_EQ(plugin.getStats().backingStoreWrites, 0u);
    acceptWrite = true;
    plugin.onCommitBlock(0, 2, pc, hash, {branch});
    EXPECT_EQ(plugin.getStats().backingStoreWrites, 1u);

    const auto lookup = [&](ThreadID tid, uint16_t readerAsid) {
        request = 0;
        plugin.onDemandBranchMiss(tid, 0, readerAsid, pc);
        EXPECT_NE(request, 0u);
        plugin.onPhantomL2ReadResp(tid, group, request, true, bytes);
        std::vector<BTBEntry> entries;
        plugin.onS3Lookup(tid, pc, foldAsidHash16To4(readerAsid), entries);
        return entries;
    };
    EXPECT_TRUE(lookup(1, asid).empty());
    currentAsid = asid ^ 0x11;
    EXPECT_TRUE(lookup(0, currentAsid).empty());
    currentAsid = asid;
    plugin.onCodeSyncBarrier(0, asid, 0x80010000);
    EXPECT_TRUE(lookup(0, asid).empty());
    plugin.onCommitBlock(0, 3, pc, hash, {branch});
    const auto current = lookup(0, asid);
    ASSERT_EQ(current.size(), 1u);
    EXPECT_EQ(current.front().branch.target, branch.branch.target);
}

TEST(BtbPrefetchXsdevBridgeTest, PhantomL2RoundTripsSixWideBranches)
{
    constexpr Addr pc = 0x80000000;
    constexpr Addr target = 0xc0000000;
    PhantomBtbPrefetcher plugin(PhantomBtbPrefetcher::Config{});
    uint8_t bytes[64]{};
    uint32_t group = 0;
    uint64_t request = 0;
    plugin.setTestL2([&](ThreadID, uint32_t index, uint64_t id,
                         const uint8_t *payload) {
        if (payload)
            std::copy_n(payload, sizeof(bytes), bytes);
        group = index;
        request = id;
        return true;
    });

    std::vector<BranchOutcome> branches(6);
    for (unsigned i = 0; i < branches.size(); ++i) {
        auto &outcome = branches[i];
        outcome.taken = true;
        outcome.branch.pc = pc + 4 * i;
        outcome.branch.target = target + 4 * i;
        outcome.branch.size = i % 2 ? 2 : 4;
        outcome.branch.isIndirect = true;
    }
    const auto roundTrip = [&] {
        plugin.onCommitBlock(0, 1, pc, 0, branches);
        plugin.onDemandBranchMiss(0, 0, 0, pc);
        EXPECT_NE(request, 0u);
        plugin.onPhantomL2ReadResp(0, group, request, true, bytes);
        std::vector<BTBEntry> entries;
        plugin.onS3Lookup(0, pc, 0, entries);
        return entries;
    };
    const auto full = roundTrip();
    ASSERT_EQ(full.size(), branches.size());
    EXPECT_EQ(plugin.getStats().backingStoreBranchesTruncated, 0u);
    for (unsigned i = 0; i < full.size(); ++i) {
        EXPECT_EQ(full[i].branch.pc, branches[i].branch.pc);
        EXPECT_EQ(full[i].branch.target, branches[i].branch.target);
        EXPECT_EQ(full[i].branch.size, branches[i].branch.size);
        EXPECT_TRUE(full[i].branch.isIndirect);
    }

    plugin.onCodeSyncBarrier(0, 0, 1);
    for (unsigned i = 0; i < branches.size(); ++i)
        branches[i].branch.target = target + (Addr(i + 1) << 33);
    const auto partial = roundTrip();
    ASSERT_EQ(partial.size(), 2u);
    EXPECT_EQ(plugin.getStats().backingStoreBranchesTruncated, 4u);
    for (unsigned i = 0; i < partial.size(); ++i)
        EXPECT_EQ(partial[i].branch.target, branches[i].branch.target);
}

TEST(BtbPrefetchXsdevBridgeTest, PhantomL2IsolatesInstances)
{
    constexpr Addr pc = 0x8004;
    auto config = PhantomBtbPrefetcher::Config{};
    config.groupSize = 1;
    PhantomBtbPrefetcher writer(config);
    PhantomBtbPrefetcher reader(config);
    uint8_t sharedL2[64]{};
    uint32_t group = 0;
    uint64_t request = 0;
    const auto access = [&](ThreadID, uint32_t index, uint64_t id,
                            const uint8_t *payload) {
        if (payload) {
            group = index;
            std::copy_n(payload, sizeof(sharedL2), sharedL2);
        } else {
            EXPECT_EQ(index, group);
            request = id;
        }
        return true;
    };
    writer.setTestL2(access);
    reader.setTestL2(access);
    BranchOutcome branch;
    branch.branch.pc = pc;
    branch.branch.target = pc + 128;
    branch.branch.size = 4;
    branch.branch.isDirect = branch.taken = true;

    writer.onCommitBlock(0, 1, pc, 0, {branch});
    ASSERT_EQ(writer.getStats().backingStoreWrites, 1u);
    const auto lookup = [&](PhantomBtbPrefetcher &plugin) {
        request = 0;
        plugin.onDemandBranchMiss(0, 0, 0, pc);
        EXPECT_NE(request, 0u);
        plugin.onPhantomL2ReadResp(0, group, request, true, sharedL2);
        std::vector<BTBEntry> entries;
        plugin.onS3Lookup(0, pc, 0, entries);
        return entries;
    };
    EXPECT_EQ(lookup(writer).size(), 1u);
    writer.onCodeSyncBarrier(0, 0, 1);
    EXPECT_TRUE(lookup(reader).empty());
    reader.onCommitBlock(0, 1, pc, 0, {branch});
    EXPECT_EQ(lookup(reader).size(), 1u);
}

TEST(BtbPrefetchXsdevBridgeTest, ResidentProbeCompletesInSamePrediction)
{
    constexpr Addr line = 0x8000;
    auto config = BoomerangBtbPrefetcher::Config{};
    BoomerangBtbPrefetcher plugin(config);
    MockBtbHost host;
    host.hooks.isLineInL1I =
        [](Addr paddr, bool secure) { return paddr == line && !secure; };
    host.decode = [](const BtbPredecodeRequest &req) {
        BranchInfo jump;
        jump.pc = req.line.lineVaddr + 4;
        jump.target = req.line.lineVaddr + 128;
        jump.size = 4;
        jump.isDirect = true;
        return BtbPredecodeResult{{jump}, true, false};
    };
    unsigned requests = 0;
    host.issue = [&](const InstPrefetchRequest &req) {
        ++requests;
        EXPECT_TRUE(req.highPriorityProbe);
        EXPECT_TRUE(plugin.isBlockingBpuForProbe(req.tid));
        BtbLineAvailableEvent event;
        event.tid = req.tid;
        event.lineVaddr = event.linePaddr = req.lineVaddr;
        event.algoTag = req.algoTag;
        event.isAlgoPrefetch = true;
        event.l1iHitAtProbe = true;
        plugin.onLineAvailable(event);
        return 1;
    };

    plugin.setHost(&host);
    plugin.onS3PredictionFinalized(0, line, 0, FullBTBPrediction{}, false);
    EXPECT_EQ(requests, 1u);
    EXPECT_FALSE(plugin.isBlockingBpuForProbe(0));
    EXPECT_TRUE(plugin.retryPredictionAfterProbe(0));
    FullBTBPrediction retry;
    std::vector<BTBEntry> entries;
    plugin.onS3Lookup(0, line, 0, entries);
    retry.btbEntries.assign(entries.begin(), entries.end());
    plugin.onS3PredictionFinalized(0, line, 0, retry, false);
    EXPECT_FALSE(plugin.retryPredictionAfterProbe(0));
    ASSERT_EQ(retry.btbEntries.size(), 1u);
    EXPECT_EQ(retry.getTarget(64), line + 128);
    EXPECT_EQ(requests, 1u);
    EXPECT_EQ(plugin.getStats().bpuProbeStallCycles, 0u);
}

TEST(BtbPrefetchXsdevBridgeTest, AsyncProbeRefillsMbtbBeforeRetry)
{
    constexpr Addr start = 0x8000;
    constexpr Addr destination = 0x9000;
    MBTB mbtb(128, 20, 4, 2);
    mbtb.setComponentIdx(0);
    auto config = BoomerangBtbPrefetcher::Config{};
    config.nextBlocks = 0;
    BoomerangBtbPrefetcher plugin(config);
    MockBtbHost host;
    unsigned requests = 0;
    BtbLineAvailableEvent response;
    host.issue = [&](const InstPrefetchRequest &req) {
        response.tid = req.tid;
        response.lineVaddr = response.linePaddr = req.lineVaddr;
        response.algoTag = req.algoTag;
        response.isAlgoPrefetch = true;
        response.requestId = ++requests;
        return response.requestId;
    };
    host.hooks.insertMbtbEntryEx = [&](
        ThreadID tid, uint8_t asid, const BTBEntry &entry, bool lowPriority) {
        mbtb.insertPrefetchEntry(entry, asid, lowPriority, tid);
    };
    host.hooks.lookupMbtbNoSideEffect = [&](
        ThreadID tid, uint8_t asid, Addr pc) {
        return mbtb.lookupEntriesNoSideEffect(pc, tid, asid);
    };
    host.decode = [](const BtbPredecodeRequest &) {
        BranchInfo jump;
        jump.pc = start + 4;
        jump.target = destination;
        jump.size = 4;
        jump.isDirect = true;
        return BtbPredecodeResult{{jump}, true, false};
    };
    plugin.setHost(&host);
    const auto predict = [&] {
        std::vector<FullBTBPrediction> preds(4);
        for (auto &pred : preds) {
            pred.bbStart = start;
        }
        mbtb.putPCHistory(start, {}, preds);
        plugin.onS3PredictionFinalized(0, start, 0, preds.back(), false);
        return preds.back();
    };

    const auto miss = predict();
    EXPECT_TRUE(miss.btbEntries.empty());
    EXPECT_TRUE(plugin.retryPredictionAfterProbe(0));
    ASSERT_EQ(requests, 1u);

    auto stale = response;
    ++stale.requestId;
    plugin.onLineAvailable(stale);
    EXPECT_TRUE(plugin.isBlockingBpuForProbe(0));
    plugin.onLineAvailable(response);
    EXPECT_FALSE(plugin.isBlockingBpuForProbe(0));
    auto retry = predict();
    EXPECT_FALSE(plugin.retryPredictionAfterProbe(0));
    ASSERT_EQ(retry.btbEntries.size(), 1u);
    EXPECT_EQ(retry.getTarget(64), destination);
    EXPECT_EQ(requests, 1u);
}

TEST(BtbPrefetchXsdevBridgeTest, FailedAndCanceledProbesRemainEligible)
{
    constexpr Addr line = 0x8000;
    auto config = BoomerangBtbPrefetcher::Config{};
    config.nextBlocks = 0;
    BoomerangBtbPrefetcher plugin(config);
    MockBtbHost host;
    std::vector<InstPrefetchRequest> requests;
    bool accepted = true;
    host.issue = [&](const InstPrefetchRequest &req) {
        requests.push_back(req);
        return accepted ? requests.size() : 0;
    };
    plugin.setHost(&host);
    const auto predict = [&] {
        plugin.onS3PredictionFinalized(0, line, 0, FullBTBPrediction{}, false);
    };

    predict();
    ASSERT_EQ(requests.size(), 1u);
    ASSERT_TRUE(plugin.isBlockingBpuForProbe(0));
    EXPECT_TRUE(plugin.retryPredictionAfterProbe(0));
    plugin.onAlgoPrefetchCanceled(0, line, requests.back().algoTag, 2);
    plugin.onAlgoPrefetchFailed(0, line, requests.back().algoTag, 2);
    EXPECT_TRUE(plugin.isBlockingBpuForProbe(0));
    plugin.onAlgoPrefetchCanceled(0, line, requests.back().algoTag, 1);
    EXPECT_FALSE(plugin.isBlockingBpuForProbe(0));
    predict();
    accepted = false;
    predict();
    ASSERT_EQ(requests.size(), 2u);
    EXPECT_FALSE(plugin.isBlockingBpuForProbe(0));
    predict();
    accepted = true;
    predict();
    EXPECT_EQ(requests.size(), 3u);
    EXPECT_TRUE(plugin.isBlockingBpuForProbe(0));
}

TEST(BtbPrefetchXsdevBridgeTest, SecureFillTrainsOnlyItsOwnEviction)
{
    constexpr Addr start = 0x8000;
    constexpr Addr next = start + 64;
    constexpr Addr phys = 0x10000;
    constexpr Addr alias = 0x9000;
    constexpr uint8_t seq = 3;

    for (const bool evictSecure : {false, true}) {
        SCOPED_TRACE(evictSecure);
        auto config = DivConqBtbPrefetcher::Config{};
        config.rluEntries = 1;
        DivConqBtbPrefetcher plugin(config);
        MockBtbHost host;
        std::vector<InstPrefetchRequest> issued;
        host.issue = [&](const InstPrefetchRequest &req) {
            issued.push_back(req);
            return issued.size();
        };
        host.decode = [](const BtbPredecodeRequest &) {
            return BtbPredecodeResult{{}, true, false};
        };
        plugin.setHost(&host);
        const auto issueFromStart = [&] {
            plugin.onL1IDemandAccess(0, start, start, false, true, false,
                                     false, false);
            // DivConq issues up to two of the four candidates per cycle.
            plugin.tick(0);
            plugin.tick(0);
            return std::any_of(issued.begin(), issued.end(),
                [](const auto &req) {
                    return req.lineVaddr == next && req.algoTag == seq;
                });
        };
        ASSERT_TRUE(issueFromStart());

        plugin.onL1IFill(0, next, phys, true, true);
        BtbLineAvailableEvent line;
        line.lineVaddr = next;
        line.linePaddr = phys;
        line.isSecure = true;
        line.isAlgoPrefetch = true;
        line.algoTag = seq;
        plugin.onLineAvailable(line);
        plugin.onL1IFill(0, alias, phys, false, false);
        plugin.onL1IEvict(phys, false, true);
        if (evictSecure) {
            plugin.onL1IEvict(phys, true, true);
        }

        // Replace the old RLU entry so it cannot suppress a new request.
        line = {};
        line.lineVaddr = line.linePaddr = alias;
        line.isDemand = true;
        plugin.onLineAvailable(line);
        plugin.onSquash(0, 0, start);
        // Refill the source to sample the Seq bits after eviction training.
        plugin.onL1IEvict(start, false, false);
        issued.clear();
        EXPECT_EQ(issueFromStart(), !evictSecure);
    }
}

TEST(BtbPrefetchXsdevBridgeTest, RvcTailCompletionKeepsPhaseByAsidAndEpoch)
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

TEST(BtbPrefetchXsdevBridgeTest, FtqTruncationPreservesReadersAndSibling)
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

TEST(BtbPrefetchXsdevBridgeTest, PhantomAddressUsesFullVirtualGroupCount)
{
    auto config = PhantomBtbPrefetcher::Config{};
    config.virtualGroups = 6145;
    PhantomBtbPrefetcher plugin(config);
    constexpr Addr base = 0x200000;
    EXPECT_EQ(plugin.testGroupAddress(base, 0), base);
    EXPECT_EQ(plugin.testGroupAddress(base, 4096), base + 4096 * 64);
    EXPECT_EQ(plugin.testGroupAddress(base, 6144), base + 6144 * 64);
    EXPECT_EQ(plugin.testGroupAddress(base, 6145), base);
}

} // anonymous namespace
} // namespace gem5::branch_prediction::btb_pred::test
