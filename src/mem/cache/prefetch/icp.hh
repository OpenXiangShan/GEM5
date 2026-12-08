#ifndef __MEM_CACHE_PREFETCH_ICP_HH__
#define __MEM_CACHE_PREFETCH_ICP_HH__

#include <deque>
#include <optional>

#include "cpu/o3/dyn_inst_ptr.hh"
#include "mem/cache/prefetch/icp_model.hh"
#include "mem/packet.hh"
#include "sim/clocked_object.hh"
#include "sim/probe/probe.hh"

namespace gem5
{

struct InstructionCorrelationPrefetcherParams;

namespace o3 { class CPU; }

namespace prefetch
{

class Queued;

class InstructionCorrelationPrefetcher : public ClockedObject
{
  public:
    using Params = InstructionCorrelationPrefetcherParams;
    explicit InstructionCorrelationPrefetcher(const Params &p);
    void regProbeListeners() override;
    void access(unsigned level, PacketPtr pkt, bool miss,
                PrefetchSourceType block_source);
    void fill(unsigned level, PacketPtr target, PacketPtr response);

  private:
    o3::CPU *const cpu;
    const std::array<Queued *, 3> queues;
    IcpModel model;
    ProbeListenerPtr<> commitListener;
    std::deque<IcpModel::Commit> commits;
    EventFunctionWrapper trainingEvent, replayEvent;
    bool gap = false;
    std::optional<uint64_t> trainingSpace;

    void committed(const o3::DynInstPtr &inst);
    void train();
    void replay();
    bool validAccess(PacketPtr pkt) const;
    uint64_t addressSpace() const;

    struct Stats : public statistics::Group
    {
        Stats(InstructionCorrelationPrefetcher *owner);
        void resetStats() override;
        IcpModel::Counters *counters;
        statistics::Scalar commitDropped, contextResets, rejected;
        statistics::Value epochs, trees, installed, replacements;
        statistics::Value limitCommits, limitNodes, gaps, unsupported;
        statistics::Value demandFills, prefetchFills, aliases;
        statistics::Value replayDropped, noConfidence, candidates;
    } stats;
};

} // namespace prefetch
} // namespace gem5

#endif // __MEM_CACHE_PREFETCH_ICP_HH__
