/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "cpu/pred/btb/prefetch/divconq.hh"

namespace gem5::branch_prediction::btb_pred
{
#ifdef UNIT_TEST
namespace test
{
#endif

namespace
{

constexpr Addr LineSize = 64;
constexpr Addr LineMask = ~(LineSize - 1);
constexpr Addr HalfLineMask = ~Addr(31);
constexpr size_t PbBranches = 4;
constexpr size_t CandidateSlots = 32;
constexpr size_t PendingDisSlots = 16;
constexpr unsigned IssuesPerCycle = 2;
constexpr unsigned QueuePopsPerCycle = 16;
constexpr uint8_t SeqTag = 3;
constexpr uint8_t DisTag = 4;

template <class Container, class Predicate>
bool
eraseIf(Container &entries, Predicate predicate)
{
    const auto it = std::remove_if(entries.begin(), entries.end(), predicate);
    const bool removed = it != entries.end();
    entries.erase(it, entries.end());
    return removed;
}

} // anonymous namespace

#ifdef UNIT_TEST
DivConqBtbPrefetcher::DivConqBtbPrefetcher(
    const Config &config, unsigned width, bool sync)
    : DivConqBtbPrefetcher({{width}, sync}, config)
{}
#else
DivConqBtbPrefetcher::DivConqBtbPrefetcher(const DivConqBtbPrefetcherParams &p)
    : DivConqBtbPrefetcher(p, Config{
          p.seq_entries, p.dis_entries, p.btb_pb_sets, p.btb_pb_ways,
          p.max_depth, p.rlu_entries, p.l1i_lines
      })
{}
#endif

DivConqBtbPrefetcher::DivConqBtbPrefetcher(
    const Params &p, const Config &config)
    : BaseSpatialBtbPrefetcher(p), cfg(config),
      seqTable(std::max(1u, cfg.seqEntries), true),
      disTable(std::max(1u, cfg.disEntries)),
      btbPb(std::max(1u, cfg.btbPbSets),
                std::vector<BtbPbEntry>(std::max(1u, cfg.btbPbWays))),
      threadStates(4)
{}

uint64_t
DivConqBtbPrefetcher::computeStorageBytes() const
{
    // Ansari et al., Table II and Section VI.D. The RVC halfword
    // offset expands DisTable's paper payload from 8 to 9 bits.
    const uint64_t seqBytes = (seqTable.size() + 7) / 8;
    const uint64_t disBytes = (disTable.size() * 9 + 7) / 8;
    const uint64_t pbBytes = btbPb.size() * btbPb.front().size() * 32;
    const uint64_t l1iBytes = (uint64_t(cfg.l1ILines) * 5 + 7) / 8;
    // The paper reports the three queues and eight-entry RLU together
    // at about 0.3 KiB. This budget excludes simulator bookkeeping.
    return seqBytes + disBytes + pbBytes + l1iBytes + 307;
}

void
DivConqBtbPrefetcher::tick(ThreadID tid)
{
    if (tid < 0 || !host) {
        return;
    }
    auto &ts = threadState(tid);
    const auto context = currentContext(tid, ts.lastAsidHash);
    unsigned issued = 0;
    unsigned popped = 0;
    while (!ts.candidates.empty() && issued < IssuesPerCycle &&
           popped < QueuePopsPerCycle) {
        const Candidate cand = ts.candidates.front();
        ts.candidates.pop_front();
        ++popped;
        const auto *cached = findRlu(context, cand.line);
        if (!(cand.context == context) ||
            (cached && cached->fullyPredecoded) ||
            findRequest(ts, context, cand.line) != ts.inflight.end()) {
            continue;
        }

        // Reserve before calling Fetch, which can complete synchronously.
        if (ts.inflight.size() == CandidateSlots) {
            ts.inflight.pop_front();
        }
        ts.inflight.push_back({cand, cand.tag, std::nullopt});
        ++stats.instPrefetchRequests;
        ++issued;
        const auto id = host->issueInstPrefetch({
            tid, cand.line, cand.anchor, 0, cand.tag, cand.depth, false
        });
        auto request = findRequest(ts, context, cand.line);
        if (!id) {
            if (request != ts.inflight.end() && !request->requestId) {
                ts.inflight.erase(request);
            }
            continue;
        }
        if (request != ts.inflight.end() && !request->requestId) {
            request->requestId = id;
        }
        ++stats.instPrefetchAccepted;
        if (cand.depth == 1) {
            ++stats.chainInits;
        } else {
            ++stats.chainSteps;
        }
    }
}

void
DivConqBtbPrefetcher::onS3Lookup(
    ThreadID tid, Addr startAddr, uint8_t asidHash,
    std::vector<BTBEntry> &mbtbEntries)
{
    ++stats.lookupsS3;
    if (tid < 0) {
        return;
    }
    threadState(tid).lastAsidHash = asidHash;
    const auto context = currentContext(tid, asidHash);
    const Addr endAddr = windowEnd(startAddr);
    if (endAddr <= startAddr) {
        return;
    }

    const size_t initialSize = mbtbEntries.size();
    for (Addr line = startAddr & LineMask;; line += LineSize) {
        if (auto *hit = findPb(context, line)) {
            hit->stamp = ++pbClock;
            for (const auto &entry : hit->branches) {
                if (entry.branch.pc < startAddr ||
                    entry.branch.pc >= endAddr ||
                    containsValidBranchPC(mbtbEntries, entry.branch.pc)) {
                    continue;
                }
                mbtbEntries.push_back(entry);

                // Supply the normal prediction path even when a cold
                // conditional does not qualify for a main BTB write.
                bool taken = false;
                if (entry.branch.isCond &&
                    (!host ||
                     !host->queryTageDirection(tid, asidHash, startAddr,
                                            entry, taken) ||
                     !taken)) {
                    continue;
                }
                promote(tid, asidHash, entry);
            }
        }
        if (line == ((endAddr - 1) & LineMask)) {
            break;
        }
    }
    finalizeS3SideSupply(mbtbEntries, initialSize);
}

void
DivConqBtbPrefetcher::onL1IDemandAccess(
    ThreadID tid, Addr lineVaddr, Addr linePaddr, bool isSecure, bool cacheHit,
    bool wasPrefetched, bool wrongPath, bool isSplitContinuation)
{
    if (!host || tid < 0) {
        return;
    }
    auto &ts = threadState(tid);
    const auto identity = host->codeIdentity(tid);
    ts.lastAsidHash = foldAsidHash16To4(identity.fullAsid);
    const Context context{tid, ts.lastAsidHash, identity.fullAsid,
                          identity.epoch};
    const Addr line = lineVaddr & LineMask;
    const Addr phys = linePaddr & LineMask;
    uint8_t mask = 0;
    bool firstSnUse = false;
    if (cacheHit) {
        auto &resident = recordResident(context, line, phys, isSecure, false);
        // A physical alias shares the same cache residency.
        resident.context = context;
        resident.line = line;
        firstSnUse = resident.prefetchedBySn && !resident.used;
        resident.used = true;
        mask = resident.mask;
    } else {
        mask = readSeqMask(line);
    }
    if (!wrongPath && (!cacheHit || wasPrefetched || firstSnUse)) {
        // Section V.A updates the missed block itself on any demand miss.
        seqTable[seqIndex(line)] = true;
    }
    if (!wrongPath && !cacheHit && !isSplitContinuation) {
        trainDisFromDemand(ts, context, line);
    }

    triggerSeq(ts, context, line, 0, mask);
    if (isSplitContinuation) {
        return;
    }
    if (cacheHit && host->isLineInL1I(phys, isSecure)) {
        auto *decoded = decodeLine(context, line, phys, isSecure, {},
                                   nextLineResident(context, line, isSecure));
        triggerDis(ts, context, line, 0, decoded);
        if (decoded->fullyPredecoded ||
            containsValidBranchPC(decoded->branches, disBranchPC(line))) {
            return;
        }
    }
    if (!wrongPath && matchesDis(context, line) &&
        std::find(ts.pendingDis.begin(), ts.pendingDis.end(),
                  LineKey{context, line}) == ts.pendingDis.end()) {
        if (ts.pendingDis.size() == PendingDisSlots) {
            ts.pendingDis.pop_front();
        }
        ts.pendingDis.push_back({context, line});
    }
}

void
DivConqBtbPrefetcher::onDemandLineCanceled(
    ThreadID tid, uint16_t asid, uint32_t epoch, Addr vaddr)
{
    auto &pending = threadState(tid).pendingDis;
    const Context context{tid, foldAsidHash16To4(asid), asid, epoch};
    eraseIf(pending, [&](const LineKey &key) {
        return key == LineKey{context, vaddr};
    });
}

void
DivConqBtbPrefetcher::onL1IFill(
    ThreadID tid, Addr lineVaddr, Addr linePaddr, bool isSecure,
    bool isPrefetch)
{
    if (!host || tid < 0) {
        return;
    }
    auto &ts = threadState(tid);
    const auto identity = host->codeIdentity(tid);
    ts.lastAsidHash = foldAsidHash16To4(identity.fullAsid);
    const Context context{tid, ts.lastAsidHash, identity.fullAsid,
                          identity.epoch};
    const Addr line = lineVaddr & LineMask;
    const Addr phys = linePaddr & LineMask;
    auto &resident = recordResident(context, line, phys, isSecure, isPrefetch);
    const auto request = findRequest(ts, context, line);
    if (isPrefetch && request != ts.inflight.end() &&
        request->issuedTag == SeqTag) {
        // Several waiters can report the same fill before line delivery.
        resident.context = context;
        resident.line = line;
        resident.prefetchedBySn = true;
    }
    resident.prefetchFill = isPrefetch;

    completePreviousTail(ts, context, line, isSecure);
    if (request != ts.inflight.end() && request->deferred &&
        request->deferred->linePaddr == phys &&
        request->deferred->isSecure == isSecure) {
        const auto event = *request->deferred;
        processAvailable(ts, context, event, true);
    }
    const auto fdip = std::find_if(ts.deferredFdip.begin(),
        ts.deferredFdip.end(), [&](const auto &event) {
            return event.asidHash == context.asidHash &&
                event.fullAsid == context.fullAsid &&
                event.codeEpoch == context.epoch && event.lineVaddr == line
                && event.linePaddr == phys && event.isSecure == isSecure;
        });
    if (fdip != ts.deferredFdip.end()) {
        const auto event = *fdip;
        ts.deferredFdip.erase(fdip);
        processAvailable(ts, context, event, true);
    }
}

void
DivConqBtbPrefetcher::onL1IEvict(
    Addr linePaddr, bool isSecure, bool wasPrefetchedUnused)
{
    const Addr phys = linePaddr & LineMask;
    const auto it = l1iStates.find({phys, isSecure});
    if (it != l1iStates.end()) {
        const auto &resident = it->second;
        if (wasPrefetchedUnused && resident.prefetchedBySn &&
            !resident.used) {
            seqTable[seqIndex(resident.line)] = false;
        }
        l1iStates.erase(it);
    }
    eraseIf(rlu, [phys, isSecure](const RluEntry &entry) {
        return entry.phys == phys && entry.isSecure == isSecure;
    });
}

void
DivConqBtbPrefetcher::onLineAvailable(const BtbLineAvailableEvent &ev)
{
    if (!host || ev.tid < 0 ||
        (!ev.isDemand && !ev.isFdip && !ev.isAlgoPrefetch)) {
        return;
    }
    auto &ts = threadState(ev.tid);
    if (!ts.hasEventIdentity) {
        ts.fullAsid = ev.fullAsid;
        ts.epoch = ev.codeEpoch;
        ts.hasEventIdentity = true;
    }
    const auto context = currentContext(ev.tid, ev.asidHash);
    if (context.fullAsid != ev.fullAsid || context.epoch != ev.codeEpoch) {
        return;
    }
    if (!ev.isAlgoPrefetch) {
        ts.lastAsidHash = ev.asidHash;
    }
    const Addr line = ev.lineVaddr & LineMask;
    const Addr phys = ev.linePaddr & LineMask;
    const bool isSecure = ev.isSecure;
    auto request = findRequest(ts, context, line);
    if (ev.isAlgoPrefetch && ev.asidHash != ts.lastAsidHash) {
        return;
    }

    // Legacy Fetch can acknowledge a merged prefetch before the fill.
    // Wait for the actual fill, preserving the original request context.
    const bool resident = host->isLineInL1I(phys, isSecure);
    if (!ev.isDemand && !resident) {
        if (ev.isAlgoPrefetch && request != ts.inflight.end() &&
            (!ev.requestId || !request->requestId ||
             request->requestId == ev.requestId)) {
            request->deferred = ev;
        } else if (ev.isFdip) {
            eraseIf(ts.deferredFdip, [&](const auto &event) {
                return event.lineVaddr == line &&
                    event.asidHash == ev.asidHash &&
                    event.isSecure == isSecure;
            });
            if (ts.deferredFdip.size() == CandidateSlots) {
                ts.deferredFdip.pop_front();
            }
            ts.deferredFdip.push_back(ev);
        }
        return;
    }

    processAvailable(ts, context, ev, resident);
}

void
DivConqBtbPrefetcher::onAlgoPrefetchFailed(
    ThreadID tid, Addr lineVaddr, uint8_t algoTag, uint64_t requestId)
{
    if (tid < 0 || (algoTag != SeqTag && algoTag != DisTag)) {
        return;
    }
    auto &inflight = threadState(tid).inflight;
    auto it = inflight.end();
    if (requestId) {
        it = std::find_if(inflight.begin(), inflight.end(),
            [requestId](const InFlight &request) {
                return request.requestId == requestId;
            });
    }
    if (it == inflight.end()) {
        // A synchronous submission callback may precede assignment of its ID.
        it = std::find_if(inflight.begin(), inflight.end(),
            [=](const InFlight &request) {
                return (!requestId || !request.requestId) &&
                    request.cand.line == (lineVaddr & LineMask) &&
                    request.issuedTag == algoTag;
            });
    }
    if (it != inflight.end()) {
        inflight.erase(it);
    }
}

void
DivConqBtbPrefetcher::onDemandInstructionFetched(
    ThreadID tid, Addr, const BranchInfo &branch)
{
    if (tid >= 0) {
        auto &ts = threadState(tid);
        ts.seenDemandInst = true;
        const auto context = currentContext(tid, ts.lastAsidHash);
        if (!(ts.recentContext == context)) {
            ts.recentBranches = {};
            ts.recentContext = context;
        }
        ts.recentBranches[1] = ts.recentBranches[0];
        ts.recentBranches[0] = branch;
    }
}

void
DivConqBtbPrefetcher::onCommitBlock(
    ThreadID tid, FetchTargetId, Addr, uint8_t asidHash,
    const std::vector<BranchOutcome> &branches)
{
    if (tid < 0) {
        return;
    }
    auto &ts = threadState(tid);
    ts.lastAsidHash = asidHash;
    const auto context = currentContext(tid, asidHash);
    for (const auto &br : branches) {
        if (!br.taken || br.branch.target == 0 || br.branch.size == 0) {
            continue;
        }
        const Addr line = br.branch.pc & LineMask;
        // Preserve standalone callers that only report commit events.
        if (!ts.seenDemandInst && br.branch.isDirect &&
            line != (br.branch.target & LineMask) &&
            !matchesDis(context, line)) {
            trainDis(context, line, br.branch.pc);
        }
        if (auto *hit = findPb(context, line)) {
            const auto entry = findBranch(hit->branches, br.branch.pc);
            if (entry != hit->branches.end()) {
                auto actual = *entry;
                actual.branch.target = br.branch.target;
                promote(tid, asidHash, actual);
            }
        }
    }
}

void
DivConqBtbPrefetcher::onSquash(ThreadID tid, FetchTargetId, Addr)
{
    if (tid >= 0) {
        auto &state = threadState(tid);
        state.recentBranches = {};
        state.pendingDis.clear();
    }
}

void
DivConqBtbPrefetcher::onCodeSyncBarrier(
    ThreadID tid, uint16_t fullAsid, uint32_t newCodeEpoch)
{
    if (tid < 0) {
        return;
    }
    auto &ts = threadState(tid);
    const auto hash = ts.lastAsidHash;
    ts = ThreadState{};
    ts.lastAsidHash = hash;
    ts.fullAsid = fullAsid;
    ts.epoch = newCodeEpoch;
    ts.hasEventIdentity = true;
    eraseIf(rlu, [tid](const RluEntry &entry) {
        return entry.key.context.tid == tid;
    });
    for (auto &set : btbPb) {
        for (auto &way : set) {
            if (way.key.context.tid == tid) {
                way = {};
            }
        }
    }
    for (auto it = l1iStates.begin(); it != l1iStates.end();) {
        if (it->second.context.tid == tid) {
            it = l1iStates.erase(it);
        } else {
            ++it;
        }
    }
    // The partially tagged table has no full-ASID or epoch field.
    std::fill(disTable.begin(), disTable.end(), DisEntry{});
}

void
DivConqBtbPrefetcher::onInvalidateFalseBranch(
    ThreadID tid, uint8_t asidHash, Addr falseBranchPC)
{
    if (tid < 0) {
        return;
    }
    const auto context = currentContext(tid, asidHash);
    const Addr line = falseBranchPC & LineMask;
    const auto slot = (falseBranchPC - line) / 2;
    const uint32_t bit = uint32_t(1) << slot;
    const auto samePC = [falseBranchPC](const BTBEntry &entry) {
        return entry.branch.pc == falseBranchPC;
    };

    bool removed = false;
    if (auto *entry = findRlu(context, line)) {
        entry->rejected |= bit;
        removed = eraseIf(entry->branches, samePC);
    }
    if (auto *entry = findPb(context, line)) {
        entry->rejected |= bit;
        removed |= eraseIf(entry->branches, samePC);
    }
    auto &dis = disEntry(line);
    if (matchesDis(context, line) && dis.offset == slot) {
        dis.valid = false;
    }
    if (removed) {
        ++stats.falseBranchesInvalidated;
    }
}

DivConqBtbPrefetcher::ThreadState &
DivConqBtbPrefetcher::threadState(ThreadID tid)
{
    const auto index = static_cast<size_t>(tid);
    if (index >= threadStates.size()) {
        threadStates.resize(index + 1);
    }
    return threadStates[index];
}

DivConqBtbPrefetcher::Context
DivConqBtbPrefetcher::currentContext(ThreadID tid, uint8_t asidHash)
{
    const auto &ts = threadState(tid);
    return {tid, asidHash,
            host ? host->getThreadFullAsid(tid) : ts.fullAsid,
            host ? host->getThreadCodeEpoch(tid) : ts.epoch};
}

auto
DivConqBtbPrefetcher::findBranch(
    const std::vector<BTBEntry> &branches, Addr pc)
    -> std::vector<BTBEntry>::const_iterator
{
    return std::find_if(branches.begin(), branches.end(),
        [pc](const BTBEntry &br) { return br.valid && br.branch.pc == pc; });
}

auto
DivConqBtbPrefetcher::findRequest(
    ThreadState &ts, const Context &context, Addr line)
    -> std::deque<InFlight>::iterator
{
    return std::find_if(ts.inflight.begin(), ts.inflight.end(),
        [&](const InFlight &request) {
            return request.cand.context == context &&
                request.cand.line == line;
        });
}

size_t
DivConqBtbPrefetcher::seqIndex(Addr line) const
{
    return (line / LineSize) % seqTable.size();
}

uint8_t
DivConqBtbPrefetcher::readSeqMask(Addr line) const
{
    uint8_t mask = 0;
    for (unsigned k = 0; k < 4; ++k) {
        if (seqTable[seqIndex(line + (k + 1) * LineSize)]) {
            mask |= 1u << k;
        }
    }
    return mask;
}

DivConqBtbPrefetcher::L1IState &
DivConqBtbPrefetcher::recordResident(
    const Context &context, Addr line, Addr phys, bool isSecure, bool prefetch)
{
    auto it = l1iStates.find({phys, isSecure});
    if (it == l1iStates.end()) {
        if (l1iStates.size() >= std::max(1u, cfg.l1ILines)) {
            const auto victim = std::min_element(
                l1iStates.begin(), l1iStates.end(),
                [](const auto &a, const auto &b) {
                    return a.second.stamp < b.second.stamp;
                });
            l1iStates.erase(victim);
        }
        it = l1iStates.emplace(std::make_pair(phys, isSecure), L1IState{
            context, line, readSeqMask(line), false, false, prefetch, 0
        }).first;
    }
    it->second.stamp = ++l1iClock;
    return it->second;
}

bool
DivConqBtbPrefetcher::nextLineResident(
    const Context &context, Addr line, bool isSecure) const
{
    if (!rvcSync ||
        line > MaxAddr - LineSize) {
        return false;
    }
    if (host) {
        Addr phys = 0;
        bool hit = false;
        return host->translateAndCheckL1I(context.tid, line + LineSize,
                                      phys, hit) && hit &&
            host->isLineInL1I(phys, isSecure);
    }
    return false;
}

DivConqBtbPrefetcher::DisEntry &
DivConqBtbPrefetcher::disEntry(Addr line)
{
    return disTable[(line / LineSize) % disTable.size()];
}

uint8_t
DivConqBtbPrefetcher::disTag(const Context &context, Addr line)
{
    return ((line >> 18) ^ context.asidHash) & 0xf;
}

bool
DivConqBtbPrefetcher::matchesDis(const Context &context, Addr line)
{
    const auto &entry = disEntry(line);
    return entry.valid && entry.tag == disTag(context, line);
}

Addr
DivConqBtbPrefetcher::disBranchPC(Addr line)
{
    return line + 2 * disEntry(line).offset;
}

void
DivConqBtbPrefetcher::trainDis(const Context &context, Addr line, Addr pc)
{
    disEntry(line) = {true, disTag(context, line),
                      static_cast<uint8_t>((pc - line) / 2)};
}

void
DivConqBtbPrefetcher::trainDisFromDemand(
    const ThreadState &ts, const Context &context, Addr missedLine)
{
    if (!(ts.recentContext == context)) {
        return;
    }
    for (const auto &br : ts.recentBranches) {
        if (br.size && br.target && (br.target & LineMask) == missedLine &&
            (br.pc & LineMask) != missedLine &&
            br.target != br.pc + br.size) {
            trainDis(context, br.pc & LineMask, br.pc);
            return;
        }
    }
    // The frontend does not know the actual target of a native indirect
    // at fetch time. Associate only the immediately preceding branch,
    // and exclude the adjacent line where sequential fetch can continue.
    const auto &br = ts.recentBranches.front();
    const Addr sourceLine = br.pc & LineMask;
    if (br.size && (br.isIndirect || br.isReturn) && !br.target &&
        sourceLine != missedLine && sourceLine + LineSize != missedLine) {
        trainDis(context, sourceLine, br.pc);
    }
}

void
DivConqBtbPrefetcher::mergeCandidate(Candidate &old, const Candidate &next)
{
    if (next.tag == DisTag &&
        (old.tag != DisTag || next.depth < old.depth)) {
        old.tag = DisTag;
        old.anchor = next.anchor;
    }
    old.depth = std::min(old.depth, next.depth);
}

void
DivConqBtbPrefetcher::enqueue(ThreadState &ts, const Candidate &cand)
{
    if (auto pending = findRequest(ts, cand.context, cand.line);
        pending != ts.inflight.end()) {
        mergeCandidate(pending->cand, cand);
        return;
    }
    const auto *cached = findRlu(cand.context, cand.line);
    if (cached && cached->fullyPredecoded) {
        return;
    }
    const auto match = std::find_if(ts.candidates.begin(),
        ts.candidates.end(), [&](const Candidate &queued) {
            return queued.context == cand.context && queued.line == cand.line;
        });
    if (match != ts.candidates.end()) {
        mergeCandidate(*match, cand);
        return;
    }
    if (ts.candidates.size() < CandidateSlots) {
        // Keep discontinuity candidates ahead of sequential probes.
        const auto position = cand.tag == DisTag ?
            std::find_if(ts.candidates.begin(), ts.candidates.end(),
                [](const Candidate &queued) {
                    return queued.tag == SeqTag;
                }) : ts.candidates.end();
        ts.candidates.insert(position, cand);
    }
}

void
DivConqBtbPrefetcher::triggerSeq(
    ThreadState &ts, const Context &context, Addr line, uint8_t depth,
    uint8_t mask)
{
    if (depth >= cfg.maxDepth || depth == UINT8_MAX) {
        return;
    }
    const unsigned count = depth == 0 ? 4 : 1;
    for (unsigned k = 1; k <= count; ++k) {
        const Addr distance = k * LineSize;
        if ((mask & (1u << (k - 1))) && line <= MaxAddr - distance) {
            enqueue(ts, {context, line + distance, line,
                         static_cast<uint8_t>(depth + 1), SeqTag});
        }
    }
}

Addr
DivConqBtbPrefetcher::resolveTarget(
    const Context &context, const BranchInfo &br)
{
    if (br.isDirect && br.target) {
        return br.target;
    }
    const auto tid = context.tid;
    const auto hash = context.asidHash;
    Addr target = 0;
    return host->lookupBranchTargetForDis(tid, hash, br.pc, br, target) ?
        target : 0;
}

void
DivConqBtbPrefetcher::triggerDis(
    ThreadState &ts, const Context &context, Addr line, uint8_t depth,
    RluEntry *decoded)
{
    if (!decoded || depth >= cfg.maxDepth || depth == UINT8_MAX ||
        !matchesDis(context, line)) {
        return;
    }
    const auto offset = disEntry(line).offset;
    const auto br = findBranch(decoded->branches, disBranchPC(line));
    if (br == decoded->branches.end()) {
        if (offset == 31 && decoded->missingTail) {
            decoded->tailDisDepth =
                std::min(depth, decoded->tailDisDepth.value_or(depth));
        }
        return;
    }
    const Addr target = resolveTarget(context, br->branch);
    const Addr targetLine = target & LineMask;
    if (target && targetLine != line) {
        enqueue(ts, {context, targetLine, target,
                     static_cast<uint8_t>(depth + 1), DisTag});
    }
}

DivConqBtbPrefetcher::RluEntry *
DivConqBtbPrefetcher::findRlu(const Context &context, Addr line)
{
    const auto it = std::find_if(rlu.begin(), rlu.end(),
        [&](const RluEntry &entry) {
            return entry.key == LineKey{context, line};
        });
    return it == rlu.end() ? nullptr : &*it;
}

DivConqBtbPrefetcher::RluEntry *
DivConqBtbPrefetcher::decodeLine(
    const Context &context, Addr line, Addr phys, bool isSecure, Anchor anchor,
    bool allowNextLineRead)
{
    auto *entry = findRlu(context, line);
    if (entry && (entry->phys != phys || entry->isSecure != isSecure)) {
        eraseIf(rlu, [&](const RluEntry &old) {
            return old.key == LineKey{context, line};
        });
        entry = nullptr;
    }
    auto *pb = findPb(context, line);
    if (pb && (pb->phys != phys || pb->isSecure != isSecure)) {
        *pb = {};
    }
    if (entry && entry->fullyPredecoded) {
        return entry;
    }
    if (entry && entry->missingTail && !anchor.valid) {
        anchor = entry->tailAnchor;
    }

    BtbLineAvailableEvent event;
    event.tid = context.tid;
    event.asidHash = context.asidHash;
    event.fullAsid = context.fullAsid;
    event.codeEpoch = context.epoch;
    event.lineVaddr = line;
    event.linePaddr = phys;
    event.isSecure = isSecure;
    event.nextLineResidentInL1I = allowNextLineRead;
    const auto result = host->predecode({
        event, false, false, false, anchor.valid, anchor.pc,
        anchor.controlTarget
    });
    const auto &raw = result.branches;
    const bool fullyDecoded = result.fullyDecoded;
    const bool missingTail = result.missingCrossLineTail;
    if (!entry) {
        if (rlu.size() == std::max(1u, cfg.rluEntries)) {
            rlu.pop_front();
        }
        rlu.push_back({{context, line}, phys, isSecure, false, false, {},
                       std::nullopt, 0, {}});
        entry = &rlu.back();
    }

    ++stats.linesScanned;
    stats.branchesDecoded += raw.size();
    if (pb && pb->valid) {
        entry->rejected |= pb->rejected;
    }
    for (const auto &br : raw) {
        if (!br.size || (br.pc & LineMask) != line || (br.pc & 1) ||
            !(br.isDirect || br.isIndirect || br.isReturn) ||
            (entry->rejected & (uint32_t(1) << ((br.pc - line) / 2)))) {
            ++stats.branchesFilteredOut;
            continue;
        }
        if (!containsValidBranchPC(entry->branches, br.pc)) {
            auto &newBranch = entry->branches.emplace_back(br);
            newBranch.ctr = br.isCond ? -1 : 0;
            ++stats.branchesAdmitted;
        }
    }
    if (missingTail) {
        entry->missingTail = true;
        entry->tailAnchor = anchor;
    } else if (fullyDecoded ||
               (allowNextLineRead && anchor == entry->tailAnchor)) {
        entry->missingTail = false;
    }
    entry->fullyPredecoded = fullyDecoded && !entry->missingTail;
    updatePb(*entry);
    return entry;
}

void
DivConqBtbPrefetcher::completePreviousTail(
    ThreadState &ts, const Context &context, Addr line, bool isSecure)
{
    if (line < LineSize) {
        return;
    }
    const Addr prev = line - LineSize;
    auto *entry = findRlu(context, prev);
    if (entry && entry->missingTail && entry->isSecure == isSecure &&
        host->isLineInL1I(entry->phys, isSecure)) {
        const auto depth = entry->tailDisDepth;
        entry = decodeLine(context, prev, entry->phys, isSecure,
                           entry->tailAnchor, true);
        if (depth && !entry->missingTail) {
            entry->tailDisDepth.reset();
            triggerDis(ts, context, prev, *depth, entry);
        }
    }
}

void
DivConqBtbPrefetcher::processAvailable(
    ThreadState &ts, const Context &context, const BtbLineAvailableEvent &ev,
    bool resident)
{
    const Addr line = ev.lineVaddr & LineMask;
    const Addr phys = ev.linePaddr & LineMask;
    const bool isSecure = ev.isSecure;
    auto *metadata = resident ?
        &recordResident(context, line, phys, isSecure, false) : nullptr;
    if (resident) {
        // Retry before inserting this line into the RLU, which may
        // otherwise replace the waiting predecessor.
        completePreviousTail(ts, context, line, isSecure);
    }
    auto request = findRequest(ts, context, line);
    auto tag = ev.algoTag;
    auto depth = ev.chainDepth;
    auto anchorPC = ev.entryStartPC;
    const bool ownArrival = ev.isAlgoPrefetch &&
        (tag == SeqTag || tag == DisTag || tag == 0);
    const bool requested = ownArrival && request != ts.inflight.end() &&
        request->issuedTag == tag &&
        (!ev.requestId || !request->requestId ||
         request->requestId == ev.requestId);
    if (requested) {
        if (metadata && metadata->prefetchFill && tag == SeqTag &&
            !ev.l1iHitAtProbe) {
            metadata->prefetchedBySn = true;
        }
        tag = request->cand.tag;
        depth = request->cand.depth;
        anchorPC = request->cand.anchor;
        ts.inflight.erase(request);
    }

    const bool disArrival = ownArrival && tag == DisTag;
    // Older Fetch may retain an FTQ id whose entry type has expired.
    const bool hasFtqAnchor = ev.hasFtqContext &&
        (ev.entryInThisLine || (anchorPC & 31));
    const bool controlTarget = disArrival ||
        (ev.entryInThisLine && ev.entryIsControlTarget);
    const Anchor anchor{
        (disArrival || hasFtqAnchor) && (anchorPC & LineMask) == line,
        anchorPC, controlTarget
    };
    const auto *cached = findRlu(context, line);
    const bool seen = cached && cached->fullyPredecoded;
    auto *decoded = decodeLine(context, line, phys, isSecure, anchor,
        ev.nextLineResidentInL1I || nextLineResident(context, line, isSecure));

    // Demand already ran SN4L at lookup. Replay Dis after a demand
    // miss or partial decode. An FDIP arrival can also supply the PB.
    const auto pending = std::find(ts.pendingDis.begin(),
                                   ts.pendingDis.end(),
                                   LineKey{context, line});
    if (pending != ts.pendingDis.end()) {
        ts.pendingDis.erase(pending);
        triggerDis(ts, context, line, 0, decoded);
    } else if (ownArrival && (!seen || requested)) {
        if (disArrival && depth > 0) {
            const auto mask = metadata ? metadata->mask :
                readSeqMask(line);
            triggerSeq(ts, context, line, depth, mask);
        }
        triggerDis(ts, context, line, depth, decoded);
    }
}

std::vector<DivConqBtbPrefetcher::BtbPbEntry> &
DivConqBtbPrefetcher::pbSet(Addr line)
{
    return btbPb[(line / LineSize) % btbPb.size()];
}

DivConqBtbPrefetcher::BtbPbEntry *
DivConqBtbPrefetcher::findPb(const Context &context, Addr line)
{
    auto &set = pbSet(line);
    const auto it = std::find_if(set.begin(), set.end(),
        [&](const BtbPbEntry &entry) {
            return entry.valid && entry.key == LineKey{context, line};
        });
    return it == set.end() ? nullptr : &*it;
}

void
DivConqBtbPrefetcher::updatePb(const RluEntry &entry)
{
    const auto hasUsableTarget = [](const BTBEntry &br) {
        return br.branch.isReturn || br.branch.target;
    };
    if (std::none_of(entry.branches.begin(), entry.branches.end(),
                     hasUsableTarget)) {
        return;
    }
    const auto &key = entry.key;
    auto *pb = findPb(key.context, key.line);
    if (!pb) {
        auto &set = pbSet(key.line);
        pb = &*std::min_element(set.begin(), set.end(),
            [](const BtbPbEntry &a, const BtbPbEntry &b) {
                if (a.valid != b.valid) {
                    return !a.valid;
                }
                return a.stamp < b.stamp;
            });
        if (pb->valid) {
            ++stats.sideBufferEvicts;
        }
        *pb = {true, key, entry.phys, entry.isSecure, 0, entry.rejected, {}};
        ++stats.sideBufferInserts;
    }
    for (const auto &branch : entry.branches) {
        if (pb->branches.size() == PbBranches) {
            break;
        }
        if (hasUsableTarget(branch) &&
            !containsValidBranchPC(pb->branches, branch.branch.pc)) {
            pb->branches.push_back(branch);
        }
    }
    pb->stamp = ++pbClock;
}

void
DivConqBtbPrefetcher::promote(
    ThreadID tid, uint8_t asidHash, const BTBEntry &entry)
{
    if ((!entry.branch.isReturn && !entry.branch.target) ||
        !host) {
        return;
    }
    const auto entries = host->lookupMbtbNoSideEffect(
        tid, asidHash, entry.branch.pc & HalfLineMask);
    if (containsValidBranchPC(entries, entry.branch.pc)) {
        ++stats.redundantArrivals;
        return;
    }
    if (host->insertMbtbEntry(tid, asidHash, entry, true)) {
        ++stats.promotionsToMbtb;
    }
}

#ifdef UNIT_TEST
} // namespace test
#endif
} // namespace gem5::branch_prediction::btb_pred
