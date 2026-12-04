/*
 * Copyright (c) 2026 XiangShan
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include <gtest/gtest.h>

#include <tuple>

#include "base/gtest/cur_tick_fake.hh"
#include "mem/cache/replacement_policies/xs_drrip_rp.hh"
#include "params/XSDRRIPRP.hh"

using namespace gem5;
using gem5::replacement_policy::ReplacementData;

namespace
{

GTestTickHandler tickHandler;

class TestXSDRRIP : public replacement_policy::XSDRRIP
{
  public:
    using XSDRRIP::XSDRRIP;

    unsigned
    rrpv(const std::shared_ptr<ReplacementData> &data) const
    {
        return std::static_pointer_cast<XSDRRIPReplData>(data)->rrpv;
    }
};

class ReleaseRRPVTest : public ::testing::TestWithParam<std::tuple<int, int>>
{
  protected:
    XSDRRIPRPParams params{};
    std::unique_ptr<TestXSDRRIP> policy;
    std::shared_ptr<ReplacementData> data;

    void
    SetUp() override
    {
        params.name = "xs_drrip";
        params.eventq_index = 0;
        params.mode = std::get<0>(GetParam());
        params.num_ways = 8;
        params.release_rrpv = std::get<1>(GetParam());
        policy = std::make_unique<TestXSDRRIP>(params);
        data = policy->instantiateEntry();
    }
};

TEST_P(ReleaseRRPVTest, FirstUseRelease)
{
    for (const auto command : {MemCmd::WritebackDirty, MemCmd::WritebackClean,
                               MemCmd::CleanEvict, MemCmd::WriteReq}) {
        Packet pkt(std::make_shared<Request>(0x1000, 64, 0, 0), command);
        policy->reset(data, &pkt);
        const unsigned expected = params.release_rrpv >= 0 ?
            params.release_rrpv : (params.mode == 0 ? 2 : 3);
        EXPECT_EQ(policy->rrpv(data), expected);
    }
}

TEST_P(ReleaseRRPVTest, DemandRefillRemainsZero)
{
    Packet pkt(std::make_shared<Request>(0x1000, 64, 0, 0), MemCmd::ReadReq);
    policy->reset(data, &pkt);
    EXPECT_EQ(policy->rrpv(data), 0);
}

TEST_P(ReleaseRRPVTest, PrefetchRefillRemainsOne)
{
    Packet pkt(std::make_shared<Request>(0x1000, 64, Request::PREFETCH, 0),
               MemCmd::HardPFReq);
    policy->reset(data, &pkt);
    EXPECT_EQ(policy->rrpv(data), 1);
}

TEST_P(ReleaseRRPVTest, FirstReleaseHitAfterDemandRefill)
{
    Packet read(std::make_shared<Request>(0x1000, 64, 0, 0), MemCmd::ReadReq);
    for (const auto cmd : {MemCmd::WritebackDirty, MemCmd::WritebackClean,
                           MemCmd::CleanEvict, MemCmd::WriteReq}) {
        Packet hit(std::make_shared<Request>(0x1000, 64, 0, 0), cmd);
        policy->reset(data, &read);
        policy->touch(data, &hit);
        EXPECT_EQ(policy->rrpv(data), params.mode == 0 ? 2U : 3U);
        policy->touch(data, &hit);
        EXPECT_EQ(policy->rrpv(data), 0U);
    }
}

TEST_P(ReleaseRRPVTest, HitAndReleaseReuseRemainZero)
{
    Packet release(std::make_shared<Request>(0x1000, 64, 0, 0),
                   MemCmd::WritebackDirty);
    Packet demand(std::make_shared<Request>(0x1000, 64, 0, 0), MemCmd::ReadReq);
    policy->reset(data, &release);
    policy->touch(data, &demand);
    EXPECT_EQ(policy->rrpv(data), 0);
    policy->touch(data, &release);
    EXPECT_EQ(policy->rrpv(data), 0);
}

INSTANTIATE_TEST_SUITE_P(SRRIPAndBRRIP, ReleaseRRPVTest,
    ::testing::Combine(::testing::Values(0, 1), ::testing::Values(-1, 0, 3)));

TEST(ReleaseRRPVValidationTest, RejectsOutOfRange)
{
    XSDRRIPRPParams params{};
    params.name = "xs_drrip_invalid";
    params.eventq_index = 0;
    params.mode = 0;
    params.num_ways = 8;
    for (const int value : {-2, 4}) {
        params.release_rrpv = value;
        EXPECT_ANY_THROW(TestXSDRRIP policy(params));
    }
}

} // anonymous namespace
