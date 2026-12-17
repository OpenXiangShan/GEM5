/*
 * Copyright (c) 2026 Institute of Computing Technology, Chinese Academy of
 * Sciences. All rights reserved.
 */

#include <gtest/gtest.h>

#include "cpu/o3/demand_fetch_request.hh"
#include "cpu/o3/frontend_topdown.hh"
#include "sim/cur_tick.hh"

namespace gem5
{
namespace o3
{
namespace
{

RequestPtr
makeDemandLineRequest(Addr addr, unsigned size)
{
    static thread_local Tick tick = 0;
    auto *previous = Gem5Internal::_curTickPtr;
    Gem5Internal::_curTickPtr = &tick;
    auto req = std::make_shared<Request>(addr, size, 0, 0);
    Gem5Internal::_curTickPtr = previous;
    return req;
}

TEST(FrontendTopDownTest, BlameMbtbWhenNotMatchedInMbtb)
{
    RtlControlBlameInput in;
    in.hasFtqTarget = true;
    in.isMatchInMbtb = false;
    in.actualIsCond = true;
    in.actualTaken = true;
    in.s3Source = RtlS3PredSource::Fallthrough;
    EXPECT_EQ(classifyRtlControlRedirectBlame(in), StallReason::BTBMissBubble);
}

TEST(FrontendTopDownTest, BlameTageOrScOnFallthroughCondHitInMbtb)
{
    RtlControlBlameInput in;
    in.hasFtqTarget = true;
    in.isMatchInMbtb = true;
    in.s3Source = RtlS3PredSource::Fallthrough;
    in.predTaken = false;
    in.actualIsCond = true;
    in.actualTaken = true;

    in.matchBranchUseSc = false;
    EXPECT_EQ(classifyRtlControlRedirectBlame(in),
              StallReason::TAGEMissBubble);

    in.matchBranchUseSc = true;
    EXPECT_EQ(classifyRtlControlRedirectBlame(in), StallReason::SCMissBubble);
}

TEST(FrontendTopDownTest, BlameDirectionVsTargetOnPredictedCondBranch)
{
    RtlControlBlameInput in;
    in.hasFtqTarget = true;
    in.isMatchInMbtb = true;
    in.s3Source = RtlS3PredSource::Sc;
    in.predTaken = true;
    in.predEndPos = 0x1010;
    in.actualEndPos = 0x1010;
    in.actualIsCond = true;

    // Direction misprediction blames active direction provider (SC).
    in.actualTaken = false;
    EXPECT_EQ(classifyRtlControlRedirectBlame(in), StallReason::SCMissBubble);

    // Taken target mismatch with right direction blames BTB.
    in.actualTaken = true;
    EXPECT_EQ(classifyRtlControlRedirectBlame(in), StallReason::BTBMissBubble);
}

TEST(FrontendTopDownTest, BlameEarlierMissedCondBeforePredictedJump)
{
    RtlControlBlameInput in;
    in.hasFtqTarget = true;
    in.isMatchInMbtb = true;
    in.s3Source = RtlS3PredSource::Ras;
    in.predTaken = true;
    in.predEndPos = 0x2018;
    in.actualEndPos = 0x2008;
    in.actualIsCond = true;
    in.actualTaken = true;

    in.matchBranchUseSc = false;
    EXPECT_EQ(classifyRtlControlRedirectBlame(in),
              StallReason::TAGEMissBubble);

    in.matchBranchUseSc = true;
    EXPECT_EQ(classifyRtlControlRedirectBlame(in), StallReason::SCMissBubble);
}

TEST(FrontendTopDownTest, BlameIttageAndRasOnIndirectAndReturnTargets)
{
    RtlControlBlameInput indirect_in;
    indirect_in.hasFtqTarget = true;
    indirect_in.isMatchInMbtb = true;
    indirect_in.predTaken = true;
    indirect_in.predEndPos = 0x300c;
    indirect_in.actualEndPos = 0x300c;
    indirect_in.actualIsIndirect = true;
    indirect_in.actualTaken = true;

    // Both ITTAGE hit and mBTB base-target fallback blame ITTAGE per RTL.
    indirect_in.s3Source = RtlS3PredSource::Ittage;
    EXPECT_EQ(classifyRtlControlRedirectBlame(indirect_in),
              StallReason::ITTAGEMissBubble);
    indirect_in.s3Source = RtlS3PredSource::Mbtb;
    EXPECT_EQ(classifyRtlControlRedirectBlame(indirect_in),
              StallReason::ITTAGEMissBubble);

    RtlControlBlameInput ret_in = indirect_in;
    ret_in.actualIsIndirect = true;
    ret_in.actualIsReturn = true;
    ret_in.s3Source = RtlS3PredSource::Ras;
    EXPECT_EQ(classifyRtlControlRedirectBlame(ret_in),
              StallReason::RASMissBubble);

    // Predecode redirects distinguish return vs non-return.
    ret_in.fromPredecode = true;
    EXPECT_EQ(classifyRtlControlRedirectBlame(ret_in),
              StallReason::RASMissBubble);
    ret_in.actualIsReturn = false;
    EXPECT_EQ(classifyRtlControlRedirectBlame(ret_in),
              StallReason::BTBMissBubble);
}

TEST(FrontendTopDownTest, FetchEmptyStallDistinguishesHitTransitFromCacheMiss)
{
    FetchEmptyStallInput in;
    in.waitingCacheResponse = true;
    in.awaitingPostRedirect = true;
    in.latchedRedirectReason = StallReason::TAGEMissBubble;

    // Cycle-0 L1I hit transit preserves redirect refill attribution.
    in.cacheMissElapsed = false;
    EXPECT_EQ(classifyFetchEmptyStall(in), StallReason::TAGEMissBubble);

    // Multi-cycle L1I pending miss switches to IcacheStall on cycle 1+.
    in.cacheMissElapsed = true;
    EXPECT_EQ(classifyFetchEmptyStall(in), StallReason::IcacheStall);
}

TEST(FrontendTopDownTest, FetchEmptyStallPreservesOverrideTlbAndPortConflict)
{
    FetchEmptyStallInput ov;
    ov.waitingFtq = true;
    ov.consumedOverrideBubble = true;
    EXPECT_EQ(classifyFetchEmptyStall(ov), StallReason::OverrideBubble);

    // Cycle-0 L1I hit transit right after override bubble also keeps Override.
    FetchEmptyStallInput post_ov;
    post_ov.waitingCacheResponse = true;
    post_ov.cacheMissElapsed = false;
    post_ov.awaitingPostOverride = true;
    EXPECT_EQ(classifyFetchEmptyStall(post_ov), StallReason::OverrideBubble);

    FetchEmptyStallInput tlb;
    tlb.waitingTlb = true;
    EXPECT_EQ(classifyFetchEmptyStall(tlb), StallReason::ITlbStall);

    FetchEmptyStallInput conflict;
    conflict.waitingCacheRetry = true;
    EXPECT_EQ(classifyFetchEmptyStall(conflict),
              StallReason::ICacheStructualConflict);

    FetchEmptyStallInput ftq_full;
    ftq_full.waitingFtq = true;
    ftq_full.ftqFull = true;
    EXPECT_EQ(classifyFetchEmptyStall(ftq_full), StallReason::FtqFullStall);

    FetchEmptyStallInput ftq_upd;
    ftq_upd.waitingFtq = true;
    ftq_upd.blockedForBpuUpdate = true;
    EXPECT_EQ(classifyFetchEmptyStall(ftq_upd), StallReason::FtqUpdateBubble);
}

TEST(FrontendTopDownTest, DecodeFusionAndEmptyStagePropagationAvoidFakeNoStall)
{
    std::vector<StallReason> decode_lanes;
    std::vector<StallReason> from_fetch(8, StallReason::NoStall);

    // 8 raw instructions fused 1 pair -> 7 emitted uops + 1 FusionBubble.
    fillDecodeCompactionLanes(
        decode_lanes, 8, /*emitted=*/7, /*fused=*/1,
        StallReason::FetchFragStall, from_fetch, false);
    for (unsigned i = 0; i < 7; ++i) {
        EXPECT_EQ(decode_lanes[i], StallReason::NoStall);
    }
    EXPECT_EQ(decode_lanes[7], StallReason::FusionBubble);

    // Empty Rename/IEW propagates upstream bubbles and never emits NoStall.
    std::vector<StallReason> upstream = {
        StallReason::OverrideBubble, StallReason::OverrideBubble,
        StallReason::NoStall,        StallReason::IcacheStall,
        StallReason::IcacheStall,    StallReason::IcacheStall,
        StallReason::IcacheStall,    StallReason::IcacheStall,
    };
    std::vector<StallReason> rename_lanes;
    propagateEmptyStageLanes(
        rename_lanes, 8, upstream, StallReason::OtherFetchStall);
    EXPECT_EQ(rename_lanes[0], StallReason::OverrideBubble);
    EXPECT_EQ(rename_lanes[2], StallReason::OtherFetchStall);
    EXPECT_EQ(rename_lanes[3], StallReason::IcacheStall);
}

TEST(FrontendTopDownTest, OverrideOutranksPendingCacheMissAndTracePenaltyPreservesBlame)
{
    // Mirrors ICacheMainPipe.scala:615 where s1FlushFromBpu (override) takes
    // precedence over perf_s1PendingMiss (multi-cycle cache wait).
    FetchEmptyStallInput in;
    in.waitingCacheResponse = true;
    in.cacheMissElapsed = true;
    in.consumedOverrideBubble = true;
    EXPECT_EQ(classifyFetchEmptyStall(in), StallReason::OverrideBubble);

    FetchEmptyStallInput trace_in;
    trace_in.tracePenaltyStalled = true;
    trace_in.waitingFtq = true;
    trace_in.latchedRedirectReason = StallReason::SCMissBubble;
    EXPECT_EQ(classifyFetchEmptyStall(trace_in), StallReason::SCMissBubble);
}

TEST(FrontendTopDownTest, PopAndPushCoroutineJalrBlamesIttageNotRas)
{
    // Mirrors RTL BranchAttribute.RasAction.PopAndPush: actualIsReturn is false
    // (only pure Pop sets attr.isReturn) while actualIsIndirect is true, and S3
    // source falls back to Mbtb, so target mispredict blames ITTAGEMissBubble.
    RtlControlBlameInput in;
    in.hasFtqTarget = true;
    in.isMatchInMbtb = true;
    in.s3Source = RtlS3PredSource::Mbtb;
    in.predTaken = true;
    in.predEndPos = 0x80003010;
    in.actualEndPos = 0x80003010;
    in.actualTaken = true;
    in.actualIsReturn = false;
    in.actualIsIndirect = true;
    EXPECT_EQ(
        classifyRtlControlRedirectBlame(in), StallReason::ITTAGEMissBubble);

    // Predecode redirect for a PopAndPush coroutine jalr also clears
    // actualIsReturn and blames BTB rather than RAS (Bundles.scala:57-58).
    in.fromPredecode = true;
    EXPECT_EQ(classifyRtlControlRedirectBlame(in), StallReason::BTBMissBubble);
}

TEST(FrontendTopDownTest,
     TraceFixedPenaltyUpdatesBlameAcrossConsecutiveMispredicts)
{
    // First mispredict in fixed-penalty trace mode (no prior redirect squash):
    // latchedRedirectReason is still OtherFetchStall, so tracePenaltyReason
    // must supply the exact RAS blame rather than OtherFetchStall.
    RtlControlBlameInput ras_mispred;
    ras_mispred.hasFtqTarget = true;
    ras_mispred.isMatchInMbtb = true;
    ras_mispred.s3Source = RtlS3PredSource::Ras;
    ras_mispred.predTaken = true;
    ras_mispred.predEndPos = 0x4004;
    ras_mispred.actualEndPos = 0x4004;
    ras_mispred.actualTaken = true;
    ras_mispred.actualIsReturn = true;
    ras_mispred.actualIsIndirect = true;
    const StallReason first_blame =
        classifyRtlControlRedirectBlame(ras_mispred);
    EXPECT_EQ(first_blame, StallReason::RASMissBubble);

    FetchEmptyStallInput first_stall;
    first_stall.tracePenaltyStalled = true;
    first_stall.tracePenaltyReason = first_blame;
    EXPECT_EQ(classifyFetchEmptyStall(first_stall),
              StallReason::RASMissBubble);

    // Second consecutive mispredict of a different kind (conditional branch
    // via SC, then TAGE) must update tracePenaltyReason cleanly even if an
    // earlier latchedRedirectReason still holds RASMissBubble.
    RtlControlBlameInput cond_mispred;
    cond_mispred.hasFtqTarget = true;
    cond_mispred.isMatchInMbtb = true;
    cond_mispred.s3Source = RtlS3PredSource::Fallthrough;
    cond_mispred.predTaken = false;
    cond_mispred.actualIsCond = true;
    cond_mispred.actualTaken = true;

    cond_mispred.matchBranchUseSc = true;
    const StallReason sc_blame = classifyRtlControlRedirectBlame(cond_mispred);
    EXPECT_EQ(sc_blame, StallReason::SCMissBubble);

    FetchEmptyStallInput second_stall;
    second_stall.tracePenaltyStalled = true;
    second_stall.latchedRedirectReason = StallReason::RASMissBubble;
    second_stall.tracePenaltyReason = sc_blame;
    EXPECT_EQ(classifyFetchEmptyStall(second_stall),
              StallReason::SCMissBubble);

    cond_mispred.matchBranchUseSc = false;
    second_stall.tracePenaltyReason =
        classifyRtlControlRedirectBlame(cond_mispred);
    EXPECT_EQ(classifyFetchEmptyStall(second_stall),
              StallReason::TAGEMissBubble);
}

TEST(FrontendTopDownTest, CrossLineMissNotMaskedBySecondLineRetry)
{
    DemandFetchRequest group;
    auto line0_req = makeDemandLineRequest(0x1030, 16);
    auto line1_req = makeDemandLineRequest(0x1040, 32);
    group.add(line0_req);
    group.add(line1_req);

    // Tick 100: line 0 enters L1I; line 1 is rejected for retry.
    auto *line0 = group.find(line0_req);
    auto *line1 = group.find(line1_req);
    line0->status = CacheWaitResponse;
    line0->sentTick = 100;
    line1->status = CacheWaitRetry;
    line1->sentTick = MaxTick;

    auto classify_at = [&](Tick now) {
        FetchEmptyStallInput in;
        in.waitingTlb = group.hasPendingStatus(TlbWait);
        in.waitingCacheRetry = group.hasPendingStatus(CacheWaitRetry);
        in.waitingCacheResponse = group.hasPendingStatus(CacheWaitResponse);
        in.cacheMissElapsed = group.hasElapsedCacheMiss(now);
        return classifyFetchEmptyStall(in);
    };

    // Cycle 0: line 0 has not missed yet; line 1 conflict is visible.
    EXPECT_EQ(classify_at(100), StallReason::ICacheStructualConflict);

    // Cycle 1: line 0 is now an elapsed L1I miss; line 1 retry must not mask
    // the active L1I miss wait.
    EXPECT_EQ(classify_at(101), StallReason::IcacheStall);

    // Cycle 2: line 1 retries and enters L1I with sentTick=102; line 0 is
    // still waiting since tick 100, so elapsed miss wait must be preserved.
    line1->status = CacheWaitResponse;
    line1->sentTick = 102;
    EXPECT_EQ(classify_at(102), StallReason::IcacheStall);

    // Once line 0 completes on tick 102, line 1 is on cycle-0 hit transit
    // until tick 103.
    line0->status = AccessComplete;
    EXPECT_EQ(classify_at(102), StallReason::FetchFragStall);
    EXPECT_EQ(classify_at(103), StallReason::IcacheStall);
}

TEST(FrontendTopDownTest, SmtOtherThreadRetryDoesNotOverrideOwnMissOrFtqStall)
{
    // Another SMT thread holds retryPkt (sharedCachePortBlocked=true), while
    // this thread has no CacheWaitRetry fragment of its own.
    FetchEmptyStallInput own_miss;
    own_miss.waitingCacheResponse = true;
    own_miss.cacheMissElapsed = true;
    own_miss.sharedCachePortBlocked = true;
    EXPECT_EQ(classifyFetchEmptyStall(own_miss), StallReason::IcacheStall);

    FetchEmptyStallInput own_hit_transit;
    own_hit_transit.waitingCacheResponse = true;
    own_hit_transit.cacheMissElapsed = false;
    own_hit_transit.awaitingPostRedirect = true;
    own_hit_transit.latchedRedirectReason = StallReason::TAGEMissBubble;
    own_hit_transit.sharedCachePortBlocked = true;
    EXPECT_EQ(classifyFetchEmptyStall(own_hit_transit),
              StallReason::TAGEMissBubble);

    FetchEmptyStallInput own_ftq_wait;
    own_ftq_wait.waitingFtq = true;
    own_ftq_wait.awaitingPostOverride = true;
    own_ftq_wait.sharedCachePortBlocked = true;
    EXPECT_EQ(classifyFetchEmptyStall(own_ftq_wait),
              StallReason::OverrideBubble);

    // Only when this thread is idle in cache with a ready FTQ entry does the
    // other thread's shared port block classify as ICacheStructualConflict.
    FetchEmptyStallInput blocked_new_req;
    blocked_new_req.sharedCachePortBlocked = true;
    EXPECT_EQ(classifyFetchEmptyStall(blocked_new_req),
              StallReason::ICacheStructualConflict);
}

TEST(FrontendTopDownTest, PredecodePreservedDrainKeepsRedirectBlameUntilRefill)
{
    unsigned preserved = 3;
    bool awaiting_redirect = true;
    bool awaiting_override = false;

    FetchEmptyStallInput refill_wait;
    refill_wait.waitingFtq = true;
    refill_wait.latchedRedirectReason = StallReason::BTBMissBubble;

    // Draining the first 2 preserved pre-redirect entries keeps the latch.
    consumeDecodedFetchBatch(
        2, preserved, awaiting_redirect, awaiting_override);
    EXPECT_EQ(preserved, 1U);
    EXPECT_TRUE(awaiting_redirect);

    // Zero-instruction cycles leave preserved count and latch untouched.
    consumeDecodedFetchBatch(
        0, preserved, awaiting_redirect, awaiting_override);
    EXPECT_EQ(preserved, 1U);
    EXPECT_TRUE(awaiting_redirect);

    // Draining the last preserved entry still must not clear the latch.
    consumeDecodedFetchBatch(
        1, preserved, awaiting_redirect, awaiting_override);
    EXPECT_EQ(preserved, 0U);
    EXPECT_TRUE(awaiting_redirect);

    // Subsequent empty refill cycles continue blaming the predecode redirect.
    refill_wait.awaitingPostRedirect = awaiting_redirect;
    EXPECT_EQ(
        classifyFetchEmptyStall(refill_wait), StallReason::BTBMissBubble);

    // A later post-redirect instruction batch clears the latch.
    consumeDecodedFetchBatch(
        1, preserved, awaiting_redirect, awaiting_override);
    EXPECT_FALSE(awaiting_redirect);

    refill_wait.awaitingPostRedirect = awaiting_redirect;
    EXPECT_EQ(classifyFetchEmptyStall(refill_wait), StallReason::FTQBubble);

    // Mixed batch with preserved and post-redirect entries also clears it.
    preserved = 2;
    awaiting_redirect = true;
    consumeDecodedFetchBatch(
        3, preserved, awaiting_redirect, awaiting_override);
    EXPECT_EQ(preserved, 0U);
    EXPECT_FALSE(awaiting_redirect);
}

} // namespace
} // namespace o3
} // namespace gem5
