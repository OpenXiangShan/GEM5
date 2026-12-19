#ifndef __MEM_CACHE_PREFETCH_COMPOITE_WITH_WORKER_L2_HH__
#define __MEM_CACHE_PREFETCH_COMPOITE_WITH_WORKER_L2_HH__

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "mem/cache/prefetch/bop.hh"
#include "mem/cache/prefetch/cdp.hh"
#include "mem/cache/prefetch/cmc.hh"
#include "mem/cache/prefetch/composite_with_worker.hh"
#include "mem/cache/prefetch/despacito_stream.hh"
#include "mem/cache/prefetch/lldp.hh"
#include "mem/cache/prefetch/pf_request_buffer.hh"
#include "params/L2CompositeWithWorkerPrefetcher.hh"

namespace gem5
{

GEM5_DEPRECATED_NAMESPACE(Prefetcher, prefetch);
namespace prefetch
{

class L2CompositeWithWorkerPrefetcher : public CompositeWithWorkerPrefetcher
{
  public:
    L2CompositeWithWorkerPrefetcher(const L2CompositeWithWorkerPrefetcherParams &p);

    using CompositeWithWorkerPrefetcher::prefetchUnused;

    void calculatePrefetch(const PrefetchInfo &pfi, std::vector<AddrPriority> &addresses) override {}

    void calculatePrefetch(const PrefetchInfo &pfi, std::vector<AddrPriority> &addresses, bool late,
                           PrefetchSourceType source, bool miss_repeat) override;

    void prefetchUnused(Addr paddr, PrefetchSourceType pfSource) override;

    void addToQueue(std::list<DeferredPacket> &queue, DeferredPacket &dpp) override;

    void addHintDownStream(Base *down_stream) override
    {
        hintDownStream = down_stream;
        cdp->addHintDownStream(down_stream);
    }
    void rxHint(BaseMMU::Translation *dpp) override;
    /** Route a translated hint to the L2 Receiver or a deeper cache. */
    void recvPrefetchHint(PacketPtr pkt, unsigned destination,
                          Tick readyTick) override;
    bool admitIncomingPrefetchPacket(const PacketPtr &pkt) override;
    void pfHitNotify(float accuracy, PrefetchSourceType pf_source, const PacketPtr &pkt) override;

    /** Independent candidates presented to the wrapper each cycle. */
    enum class OutputSource
    {
        Receiver, Vbop, Pbop, Cdp
    };
    // The first ready source targeting a slice wins its input.
    static constexpr std::array outputPriority = {
        OutputSource::Receiver,
        OutputSource::Vbop,
        OutputSource::Pbop,
        OutputSource::Cdp,
    };
    bool
    xsRtlPfFrameworkEnabled() const override
    {
        return useXsRtlPfFramework;
    }
    /** Expose one source's PA and handle for slice arbitration. */
    std::optional<ReadyPrefetch> peekReadyPrefetch(OutputSource source, Tick now) const;
    /** Hand the wrapper the selected packet if the handle still matches. */
    PacketPtr takeReadyPrefetch(OutputSource source, uint64_t handle);
    /** Find the earliest ready tick across the Receiver and local buffers. */
    Tick nextOutputReadyTime() const;

    void setParentInfo(System *sys, ProbeManager *pm, CacheAccessor* _cache, unsigned blk_size) override;
    void addTLB(BaseTLB *tlb, bool functional) override;
    void regProbeListeners() override;
    void setPacketReadyCallback(std::function<void(Tick)> callback) override;
    bool hasPendingPacket() override;
    PacketPtr getPacket() override;
    Tick nextPrefetchReadyTime() const override;
    lldp::Hint loadTrain(const PacketPtr &pkt, bool miss) override;
    void hintData(const lldp::Hint &hint, const PacketPtr &demand,
                  const uint8_t *data, unsigned size) override;

    void probeNotify(const PacketPtr &pkt, bool miss) override;
    void notify(const PacketPtr &pkt, const PrefetchInfo &pfi) override;

    void recvCustomInfoFrmUpStream(CustomPfInfo& info) override;

    void notifyFill(const PacketPtr &pkt) override;
    void notifyIns(int ins_num) override { cdp->notifyIns(ins_num); }

  protected:
    bool usePrefetchTlb(PrefetchSourceType source) const override
    {
        return source == HWP_BOP || source == CMC ||
               Queued::usePrefetchTlb(source);
    }

  private:
    CDP* cdp;
    BOP* largeBOP;
    BOP* smallBOP;
    CMCPrefetcher* cmc;
    DespacitoStreamPrefetcher* despacitoStream;

    const bool enableBOP;
    const bool enableCDP;
    const bool enableCMC;
    const bool enableDespacitoStream;
    LLDPrefetcher *lldp;
    const bool enableLLDP;
    bool preferLLDP{false};

    const bool offloadLowAccuracy;
    // The Receiver holds one translated L1 hint until a slice grants it.
    std::unique_ptr<Packet> pendingL1Hint;
    Tick receiverReadyTick = MaxTick; // Earliest grant tick, MaxTick if empty
    uint64_t receiverGeneration = 0;   // Handle of the most recent admission

    PFRequestBuffer *getRequestBuffer(OutputSource source);
    const PFRequestBuffer *getRequestBuffer(OutputSource source) const;
    /** Select one local source for the shared L2 translation port. */
    PFRequestBuffer *selectBufferForTranslation();
    Tick nextSourceReadyTime(OutputSource source) const;
    bool shouldOffloadHint(PrefetchSourceType source);
    /** Keep the resident hint and drop new arrivals while the slot is full. */
    void acceptLocalL1Hint(PacketPtr pkt, Tick readyTick);

  protected:
    void processPrefetchBuffers() override;
};

}  // namespace prefetch
}  // namespace gem5


#endif  // __MEM_CACHE_PREFETCH_COMPOITE_WITH_WORKER_L2_HH__
