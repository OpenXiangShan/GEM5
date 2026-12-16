// Mixture of Prefetchers (Sun et al., arXiv:2608.13027, Table I).
#ifndef __MEM_CACHE_PREFETCH_MOP_HH__
#define __MEM_CACHE_PREFETCH_MOP_HH__

#include "cpu/o3/dyn_inst_ptr.hh"
#include "mem/cache/prefetch/mop_engine.hh"
#include "mem/cache/prefetch/sms.hh"

namespace gem5
{
class BaseCPU;
struct MoPPrefetcherParams;

namespace prefetch
{

class MoPPrefetcher : public XSCompositePrefetcher
{
  public:
    explicit MoPPrefetcher(const MoPPrefetcherParams &p);
    void regProbeListeners() override;
    void calculatePrefetch(const PrefetchInfo &pfi,
        std::vector<AddrPriority> &addresses, bool late,
        PrefetchSourceType source, bool repeat) override;
    bool hasPFRequestsInBuffer() override;
    bool GetPFRequestsFromBuffer(std::vector<AddrPriority> &out) override;
    void notifyFill(const PacketPtr &pkt) override;
    void notifyPrefetchUseful(PrefetchSourceType source) override;

  private:
    struct BranchListener : ProbeListenerArgBase<o3::DynInstPtr>
    {
        explicit BranchListener(MoPPrefetcher &owner)
            : ProbeListenerArgBase("Commit"), pf(owner) {}
        void notify(const o3::DynInstPtr &inst) override;
        MoPPrefetcher &pf;
    };
    BaseCPU *cpu;
    ProbeListenerPtr<BranchListener> listener;
    unsigned history = 0;
    const bool xs;
    mop::Engine engine;

    struct MoPStats : statistics::Group
    {
        explicit MoPStats(statistics::Group *parent);
        statistics::Scalar accesses, residual, duplicate, throttled, full;
        statistics::Vector admitted, fills, late, k1Depth;
    } mopStats;
};

} // namespace prefetch
} // namespace gem5

#endif
