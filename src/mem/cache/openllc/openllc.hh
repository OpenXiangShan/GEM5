#ifndef __MEM_CACHE_OPENLLC_OPENLLC_HH__
#define __MEM_CACHE_OPENLLC_OPENLLC_HH__

#include <array>

#include "mem/cache/xs_l2/CacheWrapper.hh"
#include "params/OpenLLC.hh"

namespace gem5
{

class BaseCache;
class MSHR;

// Single RN, four slices. Classic owns the tags, data and coherence state.
class OpenLLC : public CacheWrapper
{
  public:
    explicit OpenLLC(const OpenLLCParams &p);
    DrainState drain() override;

    bool prefetchBlocked() const { return pendingPF != nullptr; }
    void offerPrefetch(PacketPtr pkt);
    bool deferPrefetch(MSHR *mshr, PacketPtr pkt);
    void cancelPrefetch(MSHR *mshr);

  private:
    static constexpr unsigned Slices = 4;
    static constexpr unsigned Requests = 8;
    static constexpr unsigned Responses = 16;
    static unsigned sliceOf(Addr addr) { return (addr >> 6) & 3; }
    unsigned clientSet(Addr addr) const { return (addr >> 8) & setMask; }

    BaseCache *const cache;
    const Cycles copybackDelay;
    const unsigned setMask;
    enum class Kind { Read, Stash, Header, Data, Refill };

    struct RequestSlot
    {
        PacketPtr pkt = nullptr;
        Tick accepted = 0;
        Addr block = 0;
        Kind kind = Kind::Read;
    };
    struct ResponseSlot
    {
        PacketPtr pkt = nullptr;
        Addr block = 0;
        Tick accepted = 0;
        Tick release = 0;
        Tick allocate = 0;
        Tick dataReady = 0;
        bool prefetch = false;
        MSHR *stash = nullptr;
    };
    struct RefillSlot
    {
        Addr block = 0;
        Tick ready = 0;
        bool issued = false;
        MSHR *stash = nullptr;
        PacketPtr data = nullptr;
    };
    struct Slice
    {
        std::array<RequestSlot, Requests> requests{};
        std::array<ResponseSlot, Responses> responses{};
        std::array<RefillSlot, 16> refills{};
        unsigned filling = 0;
        unsigned refillPending = 0;
        // Non-demand responses retire locally, without a CPU data reply.
        unsigned timed = 0;
        unsigned valid = 0;
        unsigned pending = 0;
        unsigned occupied = 0;
        Tick ackUntil = 0;
        // A slot deallocated at this edge cannot be reused until the next.
        unsigned freed = 0;
        Tick freedAt = 0;
        // Last three directory transactions, indexed by issue cycle.
        struct Access
        {
            Tick write = 0;
            Tick release = 0;
            unsigned set = 0;
            bool refill = false;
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
    PacketPtr pendingPF = nullptr;
    Tick nextHeader = 0;
    Tick pfHeaderUntil = 0;
    bool preferPF = false;
    bool admitPrefetch();
    void startPrefetch(const RequestSlot &req, ResponseSlot &resp);
    void finish(unsigned id);
    Tick nextTxData = 0;
    Tick nextData = 0;
    unsigned outstanding = 0;

    bool cpuSidePortRecvTimingReq(PacketPtr pkt) override;
    void innerCpuPortRecvReqRetry() override;
    bool innerCpuPortRecvTimingResp(PacketPtr pkt) override;
    void wake(Tick when = 0);
    void finishWrite(unsigned id);
    void startWrite(const RequestSlot &req, ResponseSlot &resp);
    bool conflict(const Slice &s, unsigned set);
    void record(Slice &s, unsigned set, bool refill = false,
                bool write = true);
    void issue();
    bool tryIssue(unsigned id, RefillSlot *refill);
    void retry();

    struct Stats : public statistics::Group
    {
        explicit Stats(statistics::Group *parent);
        statistics::Vector accepted, issued, completed;
        statistics::Scalar full, directory, sameSet, sameLine, credits;
        statistics::Scalar cacheRetries, dataStalls, queueCycles;
        statistics::Scalar wbAccepted, wbIssued, wbDone, headerOnly;
        statistics::Scalar txBeats, txWait, refillIssued, refillPriority;
        statistics::Scalar wbLineRetries, refillFull;
        statistics::Scalar pfAccepted, pfIssued, pfMiss, pfCanceled;
        statistics::Scalar pfRefill, pfDone, pfHeaderWait, headerRetries;
        statistics::Histogram latency;
    } stats;
};

} // namespace gem5

#endif
