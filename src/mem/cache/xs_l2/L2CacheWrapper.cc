#include "mem/cache/xs_l2/L2CacheWrapper.hh"

#include <algorithm>
#include <cmath>

#include "base/trace.hh"
#include "debug/L2CacheWrapper.hh"
#include "sim/system.hh"

namespace gem5
{

L2CacheWrapper::L2CacheWrapper(const L2CacheWrapperParams &p)
    : ClockedObject(p),
      sendPrefetchEvent([this]{ processSendPrefetchEvent(); }, "SendPrefetchEvent"),
      stats(this),
      cpu_side_port(p.name + ".cpu_side", *this),
      sliceMask(p.num_slices - 1),
      setMask((p.cache_size / (1 << p.block_bits) / p.cache_assoc / p.num_slices) - 1),
      block_bits(p.block_bits),
      pipe_dir_write_stage(p.pipe_dir_write_stage),
      dirReadBypass(p.dir_read_bypass),
      dataSramBanks(p.data_sram_banks),
      dirSramBanks(p.dir_sram_banks),
      sliced_cache_accessor(this),
      prefetcher(p.prefetcher),
      system(p.system)
{
    if (p.num_slices == 0 || (p.num_slices & (p.num_slices - 1)) != 0) {
        fatal("L2CacheWrapper: num_slices must be a power of 2.");
    }

    if (p.data_sram_banks == 0 || (p.data_sram_banks & (p.data_sram_banks - 1)) != 0) {
        fatal("L2CacheWrapper: data_sram_banks must be a power of 2.");
    }

    if (p.dir_sram_banks == 0 || (p.dir_sram_banks & (p.dir_sram_banks - 1)) != 0) {
        fatal("L2CacheWrapper: dir_sram_banks must be a power of 2.");
    }

    for (int i = 0; i < p.num_slices; ++i) {
        slice_cpuside_ports.emplace_back(p.name + ".slice_cpuside_ports." + std::to_string(i), *this, i);
    }
    pending_prefetch_by_slice.resize(p.num_slices);
    prefetch_blocked_by_slice.assign(p.num_slices, false);
    prefetch_granted_by_slice.assign(p.num_slices, false);
    if (prefetcher) {
        prefetcher->setParentInfo(system, getProbeManager(), &sliced_cache_accessor, 1 << block_bits);
        prefetcher->setPacketReadyCallback(
            [this](Tick ready) { scheduleSendPrefetch(ready); });
        prefetcher->setPacketAdmissionCallback([this](Addr addr) {
            return !prefetch_granted_by_slice[getSliceId(addr)];
        });
    }
}

L2CacheWrapper::L2CacheWrapperStats::L2CacheWrapperStats(
    statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(prefetchQueueEnqueues, statistics::units::Count::get(),
               "Prefetch candidates enqueued into per-slice cover queues"),
      ADD_STAT(prefetchQueueOverwrites, statistics::units::Count::get(),
               "Oldest prefetch candidates overwritten in full per-slice queues"),
      ADD_STAT(prefetchSliceBlocked, statistics::units::Count::get(),
               "Prefetch sends rejected by a slice")
{
}

bool
L2CacheWrapper::needPrefetch()
{
    const bool has_sendable_buffered_request = [&] {
        for (PortID i = 0; i < pending_prefetch_by_slice.size(); ++i) {
            if (!pending_prefetch_by_slice[i].empty() &&
                !prefetch_blocked_by_slice[i] &&
                !upper_req_blocked) {
                return true;
            }
        }
        return false;
    }();
    return has_sendable_buffered_request ||
        (prefetcher && prefetcher->nextPrefetchReadyTime() != MaxTick);
}

void
L2CacheWrapper::scheduleSendPrefetch(Tick ready)
{
    if (!needPrefetch())
        return;

    Tick nextReady = prefetcher ? prefetcher->nextPrefetchReadyTime() : MaxTick;
    for (PortID i = 0; i < pending_prefetch_by_slice.size(); ++i) {
        if (!pending_prefetch_by_slice[i].empty() &&
            !prefetch_blocked_by_slice[i] &&
            !upper_req_blocked) {
            nextReady = std::min(nextReady, curTick());
        }
    }
    if (ready != MaxTick)
        nextReady = std::min(nextReady, ready);
    Tick sendTick = std::max(nextCycleLastTick(), nextReady);
    if (prefetcher) {
        const Tick deadline = prefetcher->nextPrefetchDeadline();
        // Sample clocked prefetch outputs in their current cycle. Repeated
        // readiness notifications must not postpone this sampling forever.
        // A losing CDP pulse expires; a BOP request can remain pending.
        if (deadline > curTick())
            sendTick = std::min(sendTick, deadline);
    }

    if (!sendPrefetchEvent.scheduled())
        schedule(sendPrefetchEvent, sendTick);
    else if (sendPrefetchEvent.when() != sendTick)
        reschedule(sendPrefetchEvent, sendTick);
}

void
L2CacheWrapper::processSendPrefetchEvent()
{
    std::fill(prefetch_granted_by_slice.begin(),
              prefetch_granted_by_slice.end(), false);
    // Drain all candidates ready this cycle into bank-local overwrite queues.
    // A full queue replaces its oldest candidate, matching the RTL cover queue.
    const size_t max_drain = pending_prefetch_by_slice.size() *
                             PrefetchQueueCapacity;
    size_t drained = 0;
    while (prefetcher && prefetcher->hasPendingPacket() &&
           prefetcher->nextPrefetchReadyTime() <= curTick() &&
           drained < max_drain) {
        PacketPtr pkt = prefetcher->getPacket();
        if (!pkt) {
            break;
        }
        const auto slice_id = getSliceId(pkt->getAddr());
        auto &queue = pending_prefetch_by_slice[slice_id];
        if (queue.size() == PrefetchQueueCapacity) {
            delete queue.front();
            queue.pop_front();
            stats.prefetchQueueOverwrites++;
        }
        queue.push_back(pkt);
        // Receiver/BOP outputs have priority over a simultaneous CDP pulse
        // targeting this bank, even though the cover queue can overwrite.
        prefetch_granted_by_slice[slice_id] = true;
        stats.prefetchQueueEnqueues++;
        ++drained;
    }

    // Each slice arbitrates its own head independently. A rejected PF stalls
    // only that slice; other banks can continue to accept prefetches and demand.
    for (PortID slice_id = 0; slice_id < pending_prefetch_by_slice.size();
         ++slice_id) {
        auto &queue = pending_prefetch_by_slice[slice_id];
        if (queue.empty() || prefetch_blocked_by_slice[slice_id] ||
            upper_req_blocked) {
            continue;
        }

        PacketPtr pkt = queue.front();
        if (slice_cpuside_ports[slice_id].sendTimingReq(pkt)) {
            queue.pop_front();
        } else {
            prefetch_blocked_by_slice[slice_id] = true;
            stats.prefetchSliceBlocked++;
        }
    }
    scheduleSendPrefetch();
}

Port &
L2CacheWrapper::getPort(const std::string &if_name, PortID idx)
{
    if (if_name == "cpu_side") {
        return cpu_side_port;
    } else if (if_name == "slice_cpuside_ports") {
        if (idx >= slice_cpuside_ports.size()) {
            panic("L2CacheWrapper: %s: unknown index %d", if_name, idx);
        }
        return slice_cpuside_ports[idx];
    } else {
        return ClockedObject::getPort(if_name, idx);
    }
}

// --- CPUSidePort ---
L2CacheWrapper::CPUSidePort::CPUSidePort(const std::string &name, L2CacheWrapper &owner)
    : ResponsePort(name), owner(owner) {}

bool
L2CacheWrapper::CPUSidePort::recvTimingSnoopResp(PacketPtr pkt)
{
    DPRINTF(L2CacheWrapper, "Got timing snoop resp for addr %#x, forwarding to CPU\n", pkt->getAddr());
    auto slice_id = owner.getSliceId(pkt->getAddr());
    return owner.slice_cpuside_ports[slice_id].sendTimingSnoopResp(pkt);
}

Tick
L2CacheWrapper::CPUSidePort::recvAtomic(PacketPtr pkt)
{
    auto slice_id = owner.getSliceId(pkt->getAddr());
    DPRINTF(L2CacheWrapper, "Got atomic req for addr %#x, routing to slice %d\n", pkt->getAddr(), slice_id);
    return owner.slice_cpuside_ports[slice_id].sendAtomic(pkt);
}

void
L2CacheWrapper::CPUSidePort::recvFunctional(PacketPtr pkt)
{
    auto slice_id = owner.getSliceId(pkt->getAddr());
    DPRINTF(L2CacheWrapper, "Got functional req for addr %#x, routing to slice %d\n", pkt->getAddr(), slice_id);
    owner.slice_cpuside_ports[slice_id].sendFunctional(pkt);
}

bool
L2CacheWrapper::CPUSidePort::recvTimingReq(PacketPtr pkt)
{
    auto slice_id = owner.getSliceId(pkt->getAddr());
    DPRINTF(L2CacheWrapper, "Got timing req for addr %#x, routing to slice %d\n", pkt->getAddr(), slice_id);

    if (owner.upper_req_blocked ||
        owner.prefetch_blocked_by_slice[slice_id] ||
        !owner.slice_cpuside_ports[slice_id].sendTimingReq(pkt)) {
        DPRINTF(L2CacheWrapper, "Slice %d is busy, blocking CPU side\n", slice_id);
        owner.upper_req_blocked = true;
        owner.upper_req_blocked_slice = slice_id;
        return false;
    }

    owner.scheduleSendPrefetch();
    return true;
}

void
L2CacheWrapper::CPUSidePort::recvRespRetry()
{
    // The component below the wrapper (a slice) is now ready.
    DPRINTF(L2CacheWrapper, "Got retry from CPU. This should ideally not happen frequently.\n");
    assert(owner.upper_resp_blocked);
    assert(owner.resp_waiting_slice.size() > 0);

    owner.upper_resp_blocked = false;
    auto slice_ids = owner.resp_waiting_slice;
    for (auto slice_id : slice_ids) {
        owner.slice_cpuside_ports[slice_id].sendRetryResp();
    }
}

AddrRangeList
L2CacheWrapper::CPUSidePort::getAddrRanges() const
{
    return owner.slice_cpuside_ports[0].getAddrRanges();
}


// --- SliceCPUSidePort ---
L2CacheWrapper::SliceCPUSidePort::SliceCPUSidePort(const std::string& name, L2CacheWrapper &owner, PortID id)
    : RequestPort(name), owner(owner), id(id) {}

void
L2CacheWrapper::SliceCPUSidePort::recvTimingSnoopReq(PacketPtr pkt)
{
    DPRINTF(L2CacheWrapper, "Got timing snoop req for addr %#x from slice %d,"
                            " forwarding to CPU\n", pkt->getAddr(), id);
    owner.cpu_side_port.sendTimingSnoopReq(pkt);
}

void
L2CacheWrapper::SliceCPUSidePort::recvFunctionalSnoop(PacketPtr pkt)
{
    DPRINTF(L2CacheWrapper, "Got functional snoop req for addr %#x from slice %d,"
                            " forwarding to CPU\n", pkt->getAddr(), id);
    owner.cpu_side_port.sendFunctionalSnoop(pkt);
}

Tick
L2CacheWrapper::SliceCPUSidePort::recvAtomicSnoop(PacketPtr pkt)
{
    DPRINTF(L2CacheWrapper, "Got atomic snoop req for addr %#x from slice %d,"
                            " forwarding to CPU\n", pkt->getAddr(), id);
    return owner.cpu_side_port.sendAtomicSnoop(pkt);
}

bool
L2CacheWrapper::SliceCPUSidePort::recvTimingResp(PacketPtr pkt)
{
    DPRINTF(L2CacheWrapper, "Got timing resp for addr %#x from slice %d, forwarding to CPU\n", pkt->getAddr(), id);
    if (owner.upper_resp_blocked) {
        DPRINTF(L2CacheWrapper, "Upper resp is blocked, dropping resp for addr %#x\n", pkt->getAddr());
        owner.resp_waiting_slice.insert(id);
        return false;
    }
    bool success = owner.cpu_side_port.sendTimingResp(pkt);
    if (!success) {
        owner.resp_waiting_slice.insert(id);
        owner.upper_resp_blocked = true;
    } else {
        owner.resp_waiting_slice.erase(id);
    }
    return success;
}

void
L2CacheWrapper::SliceCPUSidePort::recvReqRetry()
{
    assert(owner.prefetch_blocked_by_slice[id] ||
           (owner.upper_req_blocked && owner.upper_req_blocked_slice == id));
    DPRINTF(L2CacheWrapper, "Got retry from slice %d\n", id);
    if (owner.prefetch_blocked_by_slice[id]) {
        owner.prefetch_blocked_by_slice[id] = false;
        owner.scheduleSendPrefetch();
    }
    if (owner.upper_req_blocked && owner.upper_req_blocked_slice == id) {
        owner.upper_req_blocked = false;
        owner.upper_req_blocked_slice = InvalidPortID;
        owner.cpu_side_port.sendRetryReq();
    }
}

void
L2CacheWrapper::SliceCPUSidePort::recvRangeChange()
{
    DPRINTF(L2CacheWrapper, "Got range change from slice %d. Propagating to CPU.\n", id);
    owner.cpu_side_port.sendRangeChange();
}

} // namespace gem5
