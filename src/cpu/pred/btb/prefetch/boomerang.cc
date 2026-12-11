/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "cpu/pred/btb/prefetch/boomerang.hh"

namespace gem5::branch_prediction::btb_pred
{
#ifdef UNIT_TEST
namespace test
{
#endif

namespace
{

constexpr Addr kLineSize = 64ULL;
constexpr Addr kLineMask = ~(kLineSize - 1ULL);
constexpr Addr kHalfLineMask = ~31ULL;
constexpr size_t kBranchlessFilterEntries = 16;
constexpr uint64_t kProbeTimeoutCycles = 256ULL;
// The high bit distinguishes Next-2 requests from demand probes.
constexpr uint8_t kProbeEpochMask = 0x7f;
constexpr uint8_t kNextBlocksTagBit = 0x80;
constexpr uint64_t kPbEntryBits = 84;

bool
isEligibleBranch(const BranchInfo &br)
{
    return br.size != 0 &&
        (br.isReturn || br.isIndirect ||
         (br.isDirect && br.target != 0 && br.target != br.pc + br.size));
}

} // anonymous namespace

#ifdef UNIT_TEST
BoomerangBtbPrefetcher::BoomerangBtbPrefetcher(
    const Config &config, unsigned width, bool sync)
    : BoomerangBtbPrefetcher({{width}, sync}, config)
{}
#else
BoomerangBtbPrefetcher::BoomerangBtbPrefetcher(
    const BoomerangBtbPrefetcherParams &p)
    : BoomerangBtbPrefetcher(p, Config{
          p.mode, p.pb_entries, p.next_blocks, p.max_walk_lines
      })
{}
#endif

BoomerangBtbPrefetcher::BoomerangBtbPrefetcher(
    const Params &p, const Config &config)
    : BaseSpatialBtbPrefetcher(p), cfg(config),
      fullProbeMode(cfg.mode == "full_probe"),
      pbCapacity(cfg.pbEntries),
      threadStates(4)
{
    rejectInvalidConfig(!fullProbeMode && cfg.mode != "fdip_return",
                        "Invalid Boomerang mode (expected full_probe or "
                        "fdip_return)");
    rejectInvalidConfig(cfg.nextBlocks > MaxNextBlocks,
                        "Boomerang next_blocks must be in [0, 32]");
    rejectInvalidConfig(cfg.maxWalkLines == 0 ||
                        cfg.maxWalkLines > MaxWalkLines,
                        "Boomerang max_walk_lines must be in [1, 64]");
}

uint64_t
BoomerangBtbPrefetcher::computeStorageBytes() const
{
    return (uint64_t(pbCapacity) * kPbEntryBits + 7) / 8;
}

void
BoomerangBtbPrefetcher::tick(ThreadID tid)
{
    if (!fullProbeMode || tid < 0) {
        return;
    }
    auto &ps = ensureThreadState(tid);
    if (!ps.active) {
        return;
    }

    const uint64_t now = static_cast<uint64_t>(curCycle());
    if ((now >= ps.startCycle &&
         now - ps.startCycle >= kProbeTimeoutCycles) ||
        ps.stallTicks >= kProbeTimeoutCycles) {
        const auto id = ps.pendingRequestId;
        onAlgoPrefetchFailed(tid, ps.currentLineVaddr, ps.probeEpoch, id);
        if (host && id) {
            host->cancelInstPrefetch(id);
        }
        return;
    }

    ++ps.stallTicks;
    ++stats.bpuProbeStallCycles;
}

bool
BoomerangBtbPrefetcher::isBlockingBpuForProbe(ThreadID tid) const
{
    if (!fullProbeMode || tid < 0) {
        return false;
    }
    const size_t idx = static_cast<size_t>(tid);
    return idx < threadStates.size() && threadStates[idx].active;
}

bool
BoomerangBtbPrefetcher::retryPredictionAfterProbe(ThreadID tid) const
{
    return fullProbeMode && tid >= 0 && size_t(tid) < threadStates.size() &&
        (threadStates[tid].active || threadStates[tid].retryPrediction);
}

void
BoomerangBtbPrefetcher::onS3Lookup(
    ThreadID tid, Addr startAddr, uint8_t asidHash,
    std::vector<BTBEntry> &mbtbEntries)
{
    ++stats.lookupsS3;
    if (tid < 0 || pb.empty()) {
        return;
    }

    const Addr endAddr = windowEnd(startAddr);
    if (endAddr <= startAddr) {
        return;
    }

    const auto fullAsid = host ?
        host->getThreadFullAsid(tid) : 0;
    const auto codeEpoch = host ?
        host->getThreadCodeEpoch(tid) : 0;
    const size_t initialSize = mbtbEntries.size();

    for (auto it = pb.begin(); it != pb.end(); ) {
        if (it->asidHash == asidHash &&
            (!host || it->fullAsid == fullAsid) &&
            (!host || it->codeEpoch == codeEpoch) &&
            it->entry.valid &&
            it->entry.branch.pc >= startAddr &&
            it->entry.branch.pc < endAddr) {
            const Addr pc = it->entry.branch.pc;
            if (!containsValidBranchPC(mbtbEntries, pc) &&
                !isAlreadyInMbtb(tid, asidHash, pc)) {
                mbtbEntries.push_back(it->entry);
                if (backfillMbtb(tid, asidHash, it->entry)) {
                    it = pb.erase(it);
                    continue;
                }
            }
        }
        ++it;
    }

    finalizeS3SideSupply(mbtbEntries, initialSize);
}

void
BoomerangBtbPrefetcher::onS3PredictionFinalized(
    ThreadID tid, Addr startAddr, uint8_t asidHash,
    const FullBTBPrediction &finalPred, bool ubtbHitAtS1,
    bool entryIsControlTarget)
{
    (void)ubtbHitAtS1;
    if (!fullProbeMode || tid < 0 ||
        cfg.maxWalkLines == 0 || !host) {
        return;
    }

    auto &ps = ensureThreadState(tid);
    ps.retryPrediction = false;
    if (!finalPred.btbEntries.empty()) {
        ps.skipOnceValid = false;
    } else if (!ps.active) {
        startProbe(tid, startAddr, asidHash, ps, entryIsControlTarget);
    }
}

void
BoomerangBtbPrefetcher::onLineAvailable(const BtbLineAvailableEvent &ev)
{
    if (!host || ev.tid < 0 ||
        (host && ev.fullAsid !=
            host->getThreadFullAsid(ev.tid)) ||
        (host && ev.codeEpoch !=
            host->getThreadCodeEpoch(ev.tid))) {
        return;
    }

    auto &ps = ensureThreadState(ev.tid);
    const Addr lineVaddr = ev.lineVaddr & kLineMask;
    bool demandProbe = false;
    if (ev.isAlgoPrefetch) {
        if (ps.asidHash != ev.asidHash ||
            (host && ps.fullAsid != ev.fullAsid) ||
            (host && ps.codeEpoch != ev.codeEpoch)) {
            return;
        }

        demandProbe = (ev.requestId || ev.l1iHitAtProbe) &&
            matchesProbe(ps, ev.lineVaddr, ev.algoTag, ev.requestId);
        const Addr firstLine = ps.initialAnchorPC & kLineMask;
        const auto block = (lineVaddr - firstLine) / kLineSize;
        const bool nextBlock = ev.requestId && block > 0 &&
            lineVaddr > firstLine && block <= ps.nextBlockRequestIds.size() &&
            ev.algoTag == (kNextBlocksTagBit | ps.probeEpoch) &&
            ev.requestId == ps.nextBlockRequestIds[block - 1];
        if (!demandProbe && !nextBlock) {
            return;
        }
    } else if (fullProbeMode || !ev.isFdip) {
        return;
    }

    bool inInitWin = false;
    if (demandProbe && ps.missingTail) {
        auto prev = ps.previousLine;
        // This response supplies the high parcel of the previous line.
        prev.nextLineResidentInL1I = true;
        bool previousDecoded = false;
        const bool found = fillFromLine(
            prev, true, ps.previousAnchor, ps.previousAnchorIsControlTarget,
            true, ps.initialAnchorPC, nullptr, &inInitWin, &previousDecoded);
        if (ps.walkStep == 1) {
            ps.initialWindowDecoded = previousDecoded;
        }
        ps.foundInInitialWindow |= inInitWin;
        if (found) {
            if (ps.initialWindowDecoded && !ps.foundInInitialWindow) {
                recordBranchlessFilter(ev.tid, ps, ps.initialAnchorPC,
                                       ps.initialAnchorIsControlTarget);
            }
            finishProbe(ps);
            return;
        }
    }

    const bool continuation = demandProbe && ps.walkStep != 0;
    const Addr anchor = demandProbe ?
        (continuation ? lineVaddr : ps.initialAnchorPC) :
        ev.entryStartPC;
    const bool anchorIsControlTarget =
        !continuation && ev.entryIsControlTarget;
    bool missingTail = false;
    bool fullyDecoded = false;
    inInitWin = false;
    const bool foundTerminator = fillFromLine(
        ev, demandProbe || ev.hasFtqContext, anchor,
        anchorIsControlTarget, demandProbe, ps.initialAnchorPC,
        &missingTail, &inInitWin, &fullyDecoded);
    if (demandProbe) {
        ps.foundInInitialWindow |= inInitWin;
        if (!continuation) {
            ps.initialWindowDecoded = fullyDecoded;
        }
    }

    if (!demandProbe) {
        return;
    }
    if (foundTerminator) {
        if (ps.initialWindowDecoded && !ps.foundInInitialWindow) {
            recordBranchlessFilter(ev.tid, ps, ps.initialAnchorPC,
                                   ps.initialAnchorIsControlTarget);
        }
        finishProbe(ps);
    } else if (ps.walkStep + 1 == cfg.maxWalkLines ||
               lineVaddr > std::numeric_limits<Addr>::max() - kLineSize) {
        finishProbe(ps);
        if (ps.initialWindowDecoded && !ps.foundInInitialWindow) {
            recordBranchlessFilter(ev.tid, ps, ps.initialAnchorPC,
                                   ps.initialAnchorIsControlTarget);
        }
    } else {
        if (fullyDecoded && !missingTail && continuation) {
            recordBranchlessFilter(ev.tid, ps, lineVaddr, false);
        }
        ps.missingTail = missingTail;
        if (missingTail) {
            ps.previousLine = ev;
            ps.previousAnchor = anchor;
            ps.previousAnchorIsControlTarget = anchorIsControlTarget;
        }
        ++ps.walkStep;
        ps.currentLineVaddr += kLineSize;
        issueProbe(ev.tid, ps.currentLineVaddr, ps.currentLineVaddr,
                   ps.probeEpoch);
    }
}

void
BoomerangBtbPrefetcher::onSquash(
    ThreadID tid, FetchTargetId squashFtqId, Addr redirectPC)
{
    (void)squashFtqId;
    (void)redirectPC;
    if (tid >= 0) {
        auto &ps = ensureThreadState(tid);
        ps.skipOnceValid = false;
        ps.skipOnceAnchor = 0;
        ps.skipOnceControlTarget = false;
        cancelProbe(ps);
    }
}

void
BoomerangBtbPrefetcher::onAlgoPrefetchFailed(
    ThreadID tid, Addr lineVaddr, uint8_t algoTag, uint64_t requestId)
{
    if (tid >= 0) {
        auto &ps = ensureThreadState(tid);
        if (matchesProbe(ps, lineVaddr, algoTag, requestId)) {
            ps.skipOnceValid = true;
            ps.skipOnceAnchor = ps.initialAnchorPC;
            ps.skipOnceControlTarget = ps.initialAnchorIsControlTarget;
            cancelProbe(ps);
        }
    }
}

void
BoomerangBtbPrefetcher::onCodeSyncBarrier(
    ThreadID tid, uint16_t fullAsid, uint32_t newCodeEpoch)
{
    (void)fullAsid;
    (void)newCodeEpoch;
    if (tid >= 0) {
        auto &ps = ensureThreadState(tid);
        ps.skipOnceValid = false;
        ps.skipOnceAnchor = 0;
        ps.skipOnceControlTarget = false;
        cancelProbe(ps);
    }
    pb.clear();
    branchlessFilter.clear();
}

void
BoomerangBtbPrefetcher::onInvalidateFalseBranch(
    ThreadID tid, uint8_t asidHash, Addr falseBranchPC)
{
    (void)tid;
    for (auto it = pb.begin(); it != pb.end(); ) {
        if (it->asidHash == asidHash && it->entry.valid &&
            it->entry.branch.pc == falseBranchPC) {
            it = pb.erase(it);
            ++stats.falseBranchesInvalidated;
        } else {
            ++it;
        }
    }
}

void
BoomerangBtbPrefetcher::cancelProbe(ThreadProbeState &ps)
{
    ps.active = false;
    ps.retryPrediction = false;
    ps.pendingRequestId = 0;
    ps.nextBlockRequestIds.clear();
    ps.probeEpoch = (ps.probeEpoch + 1) & kProbeEpochMask;
}

void
BoomerangBtbPrefetcher::finishProbe(ThreadProbeState &ps)
{
    ps.active = false;
    ps.pendingRequestId = 0;
    ps.skipOnceValid = true;
    ps.skipOnceAnchor = ps.initialAnchorPC;
    ps.skipOnceControlTarget = ps.initialAnchorIsControlTarget;
}

bool
BoomerangBtbPrefetcher::matchesProbe(
    const ThreadProbeState &ps, Addr lineVaddr, uint8_t tag,
    uint64_t requestId)
{
    return ps.active && lineVaddr == ps.currentLineVaddr &&
           tag == ps.probeEpoch && requestId == ps.pendingRequestId;
}

void
BoomerangBtbPrefetcher::startProbe(
    ThreadID tid, Addr startAddr, uint8_t asidHash, ThreadProbeState &ps,
    bool entryIsControlTarget)
{
    const uint16_t fullAsid = host ?
        host->getThreadFullAsid(tid) : 0;
    const uint32_t codeEpoch = host ?
        host->getThreadCodeEpoch(tid) : 0;
    if (ps.skipOnceValid) {
        const bool sameAnchor = ps.skipOnceAnchor == startAddr &&
            ps.skipOnceControlTarget == entryIsControlTarget;
        ps.skipOnceValid = false;
        ps.skipOnceAnchor = 0;
        if (sameAnchor) {
            return;
        }
    }
    for (const auto &f : branchlessFilter) {
        if (f.tid == tid && f.asidHash == asidHash &&
            f.fullAsid == fullAsid && f.codeEpoch == codeEpoch &&
            f.anchorPC == startAddr &&
            f.controlTarget == entryIsControlTarget) {
            return;
        }
    }

    const Addr lineVaddr = startAddr & kLineMask;
    Addr linePaddr = 0;
    bool inL1I = false;
    if (host &&
        !host->translateAndCheckL1I(tid, lineVaddr, linePaddr, inL1I)) {
        return;
    }

    const uint8_t epoch = (ps.probeEpoch + 1) & kProbeEpochMask;
    ps = ThreadProbeState{};
    ps.active = true;
    ps.probeEpoch = epoch;
    ps.initialAnchorPC = startAddr;
    ps.initialAnchorIsControlTarget = entryIsControlTarget;
    ps.currentLineVaddr = lineVaddr;
    ps.asidHash = asidHash;
    ps.fullAsid = fullAsid;
    ps.codeEpoch = codeEpoch;
    ps.startCycle = static_cast<uint64_t>(curCycle());

    // The request can complete synchronously on an L1I hit.
    if (!issueProbe(tid, lineVaddr, startAddr, epoch,
                    entryIsControlTarget) || inL1I) {
        return;
    }

    // Probe the next blocks only after an initial L1I miss.
    Addr nextLine = lineVaddr;
    for (unsigned k = 0; k < cfg.nextBlocks; ++k) {
        auto &current = ensureThreadState(tid);
        if (current.probeEpoch != epoch ||
            nextLine > std::numeric_limits<Addr>::max() - kLineSize) {
            break;
        }
        nextLine += kLineSize;
        ++stats.instPrefetchRequests;
        const auto id = host->issueInstPrefetch({
                tid, nextLine, startAddr, 0,
                static_cast<uint8_t>(kNextBlocksTagBit | epoch),
                static_cast<uint8_t>(k + 1), false
            });
        if (!id) {
            break;
        }
        current.nextBlockRequestIds.push_back(id);
        ++stats.instPrefetchAccepted;
    }
}

bool
BoomerangBtbPrefetcher::issueProbe(
    ThreadID tid, Addr lineVaddr, Addr anchor, uint8_t epoch,
    bool entryIsControlTarget)
{
    ++stats.instPrefetchRequests;
    // A resident line may respond inline with the reserved request ID zero.
    ensureThreadState(tid).pendingRequestId = 0;
    const auto id = host->issueInstPrefetch(
        {tid, lineVaddr, anchor, 0, epoch, 0, true, entryIsControlTarget});
    if (id) {
        ++stats.instPrefetchAccepted;
        auto &ps = ensureThreadState(tid);
        if (matchesProbe(ps, lineVaddr, epoch, 0))
            ps.pendingRequestId = id;
        return true;
    }
    onAlgoPrefetchFailed(tid, lineVaddr, epoch, 0);
    return false;
}

bool
BoomerangBtbPrefetcher::fillFromLine(
    const BtbLineAvailableEvent &ev, bool hasAnchor, Addr anchor,
    bool anchorIsControlTarget, bool demandProbe, Addr initialWindowStart,
    bool *missingTailOut, bool *inInitialWindowOut, bool *fullyDecodedOut)
{
    auto line = ev;
    line.lineVaddr &= kLineMask;
    line.linePaddr &= kLineMask;
    auto result = host->predecode({
        line, false, false, false, hasAnchor, anchor, anchorIsControlTarget
    });
    auto &decoded = result.branches;
    if (fullyDecodedOut) {
        *fullyDecodedOut = result.fullyDecoded;
    }
    if (missingTailOut) {
        *missingTailOut = result.missingCrossLineTail;
    }
    if (inInitialWindowOut) {
        *inInitialWindowOut = false;
    }

    const Addr initialWindowEnd =
        demandProbe ? windowEnd(initialWindowStart) : 0;

    ++stats.linesScanned;
    stats.branchesDecoded += decoded.size();
    std::sort(decoded.begin(), decoded.end(),
              [](const BranchInfo &a, const BranchInfo &b) {
                  return a.pc < b.pc;
              });
    bool foundTerminator = false;
    for (const auto &br : decoded) {
        if (!isEligibleBranch(br)) {
            ++stats.branchesFilteredOut;
            continue;
        }

        ++stats.branchesAdmitted;
        if (demandProbe && inInitialWindowOut &&
            br.pc >= initialWindowStart && br.pc < initialWindowEnd) {
            *inInitialWindowOut = true;
        }
        // Section IV-B uses the first branch at or after the block
        // entry. Direction prediction follows BTB miss resolution.
        const bool terminator =
            demandProbe && !foundTerminator && br.pc >= anchor;
        foundTerminator |= terminator;
        if (isAlreadyInMbtb(ev.tid, ev.asidHash, br.pc)) {
            ++stats.redundantArrivals;
            continue;
        }

        BTBEntry entry(br);
        entry.ctr = br.isCond ? -1 : 0;
        if (br.isIndirect || br.isReturn) {
            entry.branch.target = 0;
        }
        if (demandProbe && br.pc >= initialWindowStart &&
            br.pc < initialWindowEnd) {
            ensureThreadState(ev.tid).retryPrediction = true;
        }
        if (!terminator || !backfillMbtb(ev.tid, ev.asidHash, entry)) {
            insertIntoPb(ev, entry);
        }
    }
    return foundTerminator;
}

bool
BoomerangBtbPrefetcher::backfillMbtb(
    ThreadID tid, uint8_t asidHash, const BTBEntry &entry)
{
    if (!host || !host->insertMbtbEntry(tid, asidHash, entry, true)) {
        return false;
    }
    ++stats.promotionsToMbtb;
    return true;
}

BoomerangBtbPrefetcher::ThreadProbeState &
BoomerangBtbPrefetcher::ensureThreadState(ThreadID tid)
{
    const size_t idx = static_cast<size_t>(tid);
    if (idx >= threadStates.size()) {
        threadStates.resize(idx + 1);
    }
    return threadStates[idx];
}

bool
BoomerangBtbPrefetcher::isAlreadyInMbtb(
    ThreadID tid, uint8_t asidHash, Addr branchPC) const
{
    if (!host) {
        return false;
    }
    const auto existing = host->lookupMbtbNoSideEffect(
        tid, asidHash, branchPC & kHalfLineMask);
    return containsValidBranchPC(existing, branchPC);
}

void
BoomerangBtbPrefetcher::insertIntoPb(
    const BtbLineAvailableEvent &ev, const BTBEntry &entry)
{
    if (pbCapacity == 0) {
        return;
    }
    for (auto &slot : pb) {
        if (slot.asidHash == ev.asidHash && slot.fullAsid == ev.fullAsid &&
            slot.codeEpoch == ev.codeEpoch &&
            slot.entry.branch.pc == entry.branch.pc) {
            slot.entry = entry;
            ++stats.redundantArrivals;
            return;
        }
    }
    if (pb.size() >= static_cast<size_t>(pbCapacity)) {
        pb.pop_front();
        ++stats.sideBufferEvicts;
    }
    pb.push_back(PbEntry{ev.asidHash, ev.fullAsid, ev.codeEpoch, entry});
    ++stats.sideBufferInserts;
}

void
BoomerangBtbPrefetcher::recordBranchlessFilter(
    ThreadID tid, const ThreadProbeState &ps, Addr filterAnchorPC,
    bool controlTarget)
{
    for (const auto &f : branchlessFilter) {
        if (f.tid == tid && f.asidHash == ps.asidHash &&
            f.fullAsid == ps.fullAsid && f.codeEpoch == ps.codeEpoch &&
            f.anchorPC == filterAnchorPC && f.controlTarget == controlTarget) {
            return;
        }
    }
    if (branchlessFilter.size() >= kBranchlessFilterEntries) {
        branchlessFilter.pop_front();
    }
    branchlessFilter.push_back(BranchlessFilterEntry{
        tid, ps.asidHash, ps.fullAsid, ps.codeEpoch, filterAnchorPC,
        controlTarget});
}

#ifdef UNIT_TEST
} // namespace test
#endif
} // namespace gem5::branch_prediction::btb_pred
