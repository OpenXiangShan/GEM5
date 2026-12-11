/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __CPU_PRED_BTB_PREFETCH_BOOMERANG_HH__
#define __CPU_PRED_BTB_PREFETCH_BOOMERANG_HH__

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <vector>

#include "cpu/pred/btb/prefetch/btb_predecoder.hh"
#include "cpu/pred/btb/prefetch/btb_prefetcher_base.hh"

#ifndef UNIT_TEST
#include "params/BoomerangBtbPrefetcher.hh"

#endif

namespace gem5::branch_prediction::btb_pred
{
#ifdef UNIT_TEST
namespace test
{
#endif

class BoomerangBtbPrefetcher final : public BaseSpatialBtbPrefetcher
{
  public:
    static constexpr unsigned MaxNextBlocks = 32;
    static constexpr unsigned MaxWalkLines = 64;

    struct Config
    {
        std::string mode = "full_probe";
        unsigned pbEntries = 32;
        unsigned nextBlocks = 2;
        unsigned maxWalkLines = 8;
    };

#ifdef UNIT_TEST
    explicit BoomerangBtbPrefetcher(const Config &config,
                                    unsigned width = 64, bool sync = true);
#else
    explicit BoomerangBtbPrefetcher(const BoomerangBtbPrefetcherParams &p);
#endif

  private:
    BoomerangBtbPrefetcher(const Params &p, const Config &config);
    const Config cfg;

  public:

    bool needsActiveInstPrefetch() const override { return fullProbeMode; }

    uint64_t
    computeStorageBytes() const override;

    void
    tick(ThreadID tid) override;

    bool
    isBlockingBpuForProbe(ThreadID tid) const override;
    bool retryPredictionAfterProbe(ThreadID tid) const override;

    void
    onS3Lookup(ThreadID tid, Addr startAddr, uint8_t asidHash,
               std::vector<BTBEntry> &mbtbEntries) override;

    void
    onS3PredictionFinalized(ThreadID tid, Addr startAddr, uint8_t asidHash,
                            const FullBTBPrediction &finalPred,
                            bool ubtbHitAtS1,
                            bool entryIsControlTarget = true) override;

    void
    onLineAvailable(const BtbLineAvailableEvent &ev) override;

    void
    onSquash(ThreadID tid, FetchTargetId squashFtqId,
             Addr redirectPC) override;

    void
    onAlgoPrefetchFailed(ThreadID tid, Addr lineVaddr,
                         uint8_t algoTag, uint64_t requestId) override;

    void
    onCodeSyncBarrier(ThreadID tid, uint16_t fullAsid,
                      uint32_t newCodeEpoch) override;

    void
    onInvalidateFalseBranch(ThreadID tid, uint8_t asidHash,
                            Addr falseBranchPC) override;

  private:
    struct PbEntry
    {
        uint8_t asidHash;
        uint16_t fullAsid;
        uint32_t codeEpoch;
        BTBEntry entry;
    };

    struct ThreadProbeState
    {
        bool active = false;
        bool retryPrediction = false;
        uint64_t pendingRequestId = 0;
        std::vector<uint64_t> nextBlockRequestIds;
        uint8_t probeEpoch = 0;
        Addr initialAnchorPC = 0;
        bool initialAnchorIsControlTarget = false;
        Addr currentLineVaddr = 0;
        unsigned walkStep = 0;
        uint8_t asidHash = 0;
        uint16_t fullAsid = 0;
        uint32_t codeEpoch = 0;
        uint64_t startCycle = 0;
        uint64_t stallTicks = 0;
        bool foundInInitialWindow = false;
        bool initialWindowDecoded = false;
        bool missingTail = false;
        BtbLineAvailableEvent previousLine;
        Addr previousAnchor = 0;
        bool previousAnchorIsControlTarget = false;
        bool skipOnceValid = false;
        Addr skipOnceAnchor = 0;
        bool skipOnceControlTarget = false;
    };

    struct BranchlessFilterEntry
    {
        ThreadID tid;
        uint8_t asidHash;
        uint16_t fullAsid;
        uint32_t codeEpoch;
        Addr anchorPC;
        bool controlTarget = false;
    };

    static void
    cancelProbe(ThreadProbeState &ps);
    void finishProbe(ThreadProbeState &ps);

    static bool
    matchesProbe(const ThreadProbeState &ps, Addr lineVaddr, uint8_t tag,
                 uint64_t requestId);

    void
    startProbe(ThreadID tid, Addr startAddr, uint8_t asidHash,
               ThreadProbeState &ps, bool entryIsControlTarget);

    bool
    issueProbe(ThreadID tid, Addr lineVaddr, Addr anchor, uint8_t epoch,
               bool entryIsControlTarget = false);

    bool
    fillFromLine(const BtbLineAvailableEvent &ev, bool hasAnchor, Addr anchor,
                 bool anchorIsControlTarget, bool demandProbe,
                 Addr initialWindowStart = 0,
                 bool *missingTailOut = nullptr,
                 bool *inInitialWindowOut = nullptr,
                 bool *fullyDecodedOut = nullptr);

    bool
    backfillMbtb(ThreadID tid, uint8_t asidHash, const BTBEntry &entry);

    ThreadProbeState &
    ensureThreadState(ThreadID tid);

    bool
    isAlreadyInMbtb(ThreadID tid, uint8_t asidHash, Addr branchPC) const;

    void
    insertIntoPb(const BtbLineAvailableEvent &ev, const BTBEntry &entry);

    void
    recordBranchlessFilter(ThreadID tid, const ThreadProbeState &ps,
                           Addr filterAnchorPC, bool controlTarget);

    bool fullProbeMode;
    unsigned pbCapacity;
    std::deque<PbEntry> pb;
    std::vector<ThreadProbeState> threadStates;
    std::deque<BranchlessFilterEntry> branchlessFilter;
};

#ifdef UNIT_TEST
} // namespace test
#endif
} // namespace gem5::branch_prediction::btb_pred

#endif // __CPU_PRED_BTB_PREFETCH_BOOMERANG_HH__
