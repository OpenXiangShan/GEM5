/*
 * Copyright (c) 2014, 2019 ARM Limited
 * All rights reserved
 *
 * The license below extends only to copyright in the software and shall
 * not be construed as granting a license to any other intellectual
 * property including but not limited to intellectual property relating
 * to a hardware implementation of the functionality of the software
 * licensed hereunder.  You may use the software subject to the license
 * terms below provided that you ensure that this notice is replicated
 * unmodified and in its entirety in all distributions of the software,
 * modified or unmodified, in source code or in binary form.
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

#ifndef __MEM_CACHE_PREFETCH_MULTI_HH__
#define __MEM_CACHE_PREFETCH_MULTI_HH__

#include <vector>

#include "mem/cache/prefetch/base.hh"

namespace gem5
{

struct MultiPrefetcherParams;

GEM5_DEPRECATED_NAMESPACE(Prefetcher, prefetch);
namespace prefetch
{

class Multi : public Base
{
  public: // SimObject
    Multi(const MultiPrefetcherParams &p);

  public:
    void setParentInfo(System *sys, ProbeManager *pm, CacheAccessor* _cache, unsigned blk_size) override;
    void addTLB(BaseTLB* _t, bool functional) override;
    bool hasPendingPacket() override;
    PacketPtr getPacket() override;
    Tick nextPrefetchReadyTime() const override;
    lldp::Hint loadTrain(const PacketPtr &pkt, bool miss) override;
    void hintData(const lldp::Hint &hint, const PacketPtr &demand,
                  Addr addr_p, const uint8_t *data, unsigned size) override;
    void notifyPrefetchUseful(PrefetchSourceType source,
                              uint64_t candidate_id) override;
    void notifyPrefetchMerged(uint64_t candidate_id) override;
    void notifyPrefetchSent(const PacketPtr &pkt) override;
    void notifyPrefetchRead(uint64_t id, bool hit, bool ready) override;
    void notifyPrefetchResidencyEnd(uint64_t id) override;
    void notifyCandidateDemand(uint64_t candidate_id,
                               const PacketPtr &demand) override;
    void pfHitInCache(PrefetchSourceType source,
                      uint64_t candidate_id) override;
    void pfHitInMSHR(PrefetchSourceType source,
                     uint64_t candidate_id) override;
    void pfHitInWB(PrefetchSourceType source,
                   uint64_t candidate_id) override;
    void prefetchUnused(Addr paddr, PrefetchSourceType source,
                        uint64_t candidate_id) override;
    void regProbeListeners() override;
    void setPacketReadyCallback(std::function<void(Tick)> callback) override;

    /** @{ */
    /**
     * Ignore notifications since each sub-prefetcher already gets a
     * notification through their probes-based interface.
     */
    void notify(const PacketPtr &pkt, const PrefetchInfo &pfi) override {};
    void notifyFill(const PacketPtr &pkt) override {};
    /** @} */

  public:
    void rxHint(BaseMMU::Translation *dpp) override {
        panic("MultiPrefetcher: rxHint not implemented");
    }
    void pfHitNotify(float accuracy, PrefetchSourceType pf_source, const PacketPtr &pkt) override {
        panic("MultiPrefetcher: rxNotify not implemented");
    }

  protected:
    /** List of sub-prefetchers ordered by priority. */
    std::vector<Base*> prefetchers;
    uint8_t lastChosenPf;
};

} // namespace prefetch
} // namespace gem5

#endif //__MEM_CACHE_PREFETCH_MULTI_HH__
