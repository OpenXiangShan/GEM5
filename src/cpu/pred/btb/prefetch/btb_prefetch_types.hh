/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __CPU_PRED_BTB_PREFETCH_TYPES_HH__
#define __CPU_PRED_BTB_PREFETCH_TYPES_HH__

#include "cpu/pred/btb/common.hh"
#include "cpu/pred/btb/test_stats.hh"
#include "mem/cache/prefetch/fdip_types.hh"

namespace gem5::branch_prediction::btb_pred
{
#ifdef UNIT_TEST
namespace test
{
#endif

struct BtbLineAvailableEvent
{
    ThreadID tid = 0;
    uint8_t asidHash = 0;
    uint16_t fullAsid = 0;
    uint32_t codeEpoch = 0;
    FetchTargetId ftqId = 0;
    bool hasFtqContext = false;
    bool entryIsControlTarget = true;
    bool entryInThisLine = false;
    Addr entryStartPC = 0;
    Addr predEndPC = 0;
    bool predTaken = false;
    bool exitInThisLine = false;
    Addr predBranchPC = 0;
    uint8_t predBranchSize = 0;
    Addr actualExitEndPC = 0;
    Addr lineVaddr = 0;   // 64B-aligned virtual address
    Addr linePaddr = 0;   // 64B-aligned physical address
    bool nextLineResidentInL1I = false;
    bool l1iHitAtProbe = false;
    bool isSecure = false;
    uint64_t requestId = 0;
    bool isDemand = false;
    bool isFdip = false;
    bool isAlgoPrefetch = false;
    uint8_t algoTag = 0;
    uint8_t chainDepth = 0;
};

using FdipTargetContext = gem5::prefetch::FdipTargetContext;

struct InstPrefetchRequest
{
    ThreadID tid = 0;
    Addr lineVaddr = 0;
    Addr triggerPC = 0;
    FetchTargetId ftqId = 0;
    uint8_t algoTag = 0;
    uint8_t depth = 0;
    bool highPriorityProbe = false;
    bool entryIsControlTarget = false;
};

struct BtbPredecodeRequest
{
    BtbLineAvailableEvent line;
    bool shadowRegions = false;
    bool doHead = false;
    bool doTail = false;
    bool hasAnchor = false;
    Addr anchorPC = 0;
    bool anchorIsControlTarget = false;
};

struct BtbPredecodeResult
{
    std::vector<BranchInfo> branches;
    bool fullyDecoded = false;
    bool missingCrossLineTail = false;
};

#ifdef UNIT_TEST
struct BtbPrefetchStats
#else
struct BtbPrefetchStats : public statistics::Group
#endif
{
    test_stats::Scalar lookupsS1;
    test_stats::Scalar hitsS1;
    test_stats::Scalar lookupsS3;
    test_stats::Scalar hitsS3;
    test_stats::Scalar branchesSuppliedS3;
    test_stats::Scalar linesScanned;
    test_stats::Scalar branchesDecoded;
    test_stats::Scalar branchesAdmitted;
    test_stats::Scalar branchesFilteredOut;
    test_stats::Scalar sideBufferInserts;
    test_stats::Scalar sideBufferEvicts;
    test_stats::Scalar promotionsToMbtb;
    test_stats::Scalar promotionsToUbtb;
    test_stats::Scalar instPrefetchRequests;
    test_stats::Scalar instPrefetchAccepted;
    test_stats::Scalar ftqEarlyRescues;
    test_stats::Scalar bpuProbeStallCycles;
    test_stats::Scalar redundantArrivals;
    test_stats::Scalar chainInits;
    test_stats::Scalar chainSteps;
    test_stats::Scalar backingStoreReads;
    test_stats::Scalar backingStoreWrites;
    test_stats::Scalar backingStoreBranchesTruncated;
    test_stats::Scalar falseBranchesInvalidated;
    test_stats::Scalar demandWaitersDropped;
    test_stats::Scalar storageBytes;
    test_stats::Scalar auxAdaptationBytes;
    uint64_t configuredStorageBytes = 0;
    uint64_t configuredAuxBytes = 0;

    void setConfiguredStorageBytes(uint64_t bytes, uint64_t auxBytes = 0)
    {
        configuredStorageBytes = bytes;
        configuredAuxBytes = auxBytes;
        storageBytes = bytes;
        auxAdaptationBytes = auxBytes;
    }

#ifdef UNIT_TEST
    BtbPrefetchStats() = default;
#else
    explicit BtbPrefetchStats(statistics::Group *parent);
    void resetStats() override;
#endif
};

#ifdef UNIT_TEST
} // namespace test
#endif
} // namespace gem5::branch_prediction::btb_pred

#endif // __CPU_PRED_BTB_PREFETCH_TYPES_HH__
