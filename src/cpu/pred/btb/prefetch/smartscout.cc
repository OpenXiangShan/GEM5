/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "cpu/pred/btb/prefetch/smartscout.hh"

namespace gem5::branch_prediction::btb_pred
{
#ifdef UNIT_TEST
namespace test
{
#endif

#ifdef UNIT_TEST
SmartScoutBtbPrefetcher::SmartScoutBtbPrefetcher(
    const Config &config, unsigned width, bool sync)
    : SmartScoutBtbPrefetcher({{width}, sync}, config)
{}
#else
SmartScoutBtbPrefetcher::SmartScoutBtbPrefetcher(
    const SmartScoutBtbPrefetcherParams &p)
    : SmartScoutBtbPrefetcher(p, Config{
          p.enable_filter, p.enable_ftq_rescue, p.predecode_cycles,
          p.dc_filter_entries, p.bloom_hashes, p.bloom_reset_commits,
          p.udb_sets, p.udb_ways, p.rib_sets, p.rib_ways
      })
{}
#endif

SmartScoutBtbPrefetcher::SmartScoutBtbPrefetcher(
    const Params &p, const Config &config)
    : BaseSpatialBtbPrefetcher(p), cfg(config),
      bloomBits(uint64_t(cfg.dcFilterEntries) * 2),
      bloomHashes(std::max(1u, cfg.bloomHashes)),
      bloom((bloomBits + 7) / 8, 0),
      udb(std::max(1u, cfg.udbSets),
              std::vector<UdbEntry>(std::max(1u, cfg.udbWays))),
      rib(std::max(1u, cfg.ribSets),
              std::vector<RibEntry>(std::max(1u, cfg.ribWays)))
{}

uint64_t
SmartScoutBtbPrefetcher::computeStorageBytes() const
{
    // Nominal paper budgets: 9 B per UDB entry and 3 B per RIB entry.
    const uint64_t udbBytes = uint64_t(udb.size()) * udb.front().size() * 9;
    const uint64_t ribBytes = uint64_t(rib.size()) * rib.front().size() * 3;
    const uint64_t rescueBytes = cfg.enableFtqRescue ? 64 : 0;
    return bloom.size() + udbBytes + ribBytes + rescueBytes;
}

void
SmartScoutBtbPrefetcher::onLineAvailable(const BtbLineAvailableEvent &ev)
{
    if (!host || (!ev.isFdip && !ev.isDemand)) {
        return;
    }
    if (cfg.predecodeCycles == 0) {
        processPredecodedLine(ev);
        return;
    }

    const bool pending = std::any_of(
        pendingDecodes.begin(), pendingDecodes.end(),
        [&ev](const PendingPredecode &item) {
            const auto &queued = item.ev;
            return queued.tid == ev.tid && queued.fullAsid == ev.fullAsid
                && queued.codeEpoch == ev.codeEpoch
                && queued.lineVaddr == ev.lineVaddr
                && queued.linePaddr == ev.linePaddr
                && queued.isSecure == ev.isSecure
                && queued.hasFtqContext == ev.hasFtqContext
                && (!ev.hasFtqContext || queued.ftqId == ev.ftqId)
                && queued.nextLineResidentInL1I == ev.nextLineResidentInL1I;
        });
    if (pending) {
        return;
    }
    if (pendingDecodes.size() >= MaxPendingDecodes) {
        pendingDecodes.pop_front();
    }
    const uint64_t now = static_cast<uint64_t>(curCycle());
    pendingDecodes.push_back({ev, now + cfg.predecodeCycles});
}

void
SmartScoutBtbPrefetcher::tick(ThreadID tid)
{
    const uint64_t now = static_cast<uint64_t>(curCycle());
    for (;;) {
        const auto it = std::find_if(
            pendingDecodes.begin(), pendingDecodes.end(),
            [tid, now](const PendingPredecode &item) {
                return item.ev.tid == tid && item.readyCycle <= now;
            });
        if (it == pendingDecodes.end()) {
            return;
        }
        // Keep other ready events in the queue so a rescue can squash them.
        const auto ev = it->ev;
        pendingDecodes.erase(it);
        processPredecodedLine(ev);
    }
}

void
SmartScoutBtbPrefetcher::onS3Lookup(
    ThreadID tid, Addr startAddr, uint8_t asidHash,
    std::vector<BTBEntry> &mbtbEntries)
{
    ++stats.lookupsS3;

    for (const BTBEntry &entry : mbtbEntries) {
        if (entry.valid) {
            invalidateSideEntries(entry.branch.pc, asidHash);
        }
    }

    const Addr endAddr = windowEnd(startAddr);
    if (endAddr <= startAddr) {
        return;
    }
    const size_t nativeCount = mbtbEntries.size();
    const Addr firstPC = std::max<Addr>(2, (startAddr + 1) & ~Addr(1));
    for (Addr pc = firstPC; pc < endAddr; pc += 2) {
        if (auto *way = findEntry(udb, pc, asidHash)) {
            way->lruTick = ++lruClock;
            BTBEntry entry;
            entry.valid = true;
            entry.branch.pc = pc;
            entry.tag = way->tag;
            entry.branch.target = way->target;
            entry.branch.isCond = way->isCond;
            entry.branch.isDirect = true;
            entry.branch.isCall = way->isCall;
            entry.branch.size = way->size;
            // TAGE uses the BTB counter when it has no provider.
            entry.ctr = way->isCond && !way->commitTaken ? -1 : 0;
            mbtbEntries.push_back(entry);
        } else if (auto *way = findEntry(rib, pc, asidHash)) {
            way->lruTick = ++lruClock;
            BTBEntry entry;
            entry.valid = true;
            entry.branch.pc = pc;
            entry.tag = way->tag;
            // The default target of zero leaves resolution to RAS/ITTAGE.
            entry.branch.isIndirect = true;
            entry.branch.isReturn = way->isReturn;
            entry.branch.isCall = way->isCall;
            entry.branch.size = way->size;
            mbtbEntries.push_back(entry);
        }
    }

    finalizeS3SideSupply(mbtbEntries, nativeCount);
}

void
SmartScoutBtbPrefetcher::onCommitBlock(
    ThreadID tid, FetchTargetId ftqId, Addr startPC, uint8_t asidHash,
    const std::vector<BranchOutcome> &branches)
{
    if (cfg.bloomResetCommits > 0) {
        if (blocksSinceBloomReset == cfg.bloomResetCommits) {
            std::fill(bloom.begin(), bloom.end(), 0);
            blocksSinceBloomReset = 0;
        }
        ++blocksSinceBloomReset;
    }

    for (const BranchOutcome &br : branches) {
        if (br.branch.isCond && (br.taken || br.tageTakenBias)) {
            bloomInsert(br.branch.pc, asidHash);
        }

        auto *direct = findEntry(udb, br.branch.pc, asidHash);
        if (!br.taken) {
            if (direct && br.branch.isCond && !direct->commitTaken) {
                direct->valid = false;
            }
            continue;
        }

        auto *indirect = findEntry(rib, br.branch.pc, asidHash);
        if (!direct && !indirect) {
            continue;
        }
        if (direct) {
            direct->commitTaken = true;
        }
        if (indirect) {
            indirect->commitTaken = true;
        }

        // The host's normal MBTB retirement precedes this hook.
        if (host &&
            containsValidBranchPC(host->lookupMbtbNoSideEffect(
                tid, asidHash, br.branch.pc & ~Addr(31)), br.branch.pc)) {
            invalidateSideEntries(br.branch.pc, asidHash);
        } else if (host) {
            BTBEntry promoted(br.branch);
            if (promoted.branch.size == 0) {
                promoted.branch.size = direct ? direct->size : indirect->size;
            }
            if (host->insertMbtbEntry(tid, asidHash, promoted, false)) {
                ++stats.promotionsToMbtb;
                invalidateSideEntries(br.branch.pc, asidHash);
            }
        }
    }
}

void
SmartScoutBtbPrefetcher::onSquash(
    ThreadID tid, FetchTargetId squashFtqId, Addr redirectPC)
{
    purgeYoungerDecodes(tid, squashFtqId);
}

void
SmartScoutBtbPrefetcher::onInvalidateFalseBranch(
    ThreadID tid, uint8_t asidHash, Addr falseBranchPC)
{
    stats.falseBranchesInvalidated +=
        invalidateSideEntries(falseBranchPC, asidHash);
    const Addr lineBase = falseBranchPC & BtbPredecoder::kLineMask;
    pendingDecodes.erase(
        std::remove_if(pendingDecodes.begin(), pendingDecodes.end(),
            [=](const PendingPredecode &item) {
                return item.ev.tid == tid && item.ev.asidHash == asidHash &&
                       (item.ev.lineVaddr & BtbPredecoder::kLineMask) ==
                           lineBase;
            }),
        pendingDecodes.end());
}

void
SmartScoutBtbPrefetcher::onCodeSyncBarrier(
    ThreadID, uint16_t, uint32_t)
{
    pendingDecodes.clear();
    for (auto &set : udb) {
        for (auto &entry : set) {
            entry.valid = false;
        }
    }
    for (auto &set : rib) {
        for (auto &entry : set) {
            entry.valid = false;
        }
    }
}

void
SmartScoutBtbPrefetcher::purgeYoungerDecodes(ThreadID tid, FetchTargetId ftqId)
{
    pendingDecodes.erase(
        std::remove_if(pendingDecodes.begin(), pendingDecodes.end(),
            [=](const PendingPredecode &item) {
                return item.ev.tid == tid && item.ev.hasFtqContext &&
                       item.ev.ftqId > ftqId;
            }),
        pendingDecodes.end());
}

uint64_t
SmartScoutBtbPrefetcher::bloomIndex(
    Addr pc, uint8_t asidHash, unsigned hash) const
{
    // Distinct salts followed by the SplitMix64 finalizer.
    uint64_t value = pc ^ (uint64_t(asidHash) << 56);
    value += (uint64_t(hash) + 1) * 0x9e3779b97f4a7c15ULL;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
    return (value ^ (value >> 31)) % bloomBits;
}

void
SmartScoutBtbPrefetcher::bloomInsert(Addr pc, uint8_t asidHash)
{
    if (bloom.empty()) {
        return;
    }
    for (unsigned hash = 0; hash < bloomHashes; ++hash) {
        const uint64_t bit = bloomIndex(pc, asidHash, hash);
        bloom[bit / 8] |= 1u << (bit % 8);
    }
}

bool
SmartScoutBtbPrefetcher::bloomContains(Addr pc, uint8_t asidHash) const
{
    if (bloom.empty()) {
        return false;
    }
    for (unsigned hash = 0; hash < bloomHashes; ++hash) {
        const uint64_t bit = bloomIndex(pc, asidHash, hash);
        if (!(bloom[bit / 8] & (1u << (bit % 8)))) {
            return false;
        }
    }
    return true;
}

uint8_t
SmartScoutBtbPrefetcher::lineOffset(Addr pc)
{
    return pc & (BtbPredecoder::kLineSize - 1);
}

uint16_t
SmartScoutBtbPrefetcher::sideTag(Addr pc, size_t sets, uint8_t asidHash)
{
    return injectAsidHashIntoTag((pc >> 1) / sets, SideTagBits, asidHash);
}

template <typename Entry>
Entry *
SmartScoutBtbPrefetcher::findEntry(
    SideTable<Entry> &table, Addr pc, uint8_t asidHash)
{
    auto &set = table[(pc >> 1) % table.size()];
    const auto tag = sideTag(pc, table.size(), asidHash);
    const auto offset = lineOffset(pc);
    const auto it = std::find_if(
        set.begin(), set.end(), [tag, offset](const Entry &way) {
            return way.valid && way.tag == tag && way.lineOffset == offset;
        });
    return it == set.end() ? nullptr : &*it;
}

template <typename Entry>
Entry &
SmartScoutBtbPrefetcher::prepareEntry(
    SideTable<Entry> &table, const BranchInfo &br, uint8_t asidHash)
{
    auto *entry = findEntry(table, br.pc, asidHash);
    if (!entry) {
        auto &set = table[(br.pc >> 1) % table.size()];
        const auto victim = std::min_element(
            set.begin(), set.end(), [](const Entry &a, const Entry &b) {
                if (a.valid != b.valid) {
                    return !a.valid;
                }
                if (a.commitTaken != b.commitTaken) {
                    return !a.commitTaken;
                }
                return a.lruTick < b.lruTick;
            });
        entry = &*victim;
        if (entry->valid) {
            ++stats.sideBufferEvicts;
        }
        *entry = Entry{};
        entry->valid = true;
        entry->tag = sideTag(br.pc, table.size(), asidHash);
        entry->lineOffset = lineOffset(br.pc);
        ++stats.sideBufferInserts;
    }
    entry->size = br.size;
    entry->isCall = br.isCall;
    entry->lruTick = ++lruClock;
    return *entry;
}

unsigned
SmartScoutBtbPrefetcher::invalidateSideEntries(Addr pc, uint8_t asidHash)
{
    unsigned count = 0;
    if (auto *entry = findEntry(udb, pc, asidHash)) {
        entry->valid = false;
        ++count;
    }
    if (auto *entry = findEntry(rib, pc, asidHash)) {
        entry->valid = false;
        ++count;
    }
    return count;
}

std::vector<BTBEntry>
SmartScoutBtbPrefetcher::queryMbtbForLine(
    const BtbLineAvailableEvent &ev, Addr lineBase) const
{
    std::vector<BTBEntry> entries;
    if (host) {
        const Addr last = lineBase + BtbPredecoder::kLineSize - 1;
        for (Addr pc = lineBase;;) {
            auto part =
                host->lookupMbtbNoSideEffect(ev.tid, ev.asidHash, pc);
            entries.insert(entries.end(), part.begin(), part.end());
            const Addr end = windowEnd(pc);
            if (end <= pc || end > last) {
                break;
            }
            pc = end;
        }
    }
    return entries;
}

bool
SmartScoutBtbPrefetcher::shouldAdmitConditional(
    const BtbLineAvailableEvent &ev, const BranchInfo &br, bool inFtqWindow,
    bool &predTaken) const
{
    const bool bloomHit = bloomContains(br.pc, ev.asidHash);
    if (cfg.enableFilter && !bloomHit) {
        return false;
    }

    predTaken = bloomHit;
    if (host &&
        (cfg.enableFilter ||
         (cfg.enableFtqRescue && inFtqWindow))) {
        BTBEntry probe(br);
        // Use the allow-list for the probe's base direction. The S3
        // entry independently uses the weak not-taken counter until commit.
        probe.ctr = bloomHit ? 0 : -1;
        const Addr start = inFtqWindow ? ev.entryStartPC : br.pc & ~Addr(31);
        bool tageTaken = false;
        if (host->queryTageDirection(ev.tid, ev.asidHash, start, probe,
                                  tageTaken)) {
            predTaken = tageTaken;
        }
    }
    return !cfg.enableFilter || predTaken;
}

void
SmartScoutBtbPrefetcher::processPredecodedLine(const BtbLineAvailableEvent &ev)
{
    const Addr lineBase = ev.lineVaddr & BtbPredecoder::kLineMask;
    const Addr linePaddr = ev.linePaddr & BtbPredecoder::kLineMask;
    const bool hasAnchor = ev.hasFtqContext &&
        (ev.entryStartPC & BtbPredecoder::kLineMask) == lineBase;

    auto line = ev;
    line.lineVaddr = lineBase;
    line.linePaddr = linePaddr;
    auto result = host->predecode({
        line, false, false, false, hasAnchor, ev.entryStartPC,
        ev.entryIsControlTarget
    });
    auto &decoded = result.branches;

    ++stats.linesScanned;
    stats.branchesDecoded += decoded.size();
    if (decoded.empty()) {
        return;
    }

    std::sort(decoded.begin(), decoded.end(),
              [](const BranchInfo &a, const BranchInfo &b) {
                  return a.pc < b.pc;
              });
    const auto mbtbEntries = queryMbtbForLine(ev, lineBase);
    const Addr windowLimit = ev.predEndPC > ev.entryStartPC ?
        ev.predEndPC : windowEnd(ev.entryStartPC);
    std::vector<BTBEntry> rescueCandidates;
    for (const BranchInfo &br : decoded) {
        if (br.size == 0 || (!br.isDirect && !br.isIndirect) ||
            (br.isDirect &&
             (br.target == 0 ||
              (br.isCond && br.target == br.pc + br.size)))) {
            ++stats.branchesFilteredOut;
            continue;
        }

        const bool alreadyInMbtb = containsValidBranchPC(mbtbEntries, br.pc);
        if (alreadyInMbtb) {
            invalidateSideEntries(br.pc, ev.asidHash);
        }

        const bool inFtqWindow = ev.hasFtqContext &&
            br.pc >= ev.entryStartPC && br.pc < windowLimit;
        bool predTaken = true;
        if (br.isCond &&
            !shouldAdmitConditional(ev, br, inFtqWindow, predTaken)) {
            ++stats.branchesFilteredOut;
            continue;
        }

        ++stats.branchesAdmitted;
        if (cfg.enableFtqRescue && inFtqWindow && predTaken &&
            (br.isReturn || br.target != 0) &&
            (!ev.predTaken || br.pc < ev.predBranchPC)) {
            rescueCandidates.emplace_back(br);
        }

        if (alreadyInMbtb) {
            ++stats.redundantArrivals;
        } else if (br.isIndirect) {
            prepareEntry(rib, br, ev.asidHash).isReturn = br.isReturn;
        } else {
            auto &entry = prepareEntry(udb, br, ev.asidHash);
            entry.target = br.target;
            entry.isCond = br.isCond;
        }
    }

    if (host) {
        for (const auto &candidate : rescueCandidates) {
            if (host->tryEarlyFtqRescue(ev.tid, ev.ftqId, candidate)) {
                ++stats.ftqEarlyRescues;
                purgeYoungerDecodes(ev.tid, ev.ftqId);
                break;
            }
        }
    }
}

#ifdef UNIT_TEST
} // namespace test
#endif
} // namespace gem5::branch_prediction::btb_pred
