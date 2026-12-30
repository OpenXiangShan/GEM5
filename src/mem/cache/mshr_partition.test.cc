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

class MSHRDemandQuotaTest : public testing::Test
{
  protected:
    static constexpr Addr Line = 0x1000;

    GTestTickHandler tick;
    MSHRQueue queue{"l1d", 2, 0, 0, "test", 1};
    RequestPtr first = std::make_shared<Request>(Line, 64, 0, 0);
    RequestPtr second = std::make_shared<Request>(Line, 64, 0, 0);
    Packet read{first, MemCmd::ReadReq};
    Packet peer{second, MemCmd::ReadReq};

    void
    SetUp() override
    {
        first->setContext(2);
        second->setContext(3);
    }

    void
    retire(MSHR *entry)
    {
        while (entry->hasTargets()) {
            entry->popTarget();
        }
        queue.deallocate(entry);
    }
};

TEST_F(MSHRDemandQuotaTest, MergedTargetsKeepOriginalCreditUntilRefill)
{
    auto *entry = queue.allocate(Line, 64, &read, 0, 0, true);
    EXPECT_TRUE(queue.demandQuotaFull(&read));
    entry->allocateTarget(&peer, 1, 1, true);
    EXPECT_FALSE(queue.demandQuotaFull(&peer));

    // The original request may have completed before the last target.
    entry->popTarget();
    const auto owner = queue.takeDemandCredit(entry);
    EXPECT_EQ(owner, 2);
    retire(entry);
    EXPECT_TRUE(queue.demandQuotaFull(&read));

    auto *reused = queue.allocate(Line, 64, &peer, 2, 2, true);
    EXPECT_EQ(reused, entry);
    queue.releaseDemandCredit(owner);
    EXPECT_FALSE(queue.demandQuotaFull(&read));
    EXPECT_TRUE(queue.demandQuotaFull(&peer));
    retire(reused);
    EXPECT_FALSE(queue.demandQuotaFull(&peer));
}

TEST_F(MSHRDemandQuotaTest, DemandMergingIntoPrefetchIsFree)
{
    first->setXsMetadata(Request::XsMetadata(PF_NONE));
    Packet pf(first, MemCmd::HardPFReq);
    auto *entry = queue.allocate(Line, 64, &pf, 0, 0, true);
    entry->allocateTarget(&peer, 1, 1, true);
    EXPECT_FALSE(queue.demandQuotaFull(&read));
    EXPECT_FALSE(queue.demandQuotaFull(&peer));
    const auto owner = queue.takeDemandCredit(entry);
    EXPECT_EQ(owner, InvalidContextID);
    retire(entry);
    queue.releaseDemandCredit(owner);
}

TEST_F(MSHRDemandQuotaTest, AtomicDemandUsesSameLimit)
{
    Packet lr(first, MemCmd::LoadLockedReq);
    Packet sc(first, MemCmd::StoreCondReq);
    Packet amo(first, MemCmd::SwapReq);
    Packet pf(first, MemCmd::HardPFReq);
    Packet no_context(std::make_shared<Request>(Line, 64, 0, 0),
                      MemCmd::ReadReq);
    auto *entry = queue.allocate(Line, 64, &lr, 0, 0, true);
    EXPECT_TRUE(queue.demandQuotaFull(&read));
    EXPECT_TRUE(queue.demandQuotaFull(&sc));
    EXPECT_TRUE(queue.demandQuotaFull(&amo));
    EXPECT_FALSE(queue.demandQuotaFull(&pf));
    EXPECT_FALSE(queue.demandQuotaFull(&no_context));
    retire(entry);
    EXPECT_FALSE(queue.demandQuotaFull(&lr));
}

TEST_F(MSHRDemandQuotaTest, DisabledByDefault)
{
    MSHRQueue unlimited("l1d", 2, 0, 0, "test");
    auto *entry = unlimited.allocate(Line, 64, &read, 0, 0, true);
    EXPECT_FALSE(unlimited.demandQuotaFull(&read));
    EXPECT_EQ(unlimited.takeDemandCredit(entry), InvalidContextID);
    entry->popTarget();
    unlimited.deallocate(entry);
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

} // namespace
} // namespace gem5
