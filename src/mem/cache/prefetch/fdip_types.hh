/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __MEM_CACHE_PREFETCH_FDIP_TYPES_HH__
#define __MEM_CACHE_PREFETCH_FDIP_TYPES_HH__

#include <cstdint>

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
    FDIPTwoPrefetchCase twoPrefetchCase = FDIPTwoPrefetchCase::Conflict;
};

} // namespace prefetch
} // namespace gem5

#endif // __MEM_CACHE_PREFETCH_FDIP_TYPES_HH__
