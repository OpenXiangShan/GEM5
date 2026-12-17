/*
 * Copyright (c) 2026 Institute of Computing Technology, Chinese Academy of
 * Sciences. All rights reserved.
 */

#ifndef __CPU_O3_FRONTEND_TOPDOWN_HH__
#define __CPU_O3_FRONTEND_TOPDOWN_HH__

#include <algorithm>
#include <cstdint>
#include <vector>

#include "base/types.hh"
#include "cpu/o3/comm.hh"

namespace gem5
{
namespace o3
{

/**
 * RTL-aligned Stage-3 BPU prediction source kinds (mirrors Bpu.scala:701-708).
 */
enum class RtlS3PredSource : uint8_t
{
    Fallthrough = 0,
    Mbtb,
    Tage,
    Sc,
    Ittage,
    Ras,
};

/**
 * Inputs required to evaluate KMHv3 RTL BlameBpuSource (Bundles.scala:339-433)
 * and Ftq.scala:563-595 redirect TopDown attribution.
 */
struct RtlControlBlameInput
{
    bool fromPredecode{false};
    bool hasFtqTarget{false};
    bool isMatchInMbtb{false};
    bool matchBranchUseSc{false};
    RtlS3PredSource s3Source{RtlS3PredSource::Fallthrough};
    bool predTaken{false};
    Addr predEndPos{0};
    Addr actualEndPos{0};
    bool actualTaken{false};
    bool actualIsCond{false};
    bool actualIsReturn{false};
    bool actualIsIndirect{false};
};

/**
 * Attribute a control-flow redirect to one of the five RTL BpuMissBubble leaves
 * (BTB, TAGE, SC, ITTAGE, RAS) following Bundles.scala:348-432 and Ftq.scala.
 */
inline StallReason
classifyRtlControlRedirectBlame(const RtlControlBlameInput &in)
{
    if (in.fromPredecode) {
        return in.actualIsReturn ? StallReason::RASMissBubble :
                                   StallReason::BTBMissBubble;
    }

    if (!in.hasFtqTarget || !in.isMatchInMbtb) {
        return StallReason::BTBMissBubble;
    }

    if (in.s3Source == RtlS3PredSource::Sc ||
        in.s3Source == RtlS3PredSource::Tage) {
        const StallReason s3_dir_blame =
            (in.s3Source == RtlS3PredSource::Sc) ?
                StallReason::SCMissBubble :
                StallReason::TAGEMissBubble;
        if (in.actualIsCond) {
            if (in.actualEndPos < in.predEndPos) {
                return in.matchBranchUseSc ? StallReason::SCMissBubble :
                                             StallReason::TAGEMissBubble;
            }
            if (in.actualEndPos == in.predEndPos) {
                return (in.actualTaken != in.predTaken) ?
                           s3_dir_blame :
                           StallReason::BTBMissBubble;
            }
            return s3_dir_blame;
        }
        return (in.actualEndPos <= in.predEndPos) ?
                   StallReason::BTBMissBubble :
                   s3_dir_blame;
    }

    if (in.s3Source == RtlS3PredSource::Ras ||
        in.s3Source == RtlS3PredSource::Ittage ||
        in.s3Source == RtlS3PredSource::Mbtb) {
        if (in.actualIsCond) {
            if (in.actualEndPos < in.predEndPos) {
                return in.matchBranchUseSc ? StallReason::SCMissBubble :
                                             StallReason::TAGEMissBubble;
            }
            return StallReason::BTBMissBubble;
        }
        if (in.actualIsReturn) {
            if (in.actualEndPos == in.predEndPos &&
                in.s3Source == RtlS3PredSource::Ras) {
                return StallReason::RASMissBubble;
            }
            return StallReason::BTBMissBubble;
        }
        if (in.actualIsIndirect) {
            if (in.actualEndPos == in.predEndPos &&
                (in.s3Source == RtlS3PredSource::Ittage ||
                 in.s3Source == RtlS3PredSource::Mbtb)) {
                return StallReason::ITTAGEMissBubble;
            }
            return StallReason::BTBMissBubble;
        }
        return StallReason::BTBMissBubble;
    }

    // S3 Fallthrough
    if (in.actualIsCond) {
        return in.matchBranchUseSc ? StallReason::SCMissBubble :
                                     StallReason::TAGEMissBubble;
    }
    return StallReason::BTBMissBubble;
}

/**
 * Attribute a non-control backend redirect's frontend refill bubbles
 * (mirrors Ftq.scala:566-582 MemVioRedirectBubble vs OtherRedirectBubble).
 */
inline StallReason
classifyNonControlRedirectBubble(SquashCause cause, bool is_deferred_mdp)
{
    if (cause == SquashCause::MemOrderViolation || is_deferred_mdp) {
        return StallReason::MemVioRedirectBubble;
    }
    return StallReason::OtherRedirectBubble;
}

/**
 * Per-cycle Fetch state snapshot when 0 instructions are delivered to Decode
 * while Decode itself is not blocking Fetch.
 */
struct FetchEmptyStallInput
{
    bool isSquashing{false};
    bool tracePenaltyStalled{false};
    bool vtypeStalled{false};
    bool isTrapPending{false};
    bool hasPendingInterrupt{false};
    bool waitingTlb{false};
    bool waitingCacheRetry{false};
    bool sharedCachePortBlocked{false};
    bool waitingCacheResponse{false};
    bool cacheMissElapsed{false};
    bool waitingFtq{false};
    bool consumedOverrideBubble{false};
    bool blockedForBpuUpdate{false};
    bool ftqFull{false};
    bool awaitingPostOverride{false};
    bool awaitingPostRedirect{false};
    StallReason latchedRedirectReason{StallReason::OtherFetchStall};
    StallReason tracePenaltyReason{StallReason::OtherFetchStall};
};

/**
 * Classify an unblocked 0-instruction Fetch cycle into RTL-aligned TopDown
 * reasons without leaking multi-cycle cache/ITLB waits or FTQ override bubbles
 * into OtherFetchStall, and without misclassifying 1-cycle L1I hit transits as
 * IcacheStall (mirrors ICacheMainPipe.scala:586-620 & Ftq.scala:597-613).
 */
inline StallReason
classifyFetchEmptyStall(const FetchEmptyStallInput &in)
{
    if (in.isSquashing) {
        return in.latchedRedirectReason;
    }
    if (in.tracePenaltyStalled) {
        return in.tracePenaltyReason != StallReason::OtherFetchStall ?
                   in.tracePenaltyReason :
                   in.latchedRedirectReason;
    }
    if (in.vtypeStalled) {
        return StallReason::VTypeResumeStall;
    }
    if (in.isTrapPending) {
        return StallReason::TrapStall;
    }
    if (in.hasPendingInterrupt) {
        return StallReason::IntStall;
    }
    if (in.consumedOverrideBubble) {
        return StallReason::OverrideBubble;
    }
    if (in.waitingTlb) {
        return StallReason::ITlbStall;
    }
    if (in.waitingCacheResponse && in.cacheMissElapsed) {
        return StallReason::IcacheStall;
    }
    if (in.waitingCacheRetry) {
        return StallReason::ICacheStructualConflict;
    }
    if (in.waitingFtq) {
        if (in.ftqFull) {
            return StallReason::FtqFullStall;
        }
        if (in.blockedForBpuUpdate) {
            return StallReason::FtqUpdateBubble;
        }
        if (in.awaitingPostOverride) {
            return StallReason::OverrideBubble;
        }
        if (in.awaitingPostRedirect) {
            return in.latchedRedirectReason;
        }
        return StallReason::FTQBubble;
    }
    if (in.waitingCacheResponse) {
        // Cycle-0 L1I SRAM hit pipeline transit (perf_s1PendingMiss is clear).
        if (in.awaitingPostOverride) {
            return StallReason::OverrideBubble;
        }
        if (in.awaitingPostRedirect) {
            return in.latchedRedirectReason;
        }
        return StallReason::FetchFragStall;
    }
    if (in.sharedCachePortBlocked) {
        return StallReason::ICacheStructualConflict;
    }
    if (in.awaitingPostOverride) {
        return StallReason::OverrideBubble;
    }
    if (in.awaitingPostRedirect) {
        return in.latchedRedirectReason;
    }
    return StallReason::OtherFetchStall;
}

/**
 * Clear redirect/override stall latches once a dispatch batch delivers at least
 * one post-redirect instruction. Older entries restored into fetchQueue by
 * handlePredecodeFault() drain first without clearing awaiting_post_redirect.
 */
inline void
consumeDecodedFetchBatch(unsigned insts_to_decode,
                         unsigned &preserved_pre_redirect_insts,
                         bool &awaiting_post_redirect,
                         bool &awaiting_post_override)
{
    if (insts_to_decode == 0) {
        return;
    }
    if (insts_to_decode > preserved_pre_redirect_insts) {
        preserved_pre_redirect_insts = 0;
        awaiting_post_redirect = false;
        awaiting_post_override = false;
    } else {
        preserved_pre_redirect_insts -= insts_to_decode;
    }
}

/**
 * Propagate upstream per-lane stall reasons across an empty stage (0 output
 * instructions and not locally blocked), replacing any residual NoStall slot
 * with fallback_reason so empty stages never synthesize fake NoStall slots.
 */
inline void
propagateEmptyStageLanes(std::vector<StallReason> &dst,
                         unsigned width,
                         const std::vector<StallReason> &upstream,
                         StallReason fallback_reason)
{
    dst.resize(width, fallback_reason);
    for (unsigned lane = 0; lane < width; ++lane) {
        const StallReason r =
            (lane < upstream.size()) ? upstream[lane] : fallback_reason;
        dst[lane] = (r == StallReason::NoStall) ? fallback_reason : r;
    }
}

/**
 * Fill Decode output stall lanes [0, width):
 * - [0, emitted): NoStall
 * - [emitted, min(width, emitted + fused)): FusionBubble (CtrlBlock.scala:772)
 * - remaining tail lanes: tail_reason (or upstream non-NoStall when emitted==0)
 */
inline void
fillDecodeCompactionLanes(std::vector<StallReason> &dst,
                          unsigned width,
                          unsigned emitted,
                          unsigned fused,
                          StallReason tail_reason,
                          const std::vector<StallReason> &from_fetch,
                          bool propagate_fetch_when_empty)
{
    if (emitted == 0 && propagate_fetch_when_empty) {
        propagateEmptyStageLanes(dst, width, from_fetch, tail_reason);
        return;
    }

    dst.assign(width, StallReason::NoStall);
    const unsigned fusion_end =
        std::min<unsigned>(width, emitted + fused);
    for (unsigned lane = emitted; lane < fusion_end; ++lane) {
        dst[lane] = StallReason::FusionBubble;
    }
    const StallReason safe_tail =
        (tail_reason == StallReason::NoStall) ?
            StallReason::FetchFragStall :
            tail_reason;
    for (unsigned lane = fusion_end; lane < width; ++lane) {
        if (propagate_fetch_when_empty && lane < from_fetch.size() &&
            from_fetch[lane] != StallReason::NoStall) {
            dst[lane] = from_fetch[lane];
        } else {
            dst[lane] = safe_tail;
        }
    }
}

} // namespace o3
} // namespace gem5

#endif // __CPU_O3_FRONTEND_TOPDOWN_HH__
