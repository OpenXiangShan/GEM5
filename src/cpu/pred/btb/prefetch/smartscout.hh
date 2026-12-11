/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __CPU_PRED_BTB_PREFETCH_SMARTSCOUT_HH__
#define __CPU_PRED_BTB_PREFETCH_SMARTSCOUT_HH__

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

#include "cpu/pred/btb/prefetch/btb_predecoder.hh"
#include "cpu/pred/btb/prefetch/btb_prefetcher_base.hh"

#ifndef UNIT_TEST
#include "params/SmartScoutBtbPrefetcher.hh"

#endif

namespace gem5::branch_prediction::btb_pred
{
#ifdef UNIT_TEST
namespace test
{
#endif

// SmartScout predecode, filtering and FTQ rescue (Zhang et al., ICS 2026).
class SmartScoutBtbPrefetcher final : public BaseSpatialBtbPrefetcher
{
  public:
    bool needsDemandLineEvents() const override { return true; }

    struct Config
    {
        bool enableFilter = true;
        bool enableFtqRescue = true;
        unsigned predecodeCycles = 2;
        unsigned dcFilterEntries = 16384;
        unsigned bloomHashes = 3;
        unsigned bloomResetCommits = 0;
        unsigned udbSets = 256;
        unsigned udbWays = 4;
        unsigned ribSets = 512;
        unsigned ribWays = 4;
    };

#ifdef UNIT_TEST
    explicit SmartScoutBtbPrefetcher(const Config &config,
                                     unsigned width = 64, bool sync = true);
#else
    explicit SmartScoutBtbPrefetcher(const SmartScoutBtbPrefetcherParams &p);
#endif

  private:
    SmartScoutBtbPrefetcher(const Params &p, const Config &config);
    const Config cfg;

  public:

    uint64_t
    computeStorageBytes() const override;

    void
    onLineAvailable(const BtbLineAvailableEvent &ev) override;

    void
    tick(ThreadID tid) override;

    void
    onS3Lookup(ThreadID tid, Addr startAddr, uint8_t asidHash,
               std::vector<BTBEntry> &mbtbEntries) override;

    void
    onCommitBlock(ThreadID tid, FetchTargetId ftqId, Addr startPC,
                  uint8_t asidHash,
                  const std::vector<BranchOutcome> &branches) override;

    void
    onSquash(ThreadID tid, FetchTargetId squashFtqId,
             Addr redirectPC) override;

    void
    onInvalidateFalseBranch(ThreadID tid, uint8_t asidHash,
                            Addr falseBranchPC) override;

    void
    onCodeSyncBarrier(ThreadID tid, uint16_t asid,
                      uint32_t codeEpoch) override;

  private:
    static constexpr size_t MaxPendingDecodes = 64;
    static constexpr unsigned SideTagBits = 12;

    struct PendingPredecode
    {
        BtbLineAvailableEvent ev;
        uint64_t readyCycle;
    };

    struct SideEntry
    {
        bool valid = false;
        bool commitTaken = false;
        uint16_t tag = 0;
        uint8_t lineOffset = 0;
        bool isCall = false;
        uint8_t size = 0;
        uint64_t lruTick = 0;
    };

    struct UdbEntry : SideEntry
    {
        Addr target = 0;
        bool isCond = false;
    };

    struct RibEntry : SideEntry
    {
        bool isReturn = false;
    };

    void
    purgeYoungerDecodes(ThreadID tid, FetchTargetId ftqId);

    uint64_t
    bloomIndex(Addr pc, uint8_t asidHash, unsigned hash) const;

    void
    bloomInsert(Addr pc, uint8_t asidHash);

    bool
    bloomContains(Addr pc, uint8_t asidHash) const;

    static uint8_t
    lineOffset(Addr pc);

    static uint16_t
    sideTag(Addr pc, size_t sets, uint8_t asidHash);

    template <typename Entry>
    using SideTable = std::vector<std::vector<Entry>>;

    template <typename Entry>
    static Entry *
    findEntry(SideTable<Entry> &table, Addr pc, uint8_t asidHash);

    template <typename Entry>
    Entry &
    prepareEntry(SideTable<Entry> &table, const BranchInfo &br,
                 uint8_t asidHash);

    unsigned
    invalidateSideEntries(Addr pc, uint8_t asidHash);

    std::vector<BTBEntry>
    queryMbtbForLine(const BtbLineAvailableEvent &ev, Addr lineBase) const;

    bool
    shouldAdmitConditional(const BtbLineAvailableEvent &ev,
                           const BranchInfo &br, bool inFtqWindow,
                           bool &predTaken) const;

    void
    processPredecodedLine(const BtbLineAvailableEvent &ev);

    const uint64_t bloomBits;
    const unsigned bloomHashes;
    std::vector<uint8_t> bloom;
    unsigned blocksSinceBloomReset = 0;
    SideTable<UdbEntry> udb;
    SideTable<RibEntry> rib;
    uint64_t lruClock = 0;
    std::deque<PendingPredecode> pendingDecodes;
};

#ifdef UNIT_TEST
} // namespace test
#endif
} // namespace gem5::branch_prediction::btb_pred

#endif // __CPU_PRED_BTB_PREFETCH_SMARTSCOUT_HH__
