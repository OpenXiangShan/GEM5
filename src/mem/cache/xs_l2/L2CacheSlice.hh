#ifndef __MEM_CACHE_XS_L2_L2_CACHE_SLICE_HH__
#define __MEM_CACHE_XS_L2_L2_CACHE_SLICE_HH__

#include <cstdint>
#include <deque>
#include <list>
#include <memory>
#include <queue>
#include <random>
#include <vector>

#include "mem/cache/base.hh"
#include "mem/cache/xs_l2/CacheWrapper.hh"
#include "mem/cache/xs_l2/L2MainPipe.hh"
#include "mem/cache/xs_l2/RequestArbiter.hh"
#include "mem/cache/xs_l2/RequestBuffer.hh"
#include "mem/packet.hh"
#include "params/L2CacheSlice.hh"
#include "sim/cur_tick.hh"
#include "sim/eventq.hh"
#include "sim/stats.hh"

namespace gem5
{

class L2CacheSlice : public CacheWrapper
{
  public:
    L2CacheSlice(const L2CacheSliceParams &p);

    enum class PrefetchAction { Send, Stall, Drop };

    /** Decide whether to send, retain or discard a wrapper prefetch. */
    PrefetchAction checkPrefetch(PacketPtr pkt);
    DrainState drain() override;

    void setCacheAccessor(BaseCache* accessor) {
        cache_accessor = accessor;
    }

    // L2CacheWrapper will call this to provide the implementation for getSetIdx.
    void setGetSetIdxFunc(std::function<Addr(Addr)> func) {
        getSetIdx = func;
    }

    // L2CacheWrapper will call this to provide the implementation for getDataBankIdx.
    void setGetDataBankIdxFunc(std::function<Addr(Addr)> func) {
        getDataBankIdx = func;
    }

    // L2CacheWrapper will call this to provide the implementation for getDirBankIdx.
    void setGetDirBankIdxFunc(std::function<Addr(Addr)> func) {
        getDirBankIdx = func;
    }

    void setPipeDirWriteStage(uint64_t stage) {
        pipeDirWriteStage = stage;
    }

    void setDirReadBypass(bool bypass) {
        dirReadBypass = bypass;
    }

    void setOwnAddrFunc(std::function<bool(Addr)> func) {
        ownsAddr = func;
    }

  protected:
    // For request buffering logic
    RequestBuffer requestBuffer;
    // For request arbitration logic
    friend class RequestArbiter;
    RequestArbiter reqArb;
    // is the inner cache blocked?
    bool inner_cache_blocked = false;
    // should we send retry to L1?
    bool pending_l1_retry = false;
    EventFunctionWrapper trySendEvent;

    // For response pipeline logic
    std::deque<PacketPtr> ready_responses;

    BaseCache* cache_accessor = nullptr;

    // lower priority events are scheduled earlier in the same tick
    const Event::Priority processResponsesPri = Event::Minimum_Pri;
    const Event::Priority tickMainPipePri = Event::Minimum_Pri + 1;
    const Event::Priority arbFailRetryPri = Event::Minimum_Pri + 2;

    EventFunctionWrapper processResponsesEvent;
    EventFunctionWrapper tickMainPipeEvent;
    EventFunctionWrapper arbFailRetryEvent;

    friend class L2MainPipe;
    L2MainPipe mainPipe;

    struct L2CacheSliceStats : public statistics::Group
    {
        L2CacheSliceStats(statistics::Group *parent);

        statistics::Scalar l1ReqArbFail;
        statistics::Scalar l1ReqEnterPipeFail;
        statistics::Scalar l1ReqPipeSetConflict;
        statistics::Scalar l1ReqPipeMCP2Stall;
        statistics::Scalar l1ReqPipeDirSramStall;
        statistics::Scalar pfBlockedByMSHR;
        statistics::Scalar pfBlockedByReqBuf;
        statistics::Scalar pfDuplicate;
        statistics::Scalar pfRejectedByPolicy;
        statistics::Scalar pfEnterMainPipe;
        statistics::Scalar pfIssueInMainPipe;
        statistics::Scalar pfMSHRAllocated;
        statistics::Scalar pfMSHRAllocFailed;
    };
    L2CacheSliceStats stats;

    // This will hold the function to calculate the set index for an address.
    std::function<Addr(Addr)> getSetIdx;
    std::function<Addr(Addr)> getDataBankIdx;
    std::function<Addr(Addr)> getDirBankIdx;
    std::function<bool(Addr)> ownsAddr;

    uint64_t pipeDirWriteStage = 3;
    bool dirReadBypass = false;

    bool cpuSidePortRecvTimingReq(PacketPtr pkt) override;
    void innerCpuPortRecvReqRetry() override;
    bool innerCpuPortSendTimingReq(PacketPtr pkt, TaskSource source);
    bool innerMemPortRecvTimingReq(PacketPtr pkt) override;
    void memSidePortRecvTimingSnoopReq(PacketPtr pkt) override;
    void memSidePortRecvFunctionalSnoop(PacketPtr pkt) override;
    Tick memSidePortRecvAtomicSnoop(PacketPtr pkt) override;
    bool memSidePortRecvTimingResp(PacketPtr pkt) override;
    void innerMemPortRecvRespRetry() override;

    bool canIssuePrefetch() const;
    bool hasReadyBufferedRequest() const;
    bool isDuplicatePrefetch(PacketPtr pkt) const;
    void issuePrefetch(std::unique_ptr<Packet> pkt);
    void trySendFromBuffer();
    void processResponses();
    void scheduleTickMainPipe();
    void tickMainPipe();
};

} // namespace gem5

#endif // __MEM_CACHE_XS_L2_L2_CACHE_SLICE_HH__
