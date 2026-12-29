#ifndef __MEM_BAIYANG_BAIYANG_HH__
#define __MEM_BAIYANG_BAIYANG_HH__

#include <array>
#include <cstdint>
#include <list>
#include <memory>
#include <optional>
#include <vector>

#include "mem/abstract_mem.hh"
#include "mem/qport.hh"
#include "sim/eventq.hh"

namespace gem5
{

struct BaiyangParams;

namespace memory
{

// Standalone clock and AXI adapter for the XiangShan YuQuan simulation top.
class YuQuan
{
  public:
    static constexpr unsigned BeatBytes = 32;
    static constexpr unsigned LineBytes = 64;
    static constexpr uint64_t AddressLimit = 32ULL << 30;

    struct Payload
    {
        std::array<uint8_t, LineBytes> bytes{};
        uint64_t mask = 0;
    };
    using Read = bool (*)(void *, uint64_t, uint32_t *);
    using Write = bool (*)(void *, uint64_t, const uint32_t *, uint32_t);
    YuQuan(uint64_t base, uint64_t size, const char *mapping,
           void *memory, Read read, Write write);
    bool dataIdle() const;
    ~YuQuan();

    bool ready() const;
    struct ReadBeat
    {
        unsigned id;
        bool last;
        std::array<uint32_t, BeatBytes / 4> data;
    };

    struct Responses
    {
        std::optional<unsigned> write;
        std::optional<ReadBeat> read;
    };

    bool canStart(bool write) const;
    void start(uint64_t addr, bool write, unsigned id, const Payload &payload,
               unsigned bytes = LineBytes);
    Responses step();

  private:
    struct Model;
    std::unique_ptr<Model> model;
};

class Baiyang : public AbstractMemory
{
  public:
    explicit Baiyang(const BaiyangParams &params);
    ~Baiyang() override;

    Port &getPort(const std::string &name,
                  PortID idx = InvalidPortID) override;
    void init() override;
    void startup() override;
    void drainResume() override;
    DrainState drain() override;
    bool dataDrained() const;

  private:
    class ResponseQueue : public RespPacketQueue
    {
      public:
        using RespPacketQueue::RespPacketQueue;
        void applyMaskedWrite(PacketPtr pkt);
    };

    class MemoryPort : public QueuedResponsePort
    {
      public:
        Baiyang &mem;
        ResponseQueue queue;

        explicit MemoryPort(Baiyang &mem);
        AddrRangeList getAddrRanges() const override;
        Tick recvAtomic(PacketPtr pkt) override;
        void recvFunctional(PacketPtr pkt) override;
        bool recvTimingReq(PacketPtr pkt) override;
    };

    struct Pending
    {
        PacketPtr pkt;
        Tick available;
        Addr nextLine;
        Addr end;
        unsigned bursts = 0;
        bool refreshRead = false;

        bool done() const { return nextLine >= end && !bursts; }
    };

    struct Burst
    {
        Pending *request = nullptr;
        unsigned readOffset = 0;
        unsigned readBeats = 0;
        Addr line = 0;
        bool bReceived = false;
        unsigned commitBeats = 0;
        YuQuan::Payload payload;
    };

    bool recvTimingReq(PacketPtr pkt);
    void recvFunctional(PacketPtr pkt);
    void step();
    void startClock();
    void complete(const Pending &req);
    bool reclaimWriteback(const Packet &read);
    void issue();
    void receive(unsigned id, const YuQuan::ReadBeat *read);
    void retireBurst(Burst &burst);
    static bool readRam(void *owner, uint64_t offset, uint32_t *data);
    static bool writeRam(void *owner, uint64_t offset, const uint32_t *data,
                         uint32_t enable);

    MemoryPort port;
    const unsigned queueSize;
    const Tick atomicLatency;
    std::unique_ptr<YuQuan> rtl;
    std::list<Pending> pending;
    std::vector<Burst> axi;
    unsigned inFlight = 0;
    std::unique_ptr<Packet> pendingDelete;
    EventFunctionWrapper clockEvent;
    Tick clockFraction = 0;
    unsigned stallCycles = 0;
    bool retryReq = false;
};

} // namespace memory
} // namespace gem5

#endif // __MEM_BAIYANG_BAIYANG_HH__
