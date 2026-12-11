/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "cpu/pred/btb/prefetch/ferret.hh"

namespace gem5::branch_prediction::btb_pred
{
#ifdef UNIT_TEST
namespace test
{
#endif

bool
FerretMarkovPrefetcher::targetsMbtb(const TransitionConfig &config)
{
    rejectInvalidConfig(config.targetLevel != "ubtb" &&
                        config.targetLevel != "mbtb",
                        "Invalid Markov target_level (expected ubtb or mbtb)");
    return config.targetLevel == "mbtb";
}

FerretMarkovPrefetcher::FerretMarkovPrefetcher(
    const Params &p, const CommonConfig &config, const PolicyConfig &policy)
    : BaseBtbPrefetcher(p), cfg(config), policy(policy),
      markovMode(std::holds_alternative<TransitionConfig>(policy)),
      legacyMbtb(markovMode && targetsMbtb(transitionConfig())),
      pb(cfg.pbEntries),
      l1Shadow(legacyMbtb ? 0 : cfg.l1ShadowEntries),
      altMap(markovMode ? 0 : KunminghuMbtbEntries),
      chains(markovMode ? 0 : chainConfig().entries),
      markovTable(markovMode ?
          uint64_t(transitionConfig().sets) * transitionConfig().ways : 0),
      legacyPayloads(legacyMbtb ?
          markovTable.size() * transitionConfig().successors : 0)
{
    for (auto &way : markovTable) {
        way.successors.resize(transitionConfig().successors);
    }
}

#ifndef UNIT_TEST
FerretBtbPrefetcher::FerretBtbPrefetcher(const FerretBtbPrefetcherParams &p)
    : FerretMarkovPrefetcher(p,
          {p.pb_entries, p.pfq_entries, p.sec_tag_bits, p.l1_shadow_entries,
           p.mbtb_latency_cycles},
          ChainConfig{p.chain_entries, p.max_chain_len})
{}

MarkovBtbPrefetcher::MarkovBtbPrefetcher(const MarkovBtbPrefetcherParams &p)
    : FerretMarkovPrefetcher(p,
          {p.pb_entries, p.pfq_entries, p.sec_tag_bits, p.l1_shadow_entries,
           p.mbtb_latency_cycles},
          TransitionConfig{p.sets, p.ways, p.successors, p.lookback,
                           p.target_level})
{}
#endif

uint64_t
FerretMarkovPrefetcher::computeStorageBytes() const
{
    const uint64_t pbBytes = uint64_t(cfg.pbEntries) * 9;
    if (markovMode) {
        // Section VI uses 16-bit tags and 64-bit PCs with 2-bit counts.
        const uint64_t successorBits = legacyMbtb ? 72 : 66;
        const uint64_t tableBits =
            uint64_t(transitionConfig().sets) * transitionConfig().ways *
            (16 + successorBits * transitionConfig().successors);
        const uint64_t queueBytes =
            legacyMbtb ? 0 : uint64_t(cfg.pfqEntries) * 6;
        return bytesForBits(tableBits) + pbBytes + queueBytes;
    }

    // Use the declared 52 B PFQ budget in Section VI (586 B total).
    // Its stated 48-bit PC plus 5-bit ID would instead give 53 B.
    const uint64_t tagBits =
        (128 + uint64_t(cfg.pbEntries)) * secondaryTagBits();
    return pbBytes + bytesForBits(uint64_t(cfg.pfqEntries) * 52) +
        bytesForBits(uint64_t(chainConfig().entries) * 6) +
        bytesForBits(tagBits);
}

uint64_t
FerretMarkovPrefetcher::computeAuxAdaptationBytes() const
{
    // In hardware on KMHV3, 2 direction-seen bits sit directly inside each
    // 8K mBTB entry (2,048 B), plus 32-entry L1 shadow tags if uBTB lacks
    // a dedicated prefetch tag port.
    const uint64_t altBits = altMap.size() * 2;
    const uint64_t shadowBits = l1Shadow.size() *
        (20 + 4 + (markovMode ? secondaryTagBits() : 0));
    return bytesForBits(altBits + shadowBits);
}

void
FerretMarkovPrefetcher::onS1Lookup(
    ThreadID tid, Addr startAddr, uint8_t asidHash, bool ubtbHit,
    std::vector<BTBEntry> &entries, bool &supplied)
{
    supplied = false;
    if (startAddr & 1) {
        return;
    }
    completeReadyReads(tid, nowCycle());
    if (legacyMbtb) {
        return;
    }
    ++stats.lookupsS1;

    const Block block{tid, asidHash, startAddr};
    if (ubtbHit) {
        if (!entries.empty() && entries.front().valid) {
            touchShadow(block, entries.front().branch.pc);
        } else {
            syncShadow(block);
        }
        return;
    }

    PbSlot *hit = nullptr;
    for (auto &slot : pb) {
        if (!matchesPb(slot, block)) {
            continue;
        }
        if (slot.request.block.pc == startAddr) {
            hit = &slot;
            break;
        }
        if (!hit || slot.entry.branch.pc < hit->entry.branch.pc) {
            hit = &slot;
        }
    }
    if (!hit) {
        return;
    }

    const auto entry = hit->entry;
    entries.assign(1, entry);
    supplied = true;
    ++stats.hitsS1;
    hit->lru = ++accessCounter;
    if (host) {
        host->insertUbtbEntry(tid, asidHash, startAddr, entry);
        touchShadow(block, entry.branch.pc);
        ++stats.promotionsToUbtb;
        hit->valid = false;
    }

    recentPbSupplies[tid] = {block, nowCycle()};
    if (markovMode) {
        triggerMarkov(block);
    } else {
        startChain(block, entry, true);
    }
}

void
FerretMarkovPrefetcher::onS3Lookup(
    ThreadID tid, Addr startAddr, uint8_t asidHash,
    std::vector<BTBEntry> &entries)
{
    // The current host passes native entries to this hook before merge.
    // Learn its component index when the attribution callback is absent.
    observedMbtbLookup = true;
    for (const auto &entry : entries) {
        if (entry.valid && entry.source >= 0) {
            nativeMbtbSource = entry.source;
            break;
        }
    }
    if (!legacyMbtb || (startAddr & 1)) {
        return;
    }

    ++stats.lookupsS3;
    const Block block{tid, asidHash, startAddr};
    const size_t initialSize = entries.size();
    for (auto &slot : pb) {
        if (!matchesPb(slot, block)) {
            continue;
        }
        if (containsValidBranchPC(entries, slot.entry.branch.pc)) {
            slot.valid = false;
            continue;
        }

        entries.push_back(slot.entry);
        if (host && host->insertMbtbEntry(tid, asidHash, slot.entry, false)) {
            ++stats.promotionsToMbtb;
            slot.valid = false;
        } else {
            slot.lru = ++accessCounter;
        }
    }
    finalizeS3SideSupply(entries, initialSize);
    triggerMarkov(block);
}

void
FerretMarkovPrefetcher::onS3PredictionFinalized(
    ThreadID tid, Addr startAddr, uint8_t asidHash,
    const FullBTBPrediction &pred, bool ubtbHitAtS1, bool)
{
    const Block block{tid, asidHash, startAddr};
    if (legacyMbtb) {
        return;
    }

    syncShadow(block);
    if (ubtbHitAtS1 || consumePbSupply(block)) {
        return;
    }

    const BranchPrediction *alternate = nullptr;
    for (const auto &entry : pred.btbEntries) {
        if (!entry.valid || !covers(block, entry.branch.pc)) {
            continue;
        }
        const Addr pc = entry.branch.pc;
        const bool taken = !entry.branch.isCond || entry.taken;
        if (isMbtbEntry(entry.source)) {
            if (markovMode) {
                triggerMarkov(block);
                return;
            }
            if (entry.branch.isCall ||
                (entry.branch.isCond && hasAlt(block, pc))) {
                if (taken) {
                    startChain(block, BTBEntry(entry.branch), true);
                    return;
                }
                if (!alternate) {
                    alternate = &entry;
                }
            }
        }
        if (taken) {
            break;
        }
    }
    if (alternate) {
        startChain(block, BTBEntry(alternate->branch), false);
    }
}

void
FerretMarkovPrefetcher::tick(ThreadID tid)
{
    const uint64_t now = nowCycle();
    completeReadyReads(tid, now);

    const bool mbtbBusy = host && host->wasMbtbBusyThisCycle();
    if (legacyMbtb || mbtbBusy || lastMbtbIssueCycle == now ||
        !host) {
        return;
    }
    for (auto it = pfq.begin(); it != pfq.end();) {
        const auto request = *it;
        if (request.block.tid != tid) {
            ++it;
            continue;
        }
        it = pfq.erase(it);
        auto *chain = findChain(request.chainId);
        if (request.chainId &&
            (!chain || chain->steps >= chainConfig().maxLen)) {
            continue;
        }
        if (isRedundant(request.block)) {
            ++stats.redundantArrivals;
            continue;
        }

        auto *slot = allocatePbSlot();
        if (!slot) {
            pfq.insert(it, request);
            return;
        }
        const auto &block = request.block;
        lastMbtbIssueCycle = now;
        ++stats.backingStoreReads;
        if (chain) {
            ++chain->steps;
            ++stats.chainSteps;
        }
        const auto hits =
            host->lookupMbtbNoSideEffect(tid, block.asid, block.pc);
        *slot = {request, selectBranch(block, hits),
                 now + cfg.mbtbLatencyCycles, ++accessCounter,
                 true, true};
        return;
    }
}

void
FerretMarkovPrefetcher::onFtqEnqueue(
    ThreadID tid, FetchTargetId ftqId, Addr, uint16_t fullAsid,
    const FullBTBPrediction &, bool, bool)
{
    if (markovMode) {
        commitHistory[tid].ftqAsids[ftqId] = fullAsid;
    }
}

void
FerretMarkovPrefetcher::onCommitBlock(
    ThreadID tid, FetchTargetId ftqId, Addr startPC, uint8_t asidHash,
    const std::vector<BranchOutcome> &branches)
{
    const Block block{tid, asidHash, startPC};
    syncShadow(block);
    if (markovMode) {
        commitMarkov(block, ftqId, branches);
        return;
    }
    for (const auto &br : branches) {
        if (!br.branch.isCond) {
            continue;
        }
        const Block key{tid, asidHash, br.branch.pc};
        auto &alt = altMap[altIndex(key)];
        if (!(alt.branch == key)) {
            alt = {key, 0};
        }
        alt.directions |= br.taken ? 2 : 1;
    }
}

void
FerretMarkovPrefetcher::onSquash(ThreadID tid, FetchTargetId squashFtqId, Addr)
{
    if (auto it = commitHistory.find(tid); it != commitHistory.end()) {
        auto &records = it->second.ftqAsids;
        for (auto rec = records.begin(); rec != records.end();) {
            if (rec->first > squashFtqId) {
                rec = records.erase(rec);
            } else {
                ++rec;
            }
        }
    }
    // The surviving FTQ target can still commit after a redirect.
    // Only commits advance the predecessor window.
}

void
FerretMarkovPrefetcher::onInvalidateFalseBranch(
    ThreadID tid, uint8_t asidHash, Addr falseBranchPC)
{
    const Block key{tid, asidHash, falseBranchPC};
    // PFQ requests carry only a block PC. Cancel windows that could
    // include the invalidated branch before the backing lookup starts.
    const auto fromFalseRoot = [&](uint64_t id) {
        const auto *chain = findChain(id);
        return chain && chain->root == key;
    };
    const auto removed = std::remove_if(pfq.begin(), pfq.end(),
        [&](const Request &req) {
            return fromFalseRoot(req.chainId) ||
                (sameContext(req.block, key) && covers(req.block, key.pc));
        });
    bool invalidated = removed != pfq.end();
    pfq.erase(removed, pfq.end());
    for (auto &slot : pb) {
        if (slot.valid && sameContext(slot.request.block, key) &&
            ((slot.entry.valid && slot.entry.branch.pc == key.pc) ||
             (slot.inflight && fromFalseRoot(slot.request.chainId)))) {
            slot.valid = false;
            invalidated = true;
        }
    }
    for (auto &chain : chains) {
        if (chain.id && chain.root == key) {
            chain.id = 0;
            invalidated = true;
        }
    }
    for (auto &tag : l1Shadow) {
        if (tag.valid && sameContext(tag.block, key) &&
            tag.branchPC == key.pc) {
            tag = {};
            invalidated = true;
        }
    }
    if (!markovMode) {
        auto &alt = altMap[altIndex(key)];
        if (alt.directions && alt.branch == key) {
            alt.directions = 0;
            invalidated = true;
        }
    }
    if (invalidated) {
        ++stats.falseBranchesInvalidated;
    }
}

uint64_t
FerretMarkovPrefetcher::bytesForBits(uint64_t bits)
{
    return (bits + 7) / 8;
}

uint64_t
FerretMarkovPrefetcher::nowCycle() const
{
    return static_cast<uint64_t>(curCycle());
}

bool
FerretMarkovPrefetcher::sameContext(const Block &a, const Block &b)
{
    return a.tid == b.tid && a.asid == b.asid;
}

bool
FerretMarkovPrefetcher::covers(const Block &block, Addr branchPC) const
{
    return branchPC >= block.pc && branchPC < windowEnd(block.pc);
}

bool
FerretMarkovPrefetcher::isMbtbEntry(int source) const
{
    if (host && host->mbtbPortState().source >= 0) {
        return host->isMbtbSource(source);
    }
    if (nativeMbtbSource) {
        return source == *nativeMbtbSource;
    }
    // Standalone mocks may call finalized without the native lookup hook.
    return !observedMbtbLookup || source <= 0;
}

bool
FerretMarkovPrefetcher::consumePbSupply(const Block &block)
{
    const auto it = recentPbSupplies.find(block.tid);
    if (it == recentPbSupplies.end() || !(it->second.first == block) ||
        nowCycle() - it->second.second > 8) {
        return false;
    }
    recentPbSupplies.erase(it);
    return true;
}

Addr
FerretMarkovPrefetcher::fallThrough(const BTBEntry &entry)
{
    return entry.branch.pc + (entry.branch.size ? entry.branch.size : 4);
}

std::size_t
FerretMarkovPrefetcher::altIndex(const Block &branch) const
{
    // A bounded shadow of the L2 Alt metadata, trained by commit.
    const Addr pc = branch.pc >> 1;
    return (pc ^ (pc >> 13) ^ (Addr(branch.asid) << 5) ^ branch.tid) %
        altMap.size();
}

bool
FerretMarkovPrefetcher::hasAlt(const Block &block, Addr pc) const
{
    const Block key{block.tid, block.asid, pc};
    const auto &alt = altMap[altIndex(key)];
    return alt.directions == 3 && alt.branch == key;
}

unsigned
FerretMarkovPrefetcher::secondaryTagBits() const
{
    return cfg.secTagBits > 0 && cfg.secTagBits <= 16 ?
        cfg.secTagBits : 12;
}

uint16_t
FerretMarkovPrefetcher::secondaryTag(const Block &block) const
{
    const auto bits = secondaryTagBits();
    const Addr pc = block.pc >> 1;
    return (pc ^ (pc >> bits)) & ((1U << bits) - 1);
}

void
FerretMarkovPrefetcher::touchShadow(const Block &block, Addr branchPC)
{
    if (l1Shadow.empty()) {
        return;
    }
    auto it = std::find_if(l1Shadow.begin(), l1Shadow.end(),
        [&block](const ShadowTag &tag) {
            return tag.valid && tag.block == block;
        });
    if (it == l1Shadow.end()) {
        it = std::min_element(l1Shadow.begin(), l1Shadow.end(),
            [](const ShadowTag &a, const ShadowTag &b) {
                return a.lru < b.lru;
            });
    }
    *it = {block, branchPC, ++accessCounter, true};
}

void
FerretMarkovPrefetcher::syncShadow(const Block &block)
{
    if (host && !l1Shadow.empty()) {
        const auto entry =
            host->lookupUbtbNoSideEffect(block.tid, block.asid, block.pc);
        if (entry && entry->valid) {
            touchShadow(block, entry->branch.pc);
        }
    }
}

bool
FerretMarkovPrefetcher::isRedundant(const Block &block)
{
    if (std::any_of(pb.begin(), pb.end(), [&](const PbSlot &slot) {
        const auto &cached = slot.request.block;
        return slot.valid && sameContext(cached, block) &&
            (markovMode ? cached.pc == block.pc :
             secondaryTag(cached) == secondaryTag(block));
    })) {
        return true;
    }
    if (host) {
        const auto entry =
            host->lookupUbtbNoSideEffect(block.tid, block.asid, block.pc);
        if (entry && entry->valid) {
            touchShadow(block, entry->branch.pc);
        }
        if (entry) {
            return entry->valid;
        }
    }
    return std::any_of(l1Shadow.begin(), l1Shadow.end(),
        [&](const ShadowTag &tag) {
            return tag.valid && sameContext(tag.block, block) &&
                secondaryTag(tag.block) == secondaryTag(block);
        });
}

void
FerretMarkovPrefetcher::completeReadyReads(ThreadID tid, uint64_t now)
{
    // Data is sampled at issue. A demand access on the response cycle
    // only prevents a new request from acquiring the port.
    for (auto &slot : pb) {
        if (!slot.valid || !slot.inflight || slot.request.block.tid != tid ||
            now < slot.readyCycle) {
            continue;
        }
        slot.inflight = false;
        slot.valid = slot.entry.valid;
        if (slot.valid) {
            slot.lru = ++accessCounter;
            ++stats.sideBufferInserts;
            extendChain(slot.request, slot.entry);
        }
    }
}

bool
FerretMarkovPrefetcher::matchesPb(const PbSlot &slot, const Block &block) const
{
    return slot.valid && !slot.inflight &&
        sameContext(slot.request.block, block) &&
        covers(block, slot.entry.branch.pc) &&
        (legacyMbtb ?
            windowEnd(slot.request.block.pc) == windowEnd(block.pc) :
            slot.request.block.pc == block.pc);
}

FerretMarkovPrefetcher::PbSlot *
FerretMarkovPrefetcher::allocatePbSlot()
{
    PbSlot *victim = nullptr;
    for (auto &slot : pb) {
        if (!slot.valid) {
            return &slot;
        }
        if (!slot.inflight && (!victim || slot.lru < victim->lru)) {
            victim = &slot;
        }
    }
    if (victim) {
        ++stats.sideBufferEvicts;
    }
    return victim;
}

BTBEntry
FerretMarkovPrefetcher::selectBranch(
    const Block &block, const std::vector<BTBEntry> &entries) const
{
    BTBEntry alternate;
    for (const auto &entry : entries) {
        if (!entry.valid || !covers(block, entry.branch.pc)) {
            continue;
        }
        if (entry.branch.isReturn ||
            (!entry.branch.isCond && entry.branch.target)) {
            return entry;
        }
        if (!entry.branch.isCond || !entry.branch.target) {
            continue;
        }
        bool taken = entry.ctr >= 0;
        bool tageTaken = taken;
        if (host &&
            host->queryTageDirection(block.tid, block.asid, block.pc,
                                  entry, tageTaken)) {
            taken = tageTaken;
        }
        if (taken) {
            return entry;
        }
        if (!alternate.valid &&
            (markovMode || hasAlt(block, entry.branch.pc))) {
            alternate = entry;
        }
    }
    return alternate;
}

bool
FerretMarkovPrefetcher::enqueue(
    const Block &block, uint64_t chainId, bool initial)
{
    if (!block.pc || (block.pc & 1) || !cfg.pfqEntries ||
        pb.empty()) {
        return false;
    }
    if (std::any_of(pfq.begin(), pfq.end(), [&](const Request &req) {
        return req.block == block &&
            (!req.chainId || findChain(req.chainId));
    })) {
        return false;
    }
    if (pfq.size() == cfg.pfqEntries) {
        if (!initial) {
            return false;
        }
        pfq.pop_front();
    }
    pfq.push_back({block, chainId});
    return true;
}

FerretMarkovPrefetcher::Chain &
FerretMarkovPrefetcher::chainSlot(uint64_t id)
{
    return chains[(id - 1) % chains.size()];
}

FerretMarkovPrefetcher::Chain *
FerretMarkovPrefetcher::findChain(uint64_t id)
{
    if (!id) {
        return nullptr;
    }
    auto &chain = chainSlot(id);
    return chain.id == id ? &chain : nullptr;
}

void
FerretMarkovPrefetcher::startChain(
    const Block &block, const BTBEntry &entry, bool taken)
{
    if (chains.empty() || !chainConfig().maxLen) {
        return;
    }
    Block next = block;
    if (entry.branch.isCond && hasAlt(block, entry.branch.pc)) {
        next.pc = taken ? fallThrough(entry) : entry.branch.target;
    } else if (entry.branch.isCall) {
        next.pc = fallThrough(entry);
    } else {
        return;
    }
    if (enqueue(next, nextChainId, true)) {
        const auto id = nextChainId++;
        chainSlot(id) = {{block.tid, block.asid, entry.branch.pc}, id, 0};
        ++stats.chainInits;
    }
}

void
FerretMarkovPrefetcher::extendChain(
    const Request &request, const BTBEntry &entry)
{
    const auto *chain = findChain(request.chainId);
    if (!chain || chain->steps >= chainConfig().maxLen ||
        entry.branch.isReturn) {
        return;
    }
    const auto &block = request.block;
    const bool alternate =
        entry.branch.isCond && hasAlt(block, entry.branch.pc);
    // A unidirectional conditional reaches PB only if taken was predicted.
    if (entry.branch.target) {
        enqueue({block.tid, block.asid, entry.branch.target}, chain->id);
    }
    if (alternate) {
        enqueue({block.tid, block.asid, fallThrough(entry)}, chain->id);
    }
}

FerretMarkovPrefetcher::MarkovWay *
FerretMarkovPrefetcher::markovWay(const Block &block, bool allocate)
{
    if (markovTable.empty() || !transitionConfig().successors) {
        return nullptr;
    }
    const Addr pc = block.pc >> 1;
    const auto set = (pc + expandAsidHash(block.asid, 12)) %
        transitionConfig().sets;
    const uint16_t tag = pc / transitionConfig().sets;
    auto begin = markovTable.begin() + set * transitionConfig().ways;
    auto end = begin + transitionConfig().ways;
    for (auto it = begin; it != end; ++it) {
        auto &way = *it;
        if (way.valid && way.tid == block.tid && way.asid == block.asid &&
            way.tag == tag) {
            way.lru = ++accessCounter;
            return &way;
        }
    }
    if (!allocate) {
        return nullptr;
    }
    auto &victim = *std::min_element(begin, end,
        [](const MarkovWay &a, const MarkovWay &b) {
            return a.lru < b.lru;
        });
    victim.valid = true;
    victim.tid = block.tid;
    victim.asid = block.asid;
    victim.tag = tag;
    victim.lru = ++accessCounter;
    std::fill(victim.successors.begin(), victim.successors.end(),
              MarkovSuccessor{});
    return &victim;
}

void
FerretMarkovPrefetcher::trainMarkov(
    const Block &predecessor, Addr successor, const BranchOutcome &branch)
{
    auto *way = markovWay(predecessor, true);
    if (!way) {
        return;
    }
    ++stats.backingStoreWrites;
    auto &successors = way->successors;
    auto pos = std::find_if(successors.begin(), successors.end(),
        [successor](const MarkovSuccessor &entry) {
            return entry.frequency && entry.blockPC == successor;
        });
    if (pos != successors.end()) {
        pos->frequency = std::min<int>(3, pos->frequency + 1);
    } else {
        pos = std::min_element(successors.begin(), successors.end(),
            [](const MarkovSuccessor &a, const MarkovSuccessor &b) {
                return a.frequency < b.frequency;
            });
        if (pos->frequency > 1) {
            --pos->frequency;
            return;
        }
        *pos = {successor, 1};
    }
    if (legacyMbtb) {
        legacyPayload(*way, pos - successors.begin()) =
            BTBEntry(branch.branch);
    }
}

void
FerretMarkovPrefetcher::commitMarkov(
    const Block &block, FetchTargetId ftqId,
    const std::vector<BranchOutcome> &branches)
{
    auto &history = commitHistory[block.tid];
    std::optional<uint16_t> fullAsid;
    if (auto it = history.ftqAsids.find(ftqId);
        it != history.ftqAsids.end()) {
        fullAsid = it->second;
        history.ftqAsids.erase(it);
    } else if (host) {
        fullAsid = host->getThreadFullAsid(block.tid);
    }
    if (history.asid != block.asid ||
        (fullAsid && history.fullAsid && fullAsid != history.fullAsid)) {
        history.predecessors.clear();
    }
    history.asid = block.asid;
    history.fullAsid = fullAsid;

    auto &predecessors = history.predecessors;
    const auto distance = std::max(1u, transitionConfig().lookback);
    if (predecessors.size() == distance ||
        (legacyMbtb && !predecessors.empty())) {
        // The two L2 training descriptions in Section VI disagree.
        // Use architectural taken-block transitions for the L1 baseline.
        const auto taken = std::find_if(branches.begin(), branches.end(),
            [](const BranchOutcome &br) {
                return br.taken && (br.branch.target || br.branch.isReturn);
            });
        if (taken != branches.end()) {
            const Block from{block.tid, block.asid, predecessors.front()};
            trainMarkov(from, legacyMbtb ? taken->branch.pc : block.pc,
                        *taken);
        }
    }
    if (predecessors.size() == distance) {
        predecessors.pop_front();
    }
    predecessors.push_back(block.pc);
}

void
FerretMarkovPrefetcher::triggerMarkov(const Block &block)
{
    if (block.pc & 1) {
        return;
    }
    auto *way = markovWay(block, false);
    if (!way) {
        return;
    }
    // Emit highest confidence first so PFQ pressure preserves it.
    for (unsigned frequency = 3; frequency > 0; --frequency) {
        for (std::size_t i = 0; i < way->successors.size(); ++i) {
            const auto &succ = way->successors[i];
            if (succ.frequency != frequency) {
                continue;
            }
            if (legacyMbtb) {
                insertLegacy(block, legacyPayload(*way, i));
            } else {
                enqueue({block.tid, block.asid, succ.blockPC}, 0);
            }
        }
    }
}

BTBEntry &
FerretMarkovPrefetcher::legacyPayload(
    const MarkovWay &way, std::size_t successor)
{
    const auto wayIndex = &way - markovTable.data();
    const auto offset = wayIndex * transitionConfig().successors;
    return legacyPayloads[offset + successor];
}

void
FerretMarkovPrefetcher::insertLegacy(
    const Block &trigger, const BTBEntry &entry)
{
    const Block block{trigger.tid, trigger.asid, entry.branch.pc};
    if (host) {
        const auto entries =
            host->lookupMbtbNoSideEffect(block.tid, block.asid, block.pc);
        if (containsValidBranchPC(entries, entry.branch.pc)) {
            ++stats.redundantArrivals;
            return;
        }
    }
    for (auto &slot : pb) {
        if (slot.valid && slot.request.block == block) {
            slot.entry = entry;
            slot.lru = ++accessCounter;
            return;
        }
    }
    if (auto *slot = allocatePbSlot()) {
        *slot = {{block, 0}, entry, nowCycle(), ++accessCounter,
                 true, false};
        ++stats.sideBufferInserts;
    }
}

#ifdef UNIT_TEST
} // namespace test
#endif
} // namespace gem5::branch_prediction::btb_pred
