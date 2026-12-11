/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __MEM_CACHE_PREFETCH_FDIP_TYPES_HH__
#define __MEM_CACHE_PREFETCH_FDIP_TYPES_HH__

#include <cstdint>
#include <vector>

#include "base/types.hh"

namespace gem5
{

namespace prefetch
{

/** KMHv3 RTL TwoPrefetchCase classification for paired FTQ entries. */
enum class FDIPTwoPrefetchCase : uint8_t
{
    Conflict,
    SameLine,
    Overlap1,
    Overlap2,
    Interleave,
    SingleTarget
};

/** Prediction-time subscription, independent of the transport packet. */
struct FdipTargetContext
{
    ThreadID tid = 0;
    uint64_t ftqId = 0;
    uint64_t pathSeq = 0;
    Addr lineVaddr = 0;
    Addr startPC = 0;
    Addr predEndPC = 0;
    Addr branchPC = 0;
    uint8_t branchSize = 0;
    uint8_t asidHash = 0;
    uint16_t fullAsid = 0;
    uint32_t codeEpoch = 0;
    bool predTaken = false;
    bool entryIsControlTarget = true;
};

/** Virtual-address prefetch hint produced by the decoupled FTQ frontend. */
struct FDIPPrefetchHint
{
    ThreadID tid = 0;
    uint64_t ftqId = 0;
    uint64_t generation = 0;
    Addr vaddr = 0;
    Addr pc = 0;
    ContextID contextId = InvalidContextID;
    int32_t priority = 0;
    uint64_t pathSeq = 0;
    std::vector<FdipTargetContext> contexts;
    uint64_t externalId = 0;
    bool highPriorityProbe = false;
    FDIPTwoPrefetchCase twoPrefetchCase = FDIPTwoPrefetchCase::Conflict;
};

struct ExternalInstPrefetchReq
{
    ThreadID tid = 0;
    ContextID contextId = InvalidContextID;
    Addr vaddr = 0;
    Addr pc = 0;
    uint64_t ftqId = 0;
    uint16_t fullAsid = 0;
    uint32_t codeEpoch = 0;
    uint8_t algoTag = 0;
    uint8_t depth = 0;
    bool highPriorityProbe = false;
    bool entryIsControlTarget = false;
};

} // namespace prefetch
} // namespace gem5

#endif // __MEM_CACHE_PREFETCH_FDIP_TYPES_HH__
