/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "cpu/pred/btb/prefetch/skia.hh"

namespace gem5::branch_prediction::btb_pred
{
#ifdef UNIT_TEST
namespace test
{
#endif

#ifdef UNIT_TEST
SkiaBtbPrefetcher::SkiaBtbPrefetcher(
    const Config &config, unsigned width, bool sync)
    : SkiaBtbPrefetcher({{width}, sync}, config)
{}
#else
SkiaBtbPrefetcher::SkiaBtbPrefetcher(const SkiaBtbPrefetcherParams &p)
    : SkiaBtbPrefetcher(p, Config{
          p.mode, p.u_sbb_sets, p.u_sbb_ways, p.r_sbb_sets, p.r_sbb_ways,
          p.tag_bits, p.suppress_mbtb_alloc, p.strict_tag_match,
          p.bypass_early_fast_train
      })
{}
#endif

SkiaBtbPrefetcher::SkiaBtbPrefetcher(
    const Params &p, const Config &config)
    : BaseSpatialBtbPrefetcher(p), cfg(config),
      tagBits(std::clamp(cfg.tagBits, 1u, 16u)),
      doHead(cfg.mode == "both" || cfg.mode == "head"),
      doTail(cfg.mode == "both" || cfg.mode == "tail"),
      uSbb(std::max(1u, cfg.uSbbSets),
           std::vector<SbbEntry>(std::max(1u, cfg.uSbbWays))),
      rSbb(std::max(1u, cfg.rSbbSets),
           std::vector<SbbEntry>(std::max(1u, cfg.rSbbWays)))
{
    rejectInvalidConfig(!doHead && !doTail,
                        "Invalid Skia mode (expected both, head or tail)");
}

uint64_t
SkiaBtbPrefetcher::computeStorageBytes() const
{
    // Figure 12 budgets 78 bits per U entry and 20 bits per R entry.
    const uint64_t bits = 78ULL * uSbb.size() * uSbb.front().size() +
                          20ULL * rSbb.size() * rSbb.front().size();
    return (bits + 7) / 8;
}

void
SkiaBtbPrefetcher::onLineAvailable(const BtbLineAvailableEvent &ev)
{
    if (!host || !ev.isFdip || (!doHead && !doTail)) {
        return;
    }

    if (ev.codeEpoch != host->getThreadCodeEpoch(ev.tid)) {
        return;
    }

    const auto result = host->predecode({ev, true, doHead, doTail});
    const auto &decoded = result.branches;

    ++stats.linesScanned;
    stats.branchesDecoded += decoded.size();
    for (const BranchInfo &br : decoded) {
        if (br.size == 0 || br.isCond ||
            (!br.isReturn && (!br.isDirect || br.isIndirect))) {
            ++stats.branchesFilteredOut;
            continue;
        }
        if (host &&
            containsValidBranchPC(
                host->lookupMbtbNoSideEffect(ev.tid, ev.asidHash, br.pc),
                br.pc)) {
            ++stats.branchesFilteredOut;
            continue;
        }

        ++stats.branchesAdmitted;
        insert(br.isReturn ? rSbb : uSbb, ev.asidHash, ev.fullAsid, br);
    }
}

void
SkiaBtbPrefetcher::onS3Lookup(
    ThreadID, Addr startAddr, uint8_t asidHash,
    std::vector<BTBEntry> &mbtbEntries)
{
    ++stats.lookupsS3;
    const Addr endAddr = windowEnd(startAddr);
    if (endAddr <= startAddr) {
        return;
    }

    const size_t originalSize = mbtbEntries.size();
    const Addr lastLine = (endAddr - 1) & lineMask;
    for (Addr line = startAddr & lineMask; ; line += lineSize) {
        appendMatches(uSbb, line, asidHash, startAddr, endAddr, mbtbEntries);
        appendMatches(rSbb, line, asidHash, startAddr, endAddr, mbtbEntries);
        if (line == lastLine) {
            break;
        }
    }

    finalizeS3SideSupply(mbtbEntries, originalSize);
}

void
SkiaBtbPrefetcher::onFtqEnqueue(
    ThreadID tid, FetchTargetId ftqId, Addr, uint16_t,
    const FullBTBPrediction &finalPred, bool, bool chosenFromSideBuffer)
{
    if (!chosenFromSideBuffer) {
        return;
    }
    const auto branch = finalPred.getTakenEntry();
    if (!branch.valid) {
        return;
    }
    auto &table = branch.branch.isReturn ? rSbb : uSbb;
    const SbbEntry *way = find(table, branch.branch.pc, finalPred.asidHash);
    if (way) {
        selectedBranches.insert_or_assign(
            {tid, ftqId}, SelectedBranch{branch.branch.pc, way->generation});
    }
}

void
SkiaBtbPrefetcher::onCommitBlock(
    ThreadID tid, FetchTargetId ftqId, Addr, uint8_t asidHash,
    const std::vector<BranchOutcome> &branches)
{
    const auto selected = selectedBranches.extract({tid, ftqId});
    if (selected.empty()) {
        return;
    }
    for (const BranchOutcome &br : branches) {
        if (!br.taken || br.branch.isCond || br.mispredicted ||
            br.nativeMbtbHit || !br.sideBufferSelected ||
            (!br.branch.isReturn &&
             (!br.branch.isDirect || br.branch.isIndirect))) {
            continue;
        }

        auto &table = br.branch.isReturn ? rSbb : uSbb;
        SbbEntry *way = find(table, br.branch.pc, asidHash);
        if (way &&
            (br.branch.isReturn ||
             way->entry.branch.target == br.branch.target) &&
            selected.mapped().pc == br.branch.pc &&
            selected.mapped().generation == way->generation) {
            way->retired = true;
        }
    }
}

void
SkiaBtbPrefetcher::onSquash(ThreadID tid, FetchTargetId squashFtqId, Addr)
{
    const auto begin = selectedBranches.upper_bound({tid, squashFtqId});
    const auto end = selectedBranches.upper_bound({tid, MaxAddr});
    selectedBranches.erase(begin, end);
}

void
SkiaBtbPrefetcher::onInvalidateFalseBranch(
    ThreadID, uint8_t asidHash, Addr falseBranchPC)
{
    for (Sbb *table : {&uSbb, &rSbb}) {
        if (SbbEntry *way = find(*table, falseBranchPC, asidHash)) {
            *way = {};
            ++stats.falseBranchesInvalidated;
        }
    }
}

void
SkiaBtbPrefetcher::onCodeSyncBarrier(ThreadID, uint16_t fullAsid, uint32_t)
{
    for (Sbb *table : {&uSbb, &rSbb}) {
        for (auto &set : *table) {
            for (SbbEntry &way : set) {
                if (way.entry.valid && way.fullAsid == fullAsid) {
                    way = {};
                }
            }
        }
    }
}

size_t
SkiaBtbPrefetcher::setIndex(const Sbb &table, Addr pc)
{
    return (pc / lineSize) % table.size();
}

uint16_t
SkiaBtbPrefetcher::tag(const Sbb &table, Addr pc, uint8_t asidHash) const
{
    return injectAsidHashIntoTag(
        (pc / lineSize) / table.size(), tagBits, asidHash);
}

SkiaBtbPrefetcher::SbbEntry *
SkiaBtbPrefetcher::find(Sbb &table, Addr pc, uint8_t asidHash) const
{
    const auto queryTag = tag(table, pc, asidHash);
    for (SbbEntry &way : table[setIndex(table, pc)]) {
        if (way.entry.valid && way.entry.tag == queryTag &&
            (cfg.strictTagMatch ? way.lineOffset == (pc & ~lineMask) :
                                      way.entry.branch.pc == pc)) {
            return &way;
        }
    }
    return nullptr;
}

void
SkiaBtbPrefetcher::appendMatches(
    Sbb &table, Addr line, uint8_t asidHash, Addr start, Addr end,
    std::vector<BTBEntry> &entries)
{
    const auto queryTag = tag(table, line, asidHash);
    for (SbbEntry &way : table[setIndex(table, line)]) {
        if (!way.entry.valid || way.entry.tag != queryTag) {
            continue;
        }
        if (!cfg.strictTagMatch &&
            (way.entry.branch.pc & lineMask) != line) {
            continue;
        }

        const Addr pc = line + way.lineOffset;
        if (pc == 0 || pc < start || pc >= end ||
            containsValidBranchPC(entries, pc)) {
            continue;
        }
        way.lruTick = ++lruClock;
        BTBEntry entry = way.entry;
        entry.branch.pc = pc;
        entries.push_back(entry);
    }
}

void
SkiaBtbPrefetcher::insert(
    Sbb &table, uint8_t asidHash, uint16_t fullAsid, const BranchInfo &br)
{
    SbbEntry *way = find(table, br.pc, asidHash);
    const Addr target = br.isReturn ? 0 : br.target;
    if (way && way->fullAsid == fullAsid &&
        way->entry.branch.target == target &&
        way->entry.branch.size == br.size &&
        way->entry.branch.isCall == br.isCall) {
        way->lruTick = ++lruClock;
        return;
    }

    if (!way) {
        auto &set = table[setIndex(table, br.pc)];
        // Prefer an invalid way, then the LRU cold way, then the LRU
        // retired way. A duplicate with changed payload reuses its way.
        way = &*std::min_element(set.begin(), set.end(),
            [](const SbbEntry &lhs, const SbbEntry &rhs) {
                return std::tie(lhs.entry.valid, lhs.retired, lhs.lruTick) <
                       std::tie(rhs.entry.valid, rhs.retired, rhs.lruTick);
            });
        stats.sideBufferEvicts += way->entry.valid;
        ++stats.sideBufferInserts;
    }

    BTBEntry entry(br);
    entry.branch.target = target;
    entry.branch.isDirect = !br.isReturn;
    entry.branch.isIndirect = br.isReturn;
    entry.tag = tag(table, br.pc, asidHash);
    const uint64_t generation = ++lruClock;
    *way = {entry, static_cast<uint8_t>(br.pc & ~lineMask), fullAsid,
            false, generation, generation};
}

#ifdef UNIT_TEST
} // namespace test
#endif
} // namespace gem5::branch_prediction::btb_pred
