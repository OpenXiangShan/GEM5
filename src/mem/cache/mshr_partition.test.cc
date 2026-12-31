/*
 * Copyright (c) 2026 OpenXiangShan
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <gtest/gtest.h>

#include "base/gtest/cur_tick_fake.hh"
#include "mem/cache/mshr_queue.hh"

namespace gem5
{

namespace
{

TEST(MSHRPartitionPolicyTest, EnforcesFourDemandAndTenInstPrefetchEntries)
{
    using Owner = MSHR::AllocationOwner;
    constexpr unsigned demand_limit = 4;
    constexpr unsigned inst_prefetch_limit = 10;

    EXPECT_TRUE(MSHRPartitionPolicy::canAllocate(
        Owner::Demand, MSHRPartitionOccupancy{3, 10}, demand_limit,
        inst_prefetch_limit));
    EXPECT_FALSE(MSHRPartitionPolicy::canAllocate(
        Owner::Demand, MSHRPartitionOccupancy{4, 0}, demand_limit,
        inst_prefetch_limit));

    EXPECT_TRUE(MSHRPartitionPolicy::canAllocate(
        Owner::InstPrefetch, MSHRPartitionOccupancy{4, 9}, demand_limit,
        inst_prefetch_limit));
    EXPECT_FALSE(MSHRPartitionPolicy::canAllocate(
        Owner::InstPrefetch, MSHRPartitionOccupancy{0, 10}, demand_limit,
        inst_prefetch_limit));
}

TEST(MSHRPartitionPolicyTest, SaturationOnlyDefersNewDemandMisses)
{
    using Owner = MSHR::AllocationOwner;
    for (const auto occupancy : {MSHRPartitionOccupancy{4, 9},
                                 MSHRPartitionOccupancy{3, 10},
                                 MSHRPartitionOccupancy{4, 10}}) {
        const bool demand_credit = MSHRPartitionPolicy::canAllocate(
            Owner::Demand, occupancy, 4, 10);
        EXPECT_TRUE(MSHRPartitionPolicy::canService(true, false, demand_credit));
        EXPECT_TRUE(MSHRPartitionPolicy::canService(false, true, demand_credit));
        EXPECT_EQ(MSHRPartitionPolicy::canService(false, false, demand_credit),
                  occupancy.demandOwned < 4);
    }
}

TEST(MSHRPartitionPolicyTest, ZeroLimitDisablesThatPartition)
{
    const MSHRPartitionOccupancy occupancy{100, 100};
    EXPECT_TRUE(MSHRPartitionPolicy::canAllocate(
        MSHR::AllocationOwner::Demand, occupancy, 0, 10));
    EXPECT_TRUE(MSHRPartitionPolicy::canAllocate(
        MSHR::AllocationOwner::InstPrefetch, occupancy, 4, 0));
    EXPECT_FALSE(MSHRPartitionPolicy::canAllocate(
        MSHR::AllocationOwner::Unallocated, occupancy, 0, 0));
}

class MSHRL1IPartitionTest : public testing::Test
{
  protected:
    static constexpr Addr Line = 0x1000;

    GTestTickHandler tick;
    MSHR mshr{"l1i"};
    RequestPtr demandRequest =
        std::make_shared<Request>(Line, 64, Request::INST_FETCH, 0);
    RequestPtr pfRequest = std::make_shared<Request>(
        Line, 64, Request::INST_FETCH | Request::PREFETCH, 0);
    Packet demand{demandRequest, MemCmd::ReadReq};
    Packet pf{pfRequest, MemCmd::HardPFReq};

    void
    SetUp() override
    {
        pfRequest->setXsMetadata(Request::XsMetadata(PF_NONE));
    }

    void
    TearDown() override
    {
        while (mshr.hasTargets()) {
            mshr.popTarget();
        }
        mshr.deallocate();
    }
};

TEST_F(MSHRL1IPartitionTest, PrefetchAllocationThenDemandMergeKeepsOwner)
{
    mshr.allocate(Line, 64, &pf, 0, 0, true);
    ASSERT_TRUE(mshr.allocatedByInstPrefetch());
    ASSERT_FALSE(mshr.hasFromDemand());
    ASSERT_FALSE(mshr.hasDemandTargets());

    mshr.allocateTarget(&demand, 1, 1, true);
    EXPECT_TRUE(mshr.allocatedByInstPrefetch());
    EXPECT_TRUE(mshr.hasFromDemand());
    EXPECT_TRUE(mshr.hasDemandTargets());
    EXPECT_FALSE(mshr.hasSnoopTargets());
    EXPECT_FALSE(mshr.hasDeferredTargets());
}

TEST(MSHRQueueDemandPriorityTest, BoundedDemandBypassPreventsPrefetchStarvation)
{
    GTestTickHandler tick;
    MSHRQueue queue("l1i_mshr", 14, 0, 1, "test");

    auto make_req = [](Addr addr, bool is_pf) {
        const Request::FlagsType flags = is_pf ?
            (Request::INST_FETCH | Request::PREFETCH) : Request::INST_FETCH;
        auto req = std::make_shared<Request>(addr, 64, flags, 0);
        if (is_pf) {
            req->setXsMetadata(Request::XsMetadata(PF_NONE));
        }
        return req;
    };

    RequestPtr pf_req = make_req(0x1000, true);
    Packet pf_pkt(pf_req, MemCmd::HardPFReq);
    MSHR *pf_mshr = queue.allocate(0x1000, 64, &pf_pkt, 0, 0, true);

    std::vector<RequestPtr> d_reqs;
    std::vector<std::unique_ptr<Packet>> d_pkts;
    std::vector<MSHR *> d_mshrs;
    for (unsigned i = 0; i < 5; ++i) {
        Addr addr = 0x2000 + i * 64;
        d_reqs.push_back(make_req(addr, false));
        d_pkts.push_back(std::make_unique<Packet>(d_reqs.back(), MemCmd::ReadReq));
        d_mshrs.push_back(queue.allocate(addr, 64, d_pkts.back().get(), 0, i + 1, true));
    }

    // FIFO order without demand-first selects the older prefetch first.
    EXPECT_EQ(queue.getNext(false), pf_mshr);

    // Demand-first lets up to 4 demand misses bypass the older prefetch.
    for (unsigned i = 0; i < 4; ++i) {
        MSHR *next = queue.getNext(true);
        ASSERT_EQ(next, d_mshrs[i]);
        queue.markInService(next, false);
    }

    // After 4 bypasses, the older prefetch goes next to prevent starvation.
    MSHR *fifth = queue.getNext(true);
    ASSERT_EQ(fifth, pf_mshr);
    queue.markInService(fifth, false);

    // The remaining demand miss is issued next.
    MSHR *sixth = queue.getNext(true);
    ASSERT_EQ(sixth, d_mshrs[4]);
    queue.markInService(sixth, false);

    for (MSHR *entry : d_mshrs) {
        while (entry->hasTargets()) entry->popTarget();
        queue.deallocate(entry);
    }
    while (pf_mshr->hasTargets()) pf_mshr->popTarget();
    queue.deallocate(pf_mshr);
}

TEST(HardPFCommandTest, SplitReadOnlyAndExclusiveSemantics)
{
    GTestTickHandler tick;
    auto mk = [](Request::FlagsType f) {
        auto r = std::make_shared<Request>(0x4000, 64, f, 0);
        r->setXsMetadata(Request::XsMetadata(PF_NONE));
        return r;
    };
    Packet ro(mk(Request::INST_FETCH | Request::PREFETCH), MemCmd::HardPFReq);
    Packet ex(mk(Request::PREFETCH), MemCmd::HardPFExReq);
    Packet resp(ro.req, MemCmd::HardPFResp);
    EXPECT_TRUE(ro.cmd.isHWPrefetch() && ro.isHWPrefetchReq() &&
                ro.mustCheckAbove() && !ro.needsWritable() &&
                !ro.isInvalidate());
    EXPECT_TRUE(ex.cmd.isHWPrefetch() && ex.isHWPrefetchReq() &&
                ex.mustCheckAbove() && ex.needsWritable() &&
                ex.isInvalidate());
    EXPECT_EQ(ro.cmd.responseCommand(), MemCmd::HardPFResp);
    EXPECT_EQ(ex.cmd.responseCommand(), MemCmd::HardPFResp);
    EXPECT_FALSE(resp.isHWPrefetchReq() || resp.mustCheckAbove());
    MSHR ex_mshr("l1d_ex");
    ex_mshr.allocate(0x4000, 64, &ex, 0, 0, true);
    ex_mshr.markInService(false);
    EXPECT_TRUE(ex_mshr.hasFromPref() && ex_mshr.needsWritable() &&
                ex_mshr.isPendingModified());
    while (ex_mshr.hasTargets()) ex_mshr.popTarget();
    ex_mshr.deallocate();
}

TEST(MSHRServiceableTargetsTest, ReadRespWithInvalidatePrefetchHead)
{
    GTestTickHandler tick;
    auto mk = [](Request::FlagsType f) {
        return std::make_shared<Request>(0x5000, 64, f, 0);
    };
    for (const bool with_snoop : {false, true}) {
        MSHR mshr("l1i_rwi");
        auto pf_req = mk(Request::INST_FETCH | Request::PREFETCH);
        pf_req->setXsMetadata(Request::XsMetadata(PF_NONE));
        Packet pf_pkt(pf_req, MemCmd::HardPFReq);
        Packet demand_pkt(mk(Request::INST_FETCH), MemCmd::ReadReq);
        Packet rwi(mk(0), MemCmd::ReadRespWithInvalidate);
        mshr.allocate(0x5000, 64, &pf_pkt, 0, 0, true);
        mshr.allocateTarget(&demand_pkt, 1, 1, true);
        mshr.markInService(false);
        EXPECT_TRUE(mshr.hasFromPref() && !mshr.needsWritable() &&
                    !mshr.isPendingModified());
        if (with_snoop) {
            Packet snoop(mk(0), MemCmd::ReadExReq);
            EXPECT_FALSE(mshr.handleSnoop(&snoop, 2));
            ASSERT_TRUE(mshr.hasSnoopTargets());
        }
        auto copied = mshr.copyServiceableTargets(&rwi);
        ASSERT_EQ(copied.size(), with_snoop ? 2U : 1U);
        EXPECT_TRUE(copied.front().source == MSHR::Target::FromPrefetcher &&
                    copied.front().pkt == &pf_pkt && copied.hasFromPref &&
                    !copied.hasFromCPU);
        if (with_snoop) {
            EXPECT_TRUE(copied.back().source == MSHR::Target::FromSnoop &&
                        copied.back().pkt != &pf_pkt &&
                        copied.back().pkt != &demand_pkt);
        }
        EXPECT_EQ(mshr.getNumTargets(), with_snoop ? 3 : 2);
        auto extracted = mshr.extractServiceableTargets(&rwi);
        ASSERT_EQ(extracted.size(), with_snoop ? 2U : 1U);
        EXPECT_TRUE(extracted.front().source == MSHR::Target::FromPrefetcher &&
                    extracted.front().pkt == &pf_pkt);
        if (with_snoop) {
            EXPECT_TRUE(extracted.back().source == MSHR::Target::FromSnoop &&
                        extracted.back().pkt == copied.back().pkt);
            delete extracted.back().pkt;
        }
        ASSERT_EQ(mshr.getNumTargets(), 1);
        EXPECT_EQ(mshr.getTarget()->pkt, &demand_pkt);
        mshr.popTarget();
        EXPECT_TRUE(mshr.copyServiceableTargets(&rwi).empty());
        mshr.deallocate();
    }
}

} // namespace
} // namespace gem5
