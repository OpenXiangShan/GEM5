/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __CPU_PRED_BTB_PREFETCH_TEST_MOCK_BTB_HOST_HH__
#define __CPU_PRED_BTB_PREFETCH_TEST_MOCK_BTB_HOST_HH__

#include <functional>
#include <memory>

#include "cpu/pred/btb/prefetch/btb_prefetcher_base.hh"

namespace gem5::branch_prediction::btb_pred::test
{

class MockBtbHost : public BtbHostInterface
{
  public:
    struct Hooks
    {
        std::function<uint64_t()> curCycle;
        std::function<uint16_t(ThreadID tid)> getThreadFullAsid;
        std::function<uint32_t(ThreadID tid)> getThreadCodeEpoch;

        // Raw predecode callbacks
        std::function<void(ThreadID tid, Addr lineVaddr, Addr linePaddr,
                           std::vector<BranchInfo> &out)> predecodeLine;

        std::function<void(ThreadID tid, uint16_t fullAsid, uint32_t codeEpoch,
                           Addr lineVaddr, Addr linePaddr,
                           bool allowNextLineRead,
                           bool hasAnchor, Addr anchorPC,
                           bool anchorIsControlTarget,
                           std::vector<BranchInfo> &out,
                           bool &fullyDecodedOut,
                           bool &missingCrossLineTailOut)>
            predecodeLineSynced;

        // Backfill / promote a BTBEntry into MBTB or UBTB
        std::function<void(ThreadID tid, uint8_t asidHash,
                           const BTBEntry &entry)> insertMbtbEntry;
        std::function<void(ThreadID tid, uint8_t asidHash,
                           const BTBEntry &entry,
                           bool lowPriorityPrefetch)> insertMbtbEntryEx;
        std::function<void(ThreadID tid, uint8_t asidHash, Addr blockStartPC,
                           const BTBEntry &entry)> insertUbtbEntry;

        // Side-effect-free queries of MBTB, UBTB, TAGE, and BTB/RAS/ITTAGE
        // target for DisConq
        std::function<std::vector<BTBEntry>(ThreadID tid, uint8_t asidHash,
                                            Addr blockStartPC)>
            lookupMbtbNoSideEffect;
        std::function<BTBEntry(ThreadID tid, uint8_t asidHash,
                               Addr blockStartPC)> lookupUbtbNoSideEffect;
        std::function<bool(ThreadID tid, uint8_t asidHash, Addr blockStartPC,
                           const BTBEntry &condEntry, bool &predTaken)>
            queryTageDirection;
        std::function<bool(ThreadID tid, uint8_t asidHash, Addr branchPC,
                           const BranchInfo &info, Addr &targetOut)>
            lookupBranchTargetForDis;

        // Single-port MBTB contention & source attribution for Ferret/Markov
        std::function<bool(ThreadID tid)> wasMbtbBusyThisCycle;

        // Issue an L1I cacheline prefetch/probe through Fetch's timing path
        std::function<bool(ThreadID tid, Addr lineVaddr, Addr triggerPC,
                           uint8_t algoTag, uint8_t depth,
                           bool highPriorityProbe)> issueInstPrefetch;

        // Check if physical/virtual line is already resident in L1I
        std::function<bool(Addr linePaddr, bool isSecure)> isLineInL1I;
        std::function<bool(ThreadID tid, Addr lineVaddr, Addr &linePaddrOut,
                           bool &inL1IOut)> translateAndCheckL1I;

        // SmartScout early in-flight FTQ correction (returns true if rescued)
        std::function<bool(ThreadID tid, FetchTargetId ftqId,
                           const BTBEntry &rescuedTakenBranch)>
            tryEarlyFtqRescue;
    } hooks;

    int mbtbSource = -1;
    bool rvcSync = true;
    std::function<BtbPredecodeResult(const BtbPredecodeRequest &)> decode;

    CodeIdentity codeIdentity(ThreadID tid) const override
    {
        return {hooks.getThreadFullAsid ? hooks.getThreadFullAsid(tid) :
                                         uint16_t{0},
                hooks.getThreadCodeEpoch ? hooks.getThreadCodeEpoch(tid) : 0};
    }

    BtbPredecodeResult predecode(const BtbPredecodeRequest &req) override
    {
        if (decode) {
            return decode(req);
        }
        BtbPredecodeResult result;
        const auto &line = req.line;
        if (req.shadowRegions) {
            return result;
        }
        if (rvcSync && hooks.predecodeLineSynced) {
            hooks.predecodeLineSynced(
                line.tid, line.fullAsid, line.codeEpoch, line.lineVaddr,
                line.linePaddr, line.nextLineResidentInL1I, req.hasAnchor,
                req.anchorPC, req.anchorIsControlTarget, result.branches,
                result.fullyDecoded, result.missingCrossLineTail);
        } else if (hooks.predecodeLine) {
            hooks.predecodeLine(line.tid, line.lineVaddr, line.linePaddr,
                                result.branches);
            result.fullyDecoded = true;
        }
        return result;
    }

    bool insertMbtbEntry(ThreadID tid, uint8_t hash, const BTBEntry &entry,
                         bool lowPriority) override
    {
        if (hooks.insertMbtbEntryEx) {
            hooks.insertMbtbEntryEx(tid, hash, entry, lowPriority);
        } else if (hooks.insertMbtbEntry) {
            hooks.insertMbtbEntry(tid, hash, entry);
        } else {
            return false;
        }
        return true;
    }

    void insertUbtbEntry(ThreadID tid, uint8_t hash, Addr start,
                         const BTBEntry &entry) override
    {
        if (hooks.insertUbtbEntry) {
            hooks.insertUbtbEntry(tid, hash, start, entry);
        }
    }

    std::vector<BTBEntry>
    lookupMbtbNoSideEffect(ThreadID tid, uint8_t hash, Addr start) override
    {
        return hooks.lookupMbtbNoSideEffect ?
            hooks.lookupMbtbNoSideEffect(tid, hash, start) :
            std::vector<BTBEntry>{};
    }

    std::optional<BTBEntry>
    lookupUbtbNoSideEffect(ThreadID tid, uint8_t hash, Addr start) override
    {
        if (!hooks.lookupUbtbNoSideEffect) {
            return std::nullopt;
        }
        return hooks.lookupUbtbNoSideEffect(tid, hash, start);
    }

    bool queryTageDirection(ThreadID tid, uint8_t hash, Addr start,
                            const BTBEntry &entry, bool &taken) override
    {
        return hooks.queryTageDirection &&
            hooks.queryTageDirection(tid, hash, start, entry, taken);
    }

    bool lookupBranchTargetForDis(ThreadID tid, uint8_t hash, Addr pc,
                                  const BranchInfo &branch,
                                  Addr &target) override
    {
        if (hooks.lookupBranchTargetForDis) {
            return hooks.lookupBranchTargetForDis(tid, hash, pc, branch,
                                                  target);
        }
        const Addr block = pc & ~Addr(31);
        for (const auto &entry : lookupMbtbNoSideEffect(tid, hash, block)) {
            if (entry.valid && entry.branch.pc == pc && entry.branch.target) {
                target = entry.branch.target;
                return true;
            }
        }
        const auto entry = lookupUbtbNoSideEffect(tid, hash, block);
        target = entry && entry->valid && entry->branch.pc == pc ?
            entry->branch.target : 0;
        return target != 0;
    }

    MbtbPortState mbtbPortState() const override
    {
        return {hooks.wasMbtbBusyThisCycle && hooks.wasMbtbBusyThisCycle(0),
                mbtbSource};
    }

    uint64_t issueInstPrefetch(const InstPrefetchRequest &req) override
    {
        if (issue) {
            return issue(req);
        }
        return hooks.issueInstPrefetch &&
            hooks.issueInstPrefetch(req.tid, req.lineVaddr, req.triggerPC,
                req.algoTag, req.depth, req.highPriorityProbe);
    }

    void cancelInstPrefetch(uint64_t id) override
    {
        if (cancel) {
            cancel(id);
        }
    }

    std::function<void(uint64_t)> cancel;
    std::function<uint64_t(const InstPrefetchRequest &)> issue;

    bool isLineInL1I(Addr paddr, bool secure) const override
    {
        return !hooks.isLineInL1I || hooks.isLineInL1I(paddr, secure);
    }

    bool translateAndCheckL1I(ThreadID tid, Addr vaddr, Addr &paddr,
                              bool &resident) const override
    {
        if (hooks.translateAndCheckL1I) {
            return hooks.translateAndCheckL1I(tid, vaddr, paddr, resident);
        }
        paddr = vaddr;
        resident = hooks.isLineInL1I && hooks.isLineInL1I(paddr, false);
        return true;
    }

    bool tryEarlyFtqRescue(ThreadID tid, FetchTargetId id,
                           const BTBEntry &entry) override
    {
        return hooks.tryEarlyFtqRescue &&
            hooks.tryEarlyFtqRescue(tid, id, entry);
    }
};

template <class Algorithm>
class TestPrefetcher
{
  public:
    TestPrefetcher() = default;
    explicit TestPrefetcher(std::unique_ptr<Algorithm> value)
        : algorithm(std::move(value))
    {}

    void bind(MockBtbHost &host)
    {
        mock = &host;
        mock->rvcSync = algorithm->usesRvcPredecodeSync();
        algorithm->setHost(mock);
        algorithm->refreshStorageStats();
    }

    Algorithm *operator->() const
    {
        if (mock && mock->hooks.curCycle) {
            algorithm->setTestClock(mock->hooks.curCycle());
        }
        return algorithm.get();
    }

    explicit operator bool() const { return bool(algorithm); }

  private:
    std::unique_ptr<Algorithm> algorithm;
    MockBtbHost *mock = nullptr;
};

} // namespace gem5::branch_prediction::btb_pred::test

#endif // __CPU_PRED_BTB_PREFETCH_TEST_MOCK_BTB_HOST_HH__
