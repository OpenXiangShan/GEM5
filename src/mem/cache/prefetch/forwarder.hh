#ifndef __MEM_CACHE_PREFETCH_FORWARDER_HH__
#define __MEM_CACHE_PREFETCH_FORWARDER_HH__

#include <queue>

#include "base/types.hh"
#include "mem/cache/prefetch/base.hh"
#include "params/PrefetcherForwarder.hh"
#include "sim/sim_object.hh"

namespace gem5
{

namespace prefetch
{

/**
 * @brief Forwarder for prefetcher
 *
 * This class is used to forward the prefetch requests to the real prefetcher.
 * It is used to implement the prefetcher for the L2 cache.
 */
class PrefetcherForwarder : public Base
{
  private:
    Base *real_pf;
    std::queue<PacketPtr> prefetch_queue;

  public:
    PrefetcherForwarder(const PrefetcherForwarderParams &p);

    void
    setRealPrefetcher(Base* real_pf_ptr)
    {
        real_pf = real_pf_ptr;
        if (real_pf) {
            real_pf->setIssueStatsAtForwarder();
        }
    }

    bool observeAccess(const PacketPtr &pkt, bool miss) const override;

    void notify(const PacketPtr &pkt, const PrefetchInfo &pfi) override;
    void probeNotify(const PacketPtr &pkt, bool miss) override;

    PacketPtr getPacket() override;
    bool hasPendingPacket() override;
    Tick nextPrefetchReadyTime() const override;

    lldp::Hint loadTrain(const PacketPtr &pkt, bool miss) override
    { return real_pf ? real_pf->loadTrain(pkt, miss) : lldp::Hint(); }
    void hintData(const lldp::Hint &hint, const PacketPtr &demand,
                  Addr addr_p, const uint8_t *data, unsigned size) override
    { if (real_pf) real_pf->hintData(hint, demand, addr_p, data, size); }
    void notifyFill(const PacketPtr &pkt) override;
    void coreDirectAddrNotify(const PacketPtr &pkt) override;
    bool hasHintDownStream() const override;
    void nofityHitToDownStream(const PacketPtr &pkt) override;

    void rxHint(BaseMMU::Translation *dpp) override;
    void notifyIns(int ins_num) override;
    void pfHitNotify(float accuracy, PrefetchSourceType pf_source, const PacketPtr &pkt) override;

    void sendCustomInfoToDownStream() override;
    void recvCustomInfoFrmUpStream(CustomPfInfo &info) override;
    void offloadToDownStream() override;
    bool hasHintsWaiting() override;

    // stats
    void incrDemandMhsrMisses() override;
    void notifyDemandAccess(Addr paddr, bool is_secure, bool miss) override;
    void notifyCacheMissRequest(Addr paddr, bool is_secure) override;
    void notifyDemandMshrMiss(Addr paddr, bool is_secure) override;
    void notifyPrefetchUseful(PrefetchSourceType source) override;
    void notifyPrefetchUseful(PrefetchSourceType source,
                              uint64_t candidate_id) override;
    void notifyPrefetchMerged(uint64_t candidate_id) override;
    void notifyPrefetchDemandMerge(PrefetchSourceType source,
                                   uint64_t candidate_id,
                                   const PacketPtr &demand) override
    {
        if (real_pf)
            real_pf->notifyPrefetchDemandMerge(source, candidate_id, demand);
    }
    void notifyPrefetchSent(const PacketPtr &pkt) override;
    void notifyPrefetchRead(uint64_t id, bool hit, bool ready) override;
    void notifyPrefetchResidencyEnd(uint64_t id) override;
    void notifyPrefetchDemandHit(PrefetchSourceType source, uint64_t id,
        const PacketPtr &demand, bool ready, bool miss) override;
    void notifyCandidateDemand(uint64_t candidate_id,
                               const PacketPtr &demand) override;
    void notifyPrefetchEvictsDemand(
        Addr victim_paddr, bool is_secure,
        PrefetchSourceType evictor_source) override;
    void notifyCachelineRefill(Addr paddr, bool is_secure) override;
    void prefetchUnused(PrefetchSourceType pf_type) override;
    void prefetchUnused(Addr paddr, PrefetchSourceType pf_type) override;
    void prefetchUnused(Addr paddr, PrefetchSourceType pf_type,
                        uint64_t candidate_id) override;
    void pfHitInMSHR(PrefetchSourceType pf_type) override;
    void pfHitInCache(PrefetchSourceType pf_type) override;
    void pfHitInCache(PrefetchSourceType pf_type,
                      uint64_t candidate_id) override;
    void pfHitInWB(PrefetchSourceType pf_type) override;
    void pfHitInWB(PrefetchSourceType pf_type,
                   uint64_t candidate_id) override;
    void pfHitInMSHR(PrefetchSourceType pf_type,
                     uint64_t candidate_id) override;

    void recvPrefetchFromCache(const PacketPtr &pkt) override;
};

} // namespace prefetch
} // namespace gem5

#endif //__MEM_CACHE_PREFETCH_FORWARDER_HH__
