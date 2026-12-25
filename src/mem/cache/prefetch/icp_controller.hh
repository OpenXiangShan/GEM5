#ifndef __MEM_CACHE_PREFETCH_ICP_CONTROLLER_HH__
#define __MEM_CACHE_PREFETCH_ICP_CONTROLLER_HH__

#include <deque>
#include <memory>

#include "base/statistics.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "mem/cache/prefetch/icp.hh"
#include "mem/packet.hh"
#include "sim/eventq.hh"
#include "sim/probe/probe.hh"

namespace gem5
{
class BaseCPU;
namespace prefetch
{
class XSCompositePrefetcher;

namespace icp
{

class Controller : public statistics::Group
{
  public:
    Controller(XSCompositePrefetcher &owner, Config cfg);
    void connect(BaseCPU *cpu);
    void demand(unsigned level, PacketPtr pkt, bool miss, bool pfHit);
    void hit(PacketPtr pkt, const uint8_t *line, Tick ready);
    Scan pointerScan(const RequestPtr &req);
    void response(unsigned level, PacketPtr pkt, const uint8_t *line,
                  Tick hitReady = 0);
    void preDumpStats() override;
    void resetStats() override;

  private:
    using Listener = ProbeListenerArg<Controller, o3::DynInstPtr>;
    struct Pending
    {
        Prediction prediction;
        Tick ready;
        ContextID context;
        bool secure;
    };

    XSCompositePrefetcher &owner;
    Engine engine;
    const unsigned minAccuracy;
    const bool skipCovered;
    std::unique_ptr<FeedbackFilter> feedback;
    const unsigned lookahead;
    const unsigned destination;
    const bool hitReplay;
    const unsigned pfPolicy;
    const bool floatLeaves;
    const bool feedbackPrefetchOnly;
    std::unique_ptr<ContinuationTable> continuations;
    ProbeListenerPtr<Listener> listener;
    statistics::Vector events;
    std::deque<Pending> queue;
    EventFunctionWrapper tickEvent;
    void commit(const o3::DynInstPtr &inst);
    void tick();
};

} // namespace icp
} // namespace prefetch
} // namespace gem5
#endif
