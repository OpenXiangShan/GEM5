#ifndef __MEM_CACHE_OPENLLC_OPENLLC_HH__
#define __MEM_CACHE_OPENLLC_OPENLLC_HH__

#include <array>

#include "mem/cache/xs_l2/CacheWrapper.hh"
#include "params/OpenLLC.hh"

namespace gem5
{

// Single RN, four slices. Classic owns the tags, data and coherence state.
class OpenLLC : public CacheWrapper
{
  public:
    explicit OpenLLC(const OpenLLCParams &p);
    DrainState drain() override;

  private:
    static constexpr unsigned Slices = 4;
    static constexpr unsigned Requests = 8;
    static constexpr unsigned Responses = 16;
    static unsigned sliceOf(Addr addr) { return (addr >> 6) & 3; }
    static unsigned clientSet(Addr addr) { return (addr >> 8) & 2047; }

    struct RequestSlot
    {
        PacketPtr pkt = nullptr;
        Tick accepted = 0;
    };
    struct ResponseSlot
    {
        PacketPtr pkt = nullptr;
        Addr block = 0;
        Tick accepted = 0;
    };
    struct Slice
    {
        std::array<RequestSlot, Requests> requests{};
        std::array<ResponseSlot, Responses> responses{};
        unsigned valid = 0;
        unsigned pending = 0;
        unsigned occupied = 0;
        // A slot deallocated at this edge cannot be reused until the next.
        unsigned freed = 0;
        Tick freedAt = 0;
        // Last three directory transactions, indexed by issue cycle.
        struct Access
        {
            Tick write = 0;
            Tick release = 0;
            unsigned set = 0;
        };
        std::array<Access, 3> history{};
        unsigned freeRequests() const;
    };
    std::array<Slice, Slices> slices{};
    EventFunctionWrapper issueEvent;
    EventFunctionWrapper retryEvent;
    EventFunctionWrapper dataEvent;
    bool cacheBlocked = false;
    int retrySlice = -1;
    Tick nextData = 0;
    unsigned outstanding = 0;

    bool cpuSidePortRecvTimingReq(PacketPtr pkt) override;
    void innerCpuPortRecvReqRetry() override;
    bool innerCpuPortRecvTimingResp(PacketPtr pkt) override;
    void wake();
    void issue();
    bool tryIssue(unsigned id);
    void retry();

    struct Stats : public statistics::Group
    {
        explicit Stats(statistics::Group *parent);
        statistics::Vector accepted, issued, completed;
        statistics::Scalar full, directory, sameSet, sameLine, credits;
        statistics::Scalar cacheRetries, dataStalls, queueCycles;
        statistics::Histogram latency;
    } stats;
};

} // namespace gem5

#endif
