/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __CPU_PRED_BTB_PREFETCH_SKIA_HH__
#define __CPU_PRED_BTB_PREFETCH_SKIA_HH__

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <tuple>
#include <utility>
#include <vector>

#include "cpu/pred/btb/prefetch/btb_predecoder.hh"
#include "cpu/pred/btb/prefetch/btb_prefetcher_base.hh"

#ifndef UNIT_TEST
#include "params/SkiaBtbPrefetcher.hh"

#endif

namespace gem5::branch_prediction::btb_pred
{
#ifdef UNIT_TEST
namespace test
{
#endif

/**
 * Skia (Pepi et al., ASPLOS 2025) decodes shadow branches from FDIP lines.
 * Direct jumps and calls go to U-SBB. Returns go to R-SBB, with their targets
 * predicted by the RAS. The SBBs supply branches missing from the main BTB.
 */
class SkiaBtbPrefetcher final : public BaseSpatialBtbPrefetcher
{
  public:
    bool needsDemandLineEvents() const override { return false; }

    struct Config
    {
        std::string mode = "both";
        unsigned uSbbSets = 192;
        unsigned uSbbWays = 4;
        unsigned rSbbSets = 506;
        unsigned rSbbWays = 4;
        unsigned tagBits = 10;
        bool suppressMbtbAlloc = false;
        bool strictTagMatch = true;
        bool bypassEarlyFastTrain = true;
    };

#ifdef UNIT_TEST
    explicit SkiaBtbPrefetcher(const Config &config,
                               unsigned width = 64, bool sync = true);
#else
    explicit SkiaBtbPrefetcher(const SkiaBtbPrefetcherParams &p);
#endif

  private:
    SkiaBtbPrefetcher(const Params &p, const Config &config);
    const Config cfg;

    struct SbbEntry
    {
        BTBEntry entry;
        uint8_t lineOffset = 0;
        uint16_t fullAsid = 0; // Ownership for code synchronization.
        bool retired = false;
        uint64_t generation = 0;
        uint64_t lruTick = 0;
    };

    using Sbb = std::vector<std::vector<SbbEntry>>;

    struct SelectedBranch
    {
        Addr pc;
        uint64_t generation;
    };

    static constexpr Addr lineSize = BtbPredecoder::kLineSize;
    static constexpr Addr lineMask = BtbPredecoder::kLineMask;

  public:
    bool shouldSuppressMbtbAlloc() const override
    { return cfg.suppressMbtbAlloc; }
    bool shouldBypassEarlyFastTrain() const override
    { return cfg.bypassEarlyFastTrain; }

    uint64_t computeStorageBytes() const override;

    void onLineAvailable(const BtbLineAvailableEvent &ev) override;

    void onS3Lookup(ThreadID, Addr startAddr, uint8_t asidHash,
                    std::vector<BTBEntry> &mbtbEntries) override;

    void onFtqEnqueue(ThreadID tid, FetchTargetId ftqId, Addr,
                      uint16_t, const FullBTBPrediction &finalPred,
                      bool, bool chosenFromSideBuffer) override;

    void onCommitBlock(ThreadID tid, FetchTargetId ftqId, Addr,
                       uint8_t asidHash,
                       const std::vector<BranchOutcome> &branches) override;

    void onSquash(ThreadID tid, FetchTargetId squashFtqId, Addr) override;

    void onInvalidateFalseBranch(ThreadID, uint8_t asidHash,
                                 Addr falseBranchPC) override;

    void onCodeSyncBarrier(ThreadID, uint16_t fullAsid, uint32_t) override;

  private:
    // The paper does not specify an index function. Divide the line number
    // by the set count, using the remainder for the index and truncating the
    // quotient after mixing in the ASID hash.
    static size_t setIndex(const Sbb &table, Addr pc);

    uint16_t tag(const Sbb &table, Addr pc, uint8_t asidHash) const;

    SbbEntry *find(Sbb &table, Addr pc, uint8_t asidHash) const;

    void appendMatches(Sbb &table, Addr line, uint8_t asidHash,
                       Addr start, Addr end, std::vector<BTBEntry> &entries);

    void insert(Sbb &table, uint8_t asidHash, uint16_t fullAsid,
                const BranchInfo &br);

    unsigned tagBits;
    bool doHead;
    bool doTail;
    uint64_t lruClock = 0;
    Sbb uSbb;
    Sbb rSbb;
    std::map<std::pair<ThreadID, FetchTargetId>, SelectedBranch>
        selectedBranches;
};

#ifdef UNIT_TEST
} // namespace test
#endif
} // namespace gem5::branch_prediction::btb_pred

#endif // __CPU_PRED_BTB_PREFETCH_SKIA_HH__
