#ifndef __MEM_CACHE_XS_L2_L2_CACHE_WRAPPER_HH__
#define __MEM_CACHE_XS_L2_L2_CACHE_WRAPPER_HH__

#include <cstdint>
#include <deque>
#include <optional>
#include <unordered_set>
#include <vector>

#include "base/statistics.hh"
#include "base/types.hh"
#include "mem/cache/base.hh"
#include "mem/cache/prefetch/l2_composite_with_worker.hh"
#include "mem/cache/xs_l2/L2CacheSlice.hh"
#include "mem/cache/xs_l2/SlicedCacheAccessor.hh"
#include "mem/packet.hh"
#include "mem/port.hh"
#include "params/L2CacheWrapper.hh"
#include "sim/clocked_object.hh"
#include "sim/port.hh"
#include "sim/system.hh"

namespace gem5
{

/**
 * @brief This L2CacheWrapper acts as a router/dispatcher to a set of L2 cache
 * slices. It is responsible for hashing requests to the correct slice.
 * The memory-side arbitration and aggregation is handled by an internal
 * CoherentXBar, which is configured in the Python scripts.
 *
 *                +----------------------------------------------------------------------+
 *                | L2CacheWrapper                                                       |
 *                |                                                                      |
 *                |   +-------------+           +--------------------------+             |
 *           L1 ----> | cpu_side    |---addr--->|         Router           |             |
 *                |   | (Response)  |           |      (by address)        |             |
 *                |   +-------------+           +--------------------------+             |
 *                |                                          |                           |
 *                |        +---------------------------------v-----------------------+   |
 *                |        |            slice_cpuside_ports (VectorRequest)          |   |
 *                |        +---------------------------------------------------------+   |
 *                |          |               |                            |              |
 *                |   +------v------+ +------v------+             +------v------+        |
 *                |   | L2Slice[0]  | | L2Slice[1]  |    ...      | L2Slice[N-1]|        |
 *                |   | (contains   | | (contains   |             | (contains   |        |
 *                |   | inner cache)| | inner cache)|             | inner cache)|        |
 *                |   |-------------| |-------------|             |-------------|        |
 *                |   | mem_side    | | mem_side    |             | mem_side    |        |
 *                |   +------^------+ +------^------+             +------^------+        |
 *                |          |               |                            |              |
 *                |        +-----------------^----------------------------------------+  |
 *                |        |        (Connected to internal CoherentXBar)             |   |
 *                +--------|-------------------------------------------------------------+
 *                         |
 *                         v
 *                    L3 / MemBus
 */
class L2CacheWrapper : public ClockedObject
{
  protected:
    // The legacy sender holds one outstanding prefetch across all slices.
    void processSendPrefetchEvent();
    EventFunctionWrapper sendPrefetchEvent;

    bool prefetch_blocked = false;
    PacketPtr outstanding_prefetch = nullptr;

    /** Route the prefetcher's ready notification to the active sender. */
    void scheduleSendPrefetch(Tick ready = MaxTick);
    bool needPrefetch();

    /** Send or drop clears the slot. Only port rejection needs a retry. */
    void dispatchPrefetch(PortID id, PacketPtr &pending,
                          bool &waiting_for_retry);

  public:
    L2CacheWrapper(const L2CacheWrapperParams &p);
    ~L2CacheWrapper() override;

    Port &getPort(const std::string &if_name,
                  PortID idx = InvalidPortID) override;

    void addCacheAccessor(BaseCache* accessor)
    {
        cache_accessors.push_back(accessor);
    }

    void addSliceAccessor(L2CacheSlice* slice)
    {
        const auto slice_id = slice_accessors.size();
        slice_accessors.push_back(slice);
        slice->setPipeDirWriteStage(pipe_dir_write_stage);
        slice->setDirReadBypass(dirReadBypass);
        slice->setOwnAddrFunc([this, slice_id](Addr addr) -> bool {
            return getSliceId(addr) == static_cast<PortID>(slice_id);
        });
        slice->setGetSetIdxFunc([this](Addr addr) -> Addr {
            Addr slice_bits = popCount(sliceMask);
            Addr set_idx = (addr >> (block_bits + slice_bits)) & setMask;
            return set_idx;
        });
        // Set the function to calculate DataSram bank index for an address
        slice->setGetDataBankIdxFunc([this](Addr addr) -> Addr {
            Addr slice_bits = popCount(sliceMask);
            Addr set_idx = (addr >> (block_bits + slice_bits)) & setMask;
            // Extract lower bits of set index based on number of banks
            return set_idx & (dataSramBanks - 1);
        });
        // Set the function to calculate DirSram bank index for an address
        slice->setGetDirBankIdxFunc([this](Addr addr) -> Addr {
            Addr slice_bits = popCount(sliceMask);
            Addr set_idx = (addr >> (block_bits + slice_bits)) & setMask;
            // Extract lower bits of set index based on number of banks
            return set_idx & (dirSramBanks - 1);
        });
    }

  protected:
    class CPUSidePort : public ResponsePort
    {
      private:
        L2CacheWrapper &owner;
      public:
        CPUSidePort(const std::string &name, L2CacheWrapper &owner);

      protected:
        bool recvTimingReq(PacketPtr pkt) override;
        bool recvTimingSnoopResp(PacketPtr pkt) override;
        void recvFunctional(PacketPtr pkt) override;
        Tick recvAtomic(PacketPtr pkt) override;
        void recvRespRetry() override;
        AddrRangeList getAddrRanges() const override;
    };

    class SliceCPUSidePort : public RequestPort
    {
      private:
        L2CacheWrapper &owner;
        const PortID id;
      public:
        SliceCPUSidePort(const std::string& name, L2CacheWrapper &owner, PortID id);
      protected:
        bool recvTimingResp(PacketPtr pkt) override;
        void recvReqRetry() override;
        void recvRangeChange() override;
        void recvTimingSnoopReq(PacketPtr pkt) override;
        void recvFunctionalSnoop(PacketPtr pkt) override;
        Tick recvAtomicSnoop(PacketPtr pkt) override;
        bool isSnooping() const override { return true;}
    };

    CPUSidePort cpu_side_port;
    std::vector<SliceCPUSidePort> slice_cpuside_ports;
    std::vector<CacheAccessor*> cache_accessors;
    std::vector<L2CacheSlice*> slice_accessors;

  private:
    friend class CPUSidePort;
    friend class SliceCPUSidePort;
    friend class SlicedCacheAccessor;

    /** One slice's input grant for the current arbitration round. */
    struct SelectedPrefetch
    {
        // Winning Receiver or local prefetch buffer.
        prefetch::L2CompositeWithWorkerPrefetcher::OutputSource source;
        uint64_t handle; // Source-local ID of the selected candidate
    };

    /** Per-slice FIFO and request port state retained across cycles. */
    struct SlicePrefetchState
    {
        std::deque<PacketPtr> queue;     // Blocks waiting for the send slot
        PacketPtr pending = nullptr;     // Send slot retained across retries
        bool waitingForRetry = false;    // Port blocked until recvReqRetry()
        Tick lastRequestCycle = MaxTick; // Last upstream request attempt

        /** Fill an empty slot from the FIFO head or bypass an empty FIFO. */
        void fillSendSlot(PacketPtr &incoming);
        /** Give upstream traffic priority on the shared slice port. */
        bool canSend(Tick cycle) const;
        /** Append a packet and return the evicted FIFO head on overflow. */
        PacketPtr enqueueOrOverwrite(PacketPtr incoming, unsigned capacity);
    };

    /** Per-slice traffic counters and queue snapshots at stats dump. */
    struct PrefetchStats : statistics::Group
    {
        PrefetchStats(L2CacheWrapper &owner, unsigned slices);
        void preDumpStats() override;

        const L2CacheWrapper &owner;    // Supplies queue and send slot state
        statistics::Vector accepted;    // Ingress grants including bypass
        statistics::Vector overwritten; // FIFO victims on overflow
        statistics::Vector rejected;    // Failed slice port send attempts
        statistics::Vector sent;        // Sent or filtered at dispatch
        statistics::Vector occupancy;   // Queued packets at dump
        statistics::Vector pending;     // Send slot occupied at dump (0 or 1)
    };

    bool xsRtlPfFrameworkEnabled() const
    {
        return l2CompositePrefetcher &&
               l2CompositePrefetcher->xsRtlPfFrameworkEnabled();
    }

    /** Arbitrate one input per slice and advance every slice's sender. */
    void processSlicePrefetches();
    /** Wake on the earliest source or slice that can make progress. */
    void scheduleSlicePrefetches();
    /** Service one slice's send slot and queue any remaining arrival. */
    void sendSlicePrefetch(PortID id, PacketPtr incoming);
    /** Account for an upstream request on the target slice's shared port. */
    bool recvSliceDemand(PortID id, PacketPtr pkt);
    /** Unblock this slice and give a waiting upstream request first retry. */
    void recvSliceRetry(PortID id);

    const Addr sliceMask;
    const Addr setMask;
    const Addr block_bits;
    const uint64_t pipe_dir_write_stage;
    const bool dirReadBypass;
    const uint64_t dataSramBanks;
    const uint64_t dirSramBanks;
    SlicedCacheAccessor sliced_cache_accessor;
    prefetch::Base *prefetcher;
    prefetch::L2CompositeWithWorkerPrefetcher *l2CompositePrefetcher = nullptr;
    const unsigned prefetchQueueSize; // FIFO capacity per slice, in packets
    // Slice state persists across rounds. Grants are rebuilt each round.
    std::vector<SlicePrefetchState> slicePrefetchStates;
    std::vector<std::optional<SelectedPrefetch>> selectedPrefetchBySlice;
    Tick lastPrefetchCycle = MaxTick; // Last wrapper arbitration cycle
    std::optional<PortID> blockedDemandSlice; // Slice owing an upstream retry
    EventFunctionWrapper slicePrefetchEvent;
    PrefetchStats prefetchStats;

    System* system;

    inline PortID getSliceId(Addr addr) const {
        return ((addr >> block_bits) & sliceMask);
    }

    // Return the last tick of next cycle
    Tick nextCycleLastTick() {
      return clockEdge(Cycles(2)) - 1;
    }

    bool upper_resp_blocked = false;
    bool upper_req_blocked = false;
    std::unordered_set<PortID> resp_waiting_slice;
};

} // namespace gem5

#endif // __MEM_CACHE_XS_L2_L2_CACHE_WRAPPER_HH__
