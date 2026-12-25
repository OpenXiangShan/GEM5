/*
 * Copyright (c) 2026 The Regents of The University of Michigan
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the disclaimer; redistributions in
 * binary form must reproduce the above copyright notice, this list of
 * conditions and the disclaimer in the documentation and/or other materials
 * provided with the distribution; neither the name of the copyright holders
 * nor the names of any contributors may be used to endorse or promote
 * products derived from this software without specific written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef __CPU_O3_TRACE_TRACE_META_GUARD_HH__
#define __CPU_O3_TRACE_TRACE_META_GUARD_HH__

#include <algorithm>
#include <cstdint>

namespace gem5
{
namespace o3
{

/**
 * Pure decision functions for the commit-side trace metadata cleanup
 * window (TraceFetch::cleanupTraceMetadataOnCommit).
 *
 * Extracted as a shared header so the unit tests anchor the production
 * logic itself instead of a mirrored copy (guards commit e87d6b5db4,
 * "cpu-o3: Anchor trace metadata cleanup guard on commit").
 */
namespace TraceMetaGuard
{

/**
 * Retention window behind the guard anchor.
 *
 * Backend squashes can anchor on instructions far behind the current
 * frontier: a branch resolution, deferred MDP violation, or order
 * violation squash can reference an instruction that committed hundreds
 * of sequence numbers ago (wrong-path supplies inflate the seqNum
 * distance without occupying ROB entries; observed gaps exceed 600).
 * The guard counts dynamic sequence numbers. Reader history uses the
 * same capacity but counts trace records, excluding wrong-path fetches.
 */
constexpr uint64_t TRACE_META_GUARD = 4096;

/**
 * A pending squash can still need the committed predecessor and the
 * load to replay after the backend has removed younger instructions.
 * New wrong-path fetches can put both live anchors more than a guard
 * window ahead, so always include the commit boundary.
 */
inline uint64_t
computeMetaKeepMin(uint64_t oldest_inflight,
                   uint64_t wrong_path_boundary,
                   uint64_t last_committed)
{
    return std::min({oldest_inflight, wrong_path_boundary, last_committed});
}

/**
 * Convert the anchor into the seqNum threshold below which metadata
 * entries may be erased (entries strictly below the threshold are
 * victims). Never underflows: an anchor within the guard window keeps
 * everything (threshold 0).
 */
inline uint64_t
computeSafeThreshold(uint64_t keep_min, uint64_t guard = TRACE_META_GUARD)
{
    return (keep_min > guard) ? (keep_min - guard) : 0;
}

} // namespace TraceMetaGuard
} // namespace o3
} // namespace gem5

#endif // __CPU_O3_TRACE_TRACE_META_GUARD_HH__
