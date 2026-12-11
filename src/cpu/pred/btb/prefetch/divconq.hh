/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __CPU_PRED_BTB_PREFETCH_DIVCONQ_HH__
#define __CPU_PRED_BTB_PREFETCH_DIVCONQ_HH__

#include <algorithm>
#include <array>
#include <deque>
#include <map>
#include <optional>
#include <unordered_map>

#include "cpu/pred/btb/prefetch/btb_predecoder.hh"
#include "cpu/pred/btb/prefetch/btb_prefetcher_base.hh"

#ifndef UNIT_TEST
#include "params/DivConqBtbPrefetcher.hh"

#endif

namespace gem5::branch_prediction::btb_pred
{
#ifdef UNIT_TEST
namespace test
{
#endif

class DivConqBtbPrefetcher final : public BaseSpatialBtbPrefetcher
{
  public:
    struct Config
    {
        unsigned seqEntries = 16384;
        unsigned disEntries = 4096;
        unsigned btbPbSets = 16;
        unsigned btbPbWays = 2;
        unsigned maxDepth = 4;
        unsigned rluEntries = 8;
        unsigned l1ILines = 1024;
    };

#ifdef UNIT_TEST
    explicit DivConqBtbPrefetcher(const Config &config,
                                  unsigned width = 64, bool sync = true);
#else
    explicit DivConqBtbPrefetcher(const DivConqBtbPrefetcherParams &p);
#endif

  private:
    DivConqBtbPrefetcher(const Params &p, const Config &config);
    const Config cfg;

  public:

    bool needsActiveInstPrefetch() const override { return true; }

    bool needsDemandLineEvents() const override { return true; }
    bool needsDemandTagObservation() const override { return true; }

    uint64_t
    computeStorageBytes() const override;

    void
    tick(ThreadID tid) override;

    void
    onS3Lookup(ThreadID tid, Addr startAddr, uint8_t asidHash,
               std::vector<BTBEntry> &mbtbEntries) override;

    void onDemandLineCanceled(ThreadID tid, uint16_t asid, uint32_t epoch,
                             Addr vaddr) override;
    void onL1IDemandAccess(
        ThreadID tid, Addr lineVaddr, Addr linePaddr, bool isSecure,
        bool cacheHit, bool wasPrefetched, bool wrongPath,
        bool isSplitContinuation) override;

    void
    onL1IFill(ThreadID tid, Addr lineVaddr, Addr linePaddr,
             bool isSecure, bool isPrefetch) override;

    void
    onL1IEvict(Addr linePaddr, bool isSecure,
              bool wasPrefetchedUnused) override;

    void
    onLineAvailable(const BtbLineAvailableEvent &ev) override;

    void
    onAlgoPrefetchFailed(ThreadID tid, Addr lineVaddr,
                         uint8_t algoTag, uint64_t requestId = 0) override;

    void
    onDemandInstructionFetched(ThreadID tid, Addr,
                               const BranchInfo &branch) override;

    void
    onCommitBlock(ThreadID tid, FetchTargetId, Addr, uint8_t asidHash,
                  const std::vector<BranchOutcome> &branches) override;

    void
    onSquash(ThreadID tid, FetchTargetId, Addr) override;

    void
    onCodeSyncBarrier(ThreadID tid, uint16_t fullAsid,
                      uint32_t newCodeEpoch) override;

    void
    onInvalidateFalseBranch(ThreadID tid, uint8_t asidHash,
                            Addr falseBranchPC) override;

  private:
    struct Context
    {
        ThreadID tid = 0;
        uint8_t asidHash = 0;
        uint16_t fullAsid = 0;
        uint32_t epoch = 0;

        bool
        operator==(const Context &other) const
        {
            return tid == other.tid && asidHash == other.asidHash &&
                fullAsid == other.fullAsid && epoch == other.epoch;
        }
    };

    struct LineKey
    {
        Context context;
        Addr line = 0;

        bool
        operator==(const LineKey &other) const
        {
            return line == other.line && context == other.context;
        }
    };

    struct Anchor
    {
        bool valid = false;
        Addr pc = 0;
        bool controlTarget = false;

        bool
        operator==(const Anchor &other) const
        {
            return valid == other.valid && (!valid ||
                (pc == other.pc && controlTarget == other.controlTarget));
        }
    };

    struct DisEntry
    {
        bool valid = false;
        uint8_t tag = 0;
        uint8_t offset = 0;
    };

    struct L1IState
    {
        Context context;
        Addr line;
        uint8_t mask;
        bool prefetchedBySn = false;
        bool used = false;
        bool prefetchFill = false;
        uint64_t stamp;
    };

    struct RluEntry
    {
        LineKey key;
        Addr phys;
        bool isSecure;
        bool fullyPredecoded = false;
        bool missingTail = false;
        Anchor tailAnchor;
        std::optional<uint8_t> tailDisDepth;
        uint32_t rejected = 0;
        std::vector<BTBEntry> branches;
    };

    struct BtbPbEntry
    {
        bool valid = false;
        LineKey key;
        Addr phys = 0;
        bool isSecure = false;
        uint64_t stamp = 0;
        uint32_t rejected = 0;
        std::vector<BTBEntry> branches;
    };

    struct Candidate
    {
        Context context;
        Addr line;
        Addr anchor;
        uint8_t depth;
        uint8_t tag;
    };

    struct InFlight
    {
        Candidate cand;
        uint8_t issuedTag;
        std::optional<BtbLineAvailableEvent> deferred;
        uint64_t requestId = 0;
    };

    struct ThreadState
    {
        uint8_t lastAsidHash = 0;
        uint16_t fullAsid = 0;
        uint32_t epoch = 0;
        bool hasEventIdentity = false;
        bool seenDemandInst = false;
        Context recentContext;
        std::array<BranchInfo, 2> recentBranches{};
        std::deque<Candidate> candidates;
        std::deque<InFlight> inflight;
        std::deque<LineKey> pendingDis;
        std::deque<BtbLineAvailableEvent> deferredFdip;
    };

    ThreadState &
    threadState(ThreadID tid);

    Context
    currentContext(ThreadID tid, uint8_t asidHash);

    static auto
    findBranch(const std::vector<BTBEntry> &branches, Addr pc)
        -> std::vector<BTBEntry>::const_iterator;

    static auto
    findRequest(ThreadState &ts, const Context &context, Addr line)
        -> std::deque<InFlight>::iterator;

    size_t
    seqIndex(Addr line) const;

    uint8_t
    readSeqMask(Addr line) const;

    L1IState &
    recordResident(const Context &context, Addr line, Addr phys,
                   bool isSecure, bool prefetch);

    bool
    nextLineResident(const Context &context, Addr line,
                     bool isSecure) const;

    DisEntry &
    disEntry(Addr line);

    static uint8_t
    disTag(const Context &context, Addr line);

    bool
    matchesDis(const Context &context, Addr line);

    Addr
    disBranchPC(Addr line);

    void
    trainDis(const Context &context, Addr line, Addr pc);

    void
    trainDisFromDemand(const ThreadState &ts, const Context &context,
                      Addr missedLine);

    static void
    mergeCandidate(Candidate &old, const Candidate &next);

    void
    enqueue(ThreadState &ts, const Candidate &cand);

    void
    triggerSeq(ThreadState &ts, const Context &context, Addr line,
               uint8_t depth, uint8_t mask);

    Addr
    resolveTarget(const Context &context, const BranchInfo &br);

    void
    triggerDis(ThreadState &ts, const Context &context, Addr line,
               uint8_t depth, RluEntry *decoded);

    RluEntry *
    findRlu(const Context &context, Addr line);

    RluEntry *
    decodeLine(const Context &context, Addr line, Addr phys, bool isSecure,
               Anchor anchor,
               bool allowNextLineRead);

    void
    completePreviousTail(ThreadState &ts, const Context &context, Addr line,
                         bool isSecure);

    void
    processAvailable(ThreadState &ts, const Context &context,
                     const BtbLineAvailableEvent &ev, bool resident);

    std::vector<BtbPbEntry> &
    pbSet(Addr line);

    BtbPbEntry *
    findPb(const Context &context, Addr line);

    void
    updatePb(const RluEntry &entry);

    void
    promote(ThreadID tid, uint8_t asidHash, const BTBEntry &entry);

    uint64_t pbClock = 0;
    uint64_t l1iClock = 0;
    std::vector<bool> seqTable;
    std::vector<DisEntry> disTable;
    std::vector<std::vector<BtbPbEntry>> btbPb;
    std::deque<RluEntry> rlu;
    std::map<std::pair<Addr, bool>, L1IState> l1iStates;
    std::deque<ThreadState> threadStates;
};

#ifdef UNIT_TEST
} // namespace test
#endif
} // namespace gem5::branch_prediction::btb_pred

#endif // __CPU_PRED_BTB_PREFETCH_DIVCONQ_HH__
