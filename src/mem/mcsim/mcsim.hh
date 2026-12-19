// SPDX-License-Identifier: BSD-3-Clause

#ifndef __MEM_MCSIM_MCSIM_HH__
#define __MEM_MCSIM_MCSIM_HH__

#include <cstdint>
#include <list>
#include <memory>
#include <optional>

#include "mem/abstract_mem.hh"
#include "mem/qport.hh"
#include "sim/eventq.hh"

namespace gem5
{

struct MCSimParams;

namespace memory
{

class MCSim : public AbstractMemory
{
  public:
    explicit MCSim(const MCSimParams &p);
    ~MCSim() override;

    Port &getPort(const std::string &name, PortID idx = InvalidPortID) override;
    void init() override;
    void startup() override;
    void drainResume() override;
    DrainState drain() override;

  private:
    class ResponseQueue : public RespPacketQueue
    {
      public:
        using RespPacketQueue::RespPacketQueue;
        void applyWrite(PacketPtr pkt);
    };

    class MemoryPort : public QueuedResponsePort
    {
      public:
        explicit MemoryPort(MCSim &mem);
        AddrRangeList getAddrRanges() const override;
        Tick recvAtomic(PacketPtr pkt) override;
        void recvFunctional(PacketPtr pkt) override;
        bool recvTimingReq(PacketPtr pkt) override;

        MCSim &mem;
        ResponseQueue queue;
    };

    struct Pending
    {
        PacketPtr pkt;
        Tick ready;
        Addr first, next, end;
        bool write;
        std::optional<uint32_t> id;
    };

    void startClock();
    void tick();
    void issue();
    void collect(bool write);
    void respond(PacketPtr pkt);
    bool recvTimingReq(PacketPtr pkt);
    void recvFunctional(PacketPtr pkt);
    bool full() const;

    MemoryPort port;
    const unsigned queueSize;
    const uint64_t clockHz;
    const Tick atomicLatency;
    EventFunctionWrapper tickEvent;
    std::list<Pending> pending;
    std::unique_ptr<Packet> pendingDelete;
    uint32_t nextId = 0;
    Tick fraction = 0;
    bool retryReq = false;
    bool initialized = false;
};

}  // namespace memory
}  // namespace gem5

#endif  // __MEM_MCSIM_MCSIM_HH__
