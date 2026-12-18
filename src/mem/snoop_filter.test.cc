/*
 * Copyright (c) 2026 OpenXiangShan
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

#include "base/gtest/cur_tick_fake.hh"
#include "mem/snoop_filter.hh"
#include "sim/root.hh"

namespace gem5
{

Root *Root::_root = nullptr;

namespace
{

class DummySnoopingRequestPort : public RequestPort
{
  public:
    explicit DummySnoopingRequestPort(const std::string &name)
        : RequestPort(name)
    {}

    bool isSnooping() const override { return true; }
    bool recvTimingResp(PacketPtr) override { return true; }
    void recvReqRetry() override {}
};

class DummySnoopingPort : public QueuedResponsePort
{
  public:
    DummySnoopingPort(EventManager &em, const std::string &name, PortID id)
        : QueuedResponsePort(name, dummyQueue, id),
          dummyQueue(em, *this, false, name),
          peer(name + "_peer")
    {
        peer.bind(*this);
    }

    AddrRangeList getAddrRanges() const override { return {}; }
    Tick recvAtomic(PacketPtr) override { return 0; }
    void recvFunctional(PacketPtr) override {}
    bool recvTimingReq(PacketPtr) override { return true; }

  private:
    RespPacketQueue dummyQueue;
    DummySnoopingRequestPort peer;
};

class SnoopFilterTestAccess : public SnoopFilter
{
  public:
    explicit SnoopFilterTestAccess(const SnoopFilterParams &p)
        : SnoopFilter(p, 64, 1024)
    {}

    using SnoopFilter::isSmallPorts;
    using SnoopFilter::lookupMasks;
    using SnoopFilter::SnoopMask;
};

class SnoopFilterTransactionTest : public ::testing::TestWithParam<size_t>
{
  protected:
    static constexpr Addr LineAddr = 0x1000;

    void
    SetUp() override
    {
        SnoopFilterParams params{};
        params.name = "sf_test";
        params.eventq_index = 0;
        params.lookup_latency = Cycles(0);
        sf = std::make_unique<SnoopFilterTestAccess>(params);

        const size_t num_ports = GetParam();
        ports.reserve(num_ports);
        SnoopFilter::SnoopList port_ptrs;
        port_ptrs.reserve(num_ports);
        for (size_t i = 0; i < num_ports; ++i) {
            ports.push_back(std::make_unique<DummySnoopingPort>(
                *sf, "port" + std::to_string(i), static_cast<PortID>(i)));
            port_ptrs.push_back(ports.back().get());
        }
        sf->setCPUSidePorts(port_ptrs);
        ASSERT_EQ(sf->isSmallPorts(), num_ports <= 64);
    }

    static Packet
    makeCachePkt(MemCmd cmd, Addr addr = LineAddr,
                 bool discarded_prefetch = false)
    {
        auto req = std::make_shared<Request>(addr, 64, 0, 0);
        Packet pkt(req, cmd);
        pkt.allocate();
        if (discarded_prefetch) {
            pkt.setPrefetchDiscardEvict();
        }
        return pkt;
    }

    static SnoopFilterTestAccess::SnoopMask
    bit(size_t idx)
    {
        SnoopFilterTestAccess::SnoopMask mask;
        mask.set(idx);
        return mask;
    }

    GTestTickHandler tick;
    std::unique_ptr<SnoopFilterTestAccess> sf;
    std::vector<std::unique_ptr<DummySnoopingPort>> ports;
};

TEST_P(SnoopFilterTransactionTest, NormalAndInvalidatingStaleFillRetireHolder)
{
    auto &l1i = *ports[0];
    auto &l1d = *ports[1];

    // Establish a sibling holder on port 1 (L1D).
    Packet d_req = makeCachePkt(MemCmd::ReadSharedReq);
    sf->lookupRequest(&d_req, l1d);
    sf->finishRequest(false, LineAddr, false);
    d_req.makeResponse();
    sf->updateResponse(&d_req, l1d);

    // Issue a prefetch-backed ReadCleanReq from port 0 (L1I), then receive
    // ReadRespWithInvalidate: SnoopFilter still records port 0 as a holder.
    Packet pf_req = makeCachePkt(MemCmd::ReadCleanReq);
    sf->lookupRequest(&pf_req, l1i);
    sf->finishRequest(false, LineAddr, false);
    pf_req.cmd = MemCmd::ReadRespWithInvalidate;
    sf->updateResponse(&pf_req, l1i);

    SnoopFilterTestAccess::SnoopMask requested, holder;
    ASSERT_TRUE(sf->lookupMasks(LineAddr, requested, holder));
    EXPECT_EQ(holder, bit(0) | bit(1));
    EXPECT_TRUE(requested.none());

    // Discarded stale-fill CleanEvict retires only L1I while preserving L1D.
    Packet evict = makeCachePkt(MemCmd::CleanEvict, LineAddr, true);
    sf->lookupRequest(&evict, l1i);
    sf->finishRequest(false, LineAddr, false);

    ASSERT_TRUE(sf->lookupMasks(LineAddr, requested, holder));
    EXPECT_EQ(holder, bit(1));
    EXPECT_TRUE(requested.none());

    // A duplicate discard after the holder is already gone is idempotent.
    Packet dup_evict = makeCachePkt(MemCmd::CleanEvict, LineAddr, true);
    sf->lookupRequest(&dup_evict, l1i);
    sf->finishRequest(false, LineAddr, false);

    ASSERT_TRUE(sf->lookupMasks(LineAddr, requested, holder));
    EXPECT_EQ(holder, bit(1));
}

TEST_P(SnoopFilterTransactionTest, RetriedCleanEvictDoesNotRetireRefilledLine)
{
    auto &l1d = *ports[1];

    Packet initial = makeCachePkt(MemCmd::ReadSharedReq);
    sf->lookupRequest(&initial, l1d);
    sf->finishRequest(false, LineAddr, false);
    initial.makeResponse();
    sf->updateResponse(&initial, l1d);

    // A new request starts while an older CleanEvict is still pending.
    Packet refill = makeCachePkt(MemCmd::ReadExReq);
    sf->lookupRequest(&refill, l1d);
    sf->finishRequest(false, LineAddr, false);

    Packet evict = makeCachePkt(MemCmd::CleanEvict);
    sf->lookupRequest(&evict, l1d);
    EXPECT_TRUE(evict.isStaleCleanEvict());
    sf->finishRequest(true, LineAddr, false);

    // The refill completes before the old eviction is accepted on retry.
    refill.makeResponse();
    sf->updateResponse(&refill, l1d);

    sf->lookupRequest(&evict, l1d);
    sf->finishRequest(false, LineAddr, false);
    EXPECT_FALSE(evict.isStaleCleanEvict());

    SnoopFilterTestAccess::SnoopMask requested, holder;
    ASSERT_TRUE(sf->lookupMasks(LineAddr, requested, holder));
    EXPECT_TRUE(requested.none());
    EXPECT_EQ(holder, bit(1));

    // A later dirty writeback still retires the L1D holder normally.
    Packet writeback = makeCachePkt(MemCmd::WritebackDirty);
    sf->lookupRequest(&writeback, l1d);
    sf->finishRequest(false, LineAddr, false);
    EXPECT_FALSE(sf->lookupMasks(LineAddr, requested, holder));
}

TEST_P(SnoopFilterTransactionTest, SnoopResponseRetryAndConcurrentDemand)
{
    auto &l1i = *ports[0];
    auto &peer = *ports[ports.size() - 1];
    const size_t peer_idx = ports.size() - 1;

    // Peer holds the line; L1I requests it and peer supplies via snoop resp.
    Packet peer_req = makeCachePkt(MemCmd::ReadSharedReq);
    sf->lookupRequest(&peer_req, peer);
    sf->finishRequest(false, LineAddr, false);
    peer_req.makeResponse();
    sf->updateResponse(&peer_req, peer);

    Packet pf_req = makeCachePkt(MemCmd::ReadCleanReq);
    sf->lookupRequest(&pf_req, l1i);
    sf->finishRequest(false, LineAddr, false);
    pf_req.setCacheResponding();
    pf_req.setHasSharers();
    pf_req.makeResponse();
    sf->updateSnoopResponse(&pf_req, peer, l1i);

    // A concurrent demand request from L1I arrives before the discard evict.
    Packet demand = makeCachePkt(MemCmd::ReadSharedReq);
    sf->lookupRequest(&demand, l1i);
    sf->finishRequest(false, LineAddr, false);

    // Downstream rejects the discard CleanEvict first: retry rollback must
    // restore L1I's holder bit without touching requested or peer holder.
    Packet evict = makeCachePkt(MemCmd::CleanEvict, LineAddr, true);
    sf->lookupRequest(&evict, l1i);
    sf->finishRequest(true, LineAddr, false);

    SnoopFilterTestAccess::SnoopMask requested, holder;
    ASSERT_TRUE(sf->lookupMasks(LineAddr, requested, holder));
    EXPECT_EQ(holder, bit(0) | bit(peer_idx));
    EXPECT_EQ(requested, bit(0));

    // Retry succeeds: L1I holder clears while peer holder and L1I requested
    // remain intact.
    sf->lookupRequest(&evict, l1i);
    sf->finishRequest(false, LineAddr, false);

    ASSERT_TRUE(sf->lookupMasks(LineAddr, requested, holder));
    EXPECT_EQ(holder, bit(peer_idx));
    EXPECT_EQ(requested, bit(0));
}

TEST_P(SnoopFilterTransactionTest, BlockCachedPreservesHolderBit)
{
    auto &l1i = *ports[0];
    Packet pf_req = makeCachePkt(MemCmd::ReadCleanReq);
    sf->lookupRequest(&pf_req, l1i);
    sf->finishRequest(false, LineAddr, false);
    pf_req.makeResponse();
    sf->updateResponse(&pf_req, l1i);

    Packet evict = makeCachePkt(MemCmd::CleanEvict, LineAddr, true);
    evict.setBlockCached();
    sf->lookupRequest(&evict, l1i);
    sf->finishRequest(false, LineAddr, false);

    SnoopFilterTestAccess::SnoopMask requested, holder;
    ASSERT_TRUE(sf->lookupMasks(LineAddr, requested, holder));
    EXPECT_EQ(holder, bit(0));
    EXPECT_TRUE(requested.none());
}

INSTANTIATE_TEST_SUITE_P(SmallAndLargeSnoopMasks, SnoopFilterTransactionTest,
                         ::testing::Values(size_t(2), size_t(65)));

} // namespace
} // namespace gem5
