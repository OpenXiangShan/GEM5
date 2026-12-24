#include "mem/cache/xs_l2/L2CacheWrapper.hh"

#include <algorithm>
#include <cmath>
#include <utility>

#include "base/cprintf.hh"
#include "base/trace.hh"
#include "debug/L2CacheWrapper.hh"
#include "sim/system.hh"

namespace gem5
{

L2CacheWrapper::L2CacheWrapper(const L2CacheWrapperParams &p)
    : ClockedObject(p),
      sendPrefetchEvent([this]{ processSendPrefetchEvent(); }, "SendPrefetchEvent"),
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
      prefetchQueueSize(p.prefetch_queue_size),
      slicePrefetchEvent([this] { processSlicePrefetches(); },
                         name() + ".slicePrefetch", false,
                         Event::CPU_Tick_Pri + 1),
      prefetchStats(*this, p.num_slices),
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
    if (prefetcher) {
        prefetcher->setParentInfo(system, getProbeManager(), &sliced_cache_accessor, 1 << block_bits);
        l2CompositePrefetcher =
            dynamic_cast<prefetch::L2CompositeWithWorkerPrefetcher *>(prefetcher);
        if (xsRtlPfFrameworkEnabled()) {
            fatal_if(prefetchQueueSize == 0,
                     "%s: prefetch_queue_size must be positive", name());
            slicePrefetchStates.resize(p.num_slices);
            selectedPrefetchBySlice.resize(p.num_slices);
        }
        prefetcher->setPacketReadyCallback(
            [this](Tick ready) { scheduleSendPrefetch(ready); });
    }
}

L2CacheWrapper::~L2CacheWrapper()
{
    if (sendPrefetchEvent.scheduled())
        deschedule(sendPrefetchEvent);
    if (slicePrefetchEvent.scheduled())
        deschedule(slicePrefetchEvent);
    delete outstanding_prefetch;
    for (auto &slice : slicePrefetchStates) {
        delete slice.pending;
        for (auto pkt : slice.queue)
            delete pkt;
    }
}

L2CacheWrapper::PrefetchStats::PrefetchStats(L2CacheWrapper &wrapper,
                                           unsigned slices)
    : statistics::Group(&wrapper, "slicePrefetch"),
      owner(wrapper),
      ADD_STAT(accepted, statistics::units::Count::get(),
               "Prefetches accepted at each slice FIFO ingress"),
      ADD_STAT(overwritten, statistics::units::Count::get(),
               "Queued prefetches overwritten on FIFO full"),
      ADD_STAT(rejected, statistics::units::Count::get(),
               "Prefetch send attempts rejected by each slice"),
      ADD_STAT(sent, statistics::units::Count::get(),
               "Prefetches sent or filtered at each slice"),
      ADD_STAT(occupancy, statistics::units::Count::get(),
               "Prefetch FIFO entries still occupied at dump"),
      ADD_STAT(pending, statistics::units::Count::get(),
               "Prefetches still occupying the send slot at dump")
{
    for (auto *stat : {&accepted, &overwritten, &rejected, &sent,
                       &occupancy, &pending}) {
        stat->init(slices);
        for (unsigned id = 0; id < slices; ++id)
            stat->subname(id, csprintf("slice%u", id));
    }
}

void
L2CacheWrapper::PrefetchStats::preDumpStats()
{
    for (unsigned id = 0; id < owner.slicePrefetchStates.size(); ++id) {
        const auto &slice = owner.slicePrefetchStates[id];
        occupancy[id] = slice.queue.size();
        pending[id] = slice.pending != nullptr;
    }
}

bool
L2CacheWrapper::needPrefetch()
{
    return prefetcher && (prefetcher->nextPrefetchReadyTime() != MaxTick ||
                          outstanding_prefetch) && !prefetch_blocked;
}

void
L2CacheWrapper::scheduleSendPrefetch(Tick ready)
{
    if (xsRtlPfFrameworkEnabled()) {
        scheduleSlicePrefetches();
    } else {
        if (!needPrefetch())
            return;

        Tick nextReady = outstanding_prefetch ? curTick() :
            prefetcher->nextPrefetchReadyTime();
        if (ready != MaxTick)
            nextReady = std::min(nextReady, ready);
        const Tick sendTick = std::max(nextCycleLastTick(), nextReady);

        if (!sendPrefetchEvent.scheduled())
            schedule(sendPrefetchEvent, sendTick);
        else if (sendPrefetchEvent.when() != sendTick)
            reschedule(sendPrefetchEvent, sendTick);
    }
}

void
L2CacheWrapper::dispatchPrefetch(PortID id, PacketPtr &pending,
                                 bool &waiting_for_retry)
{
    assert(pending && !waiting_for_retry);
    using Action = L2CacheSlice::PrefetchAction;
    switch (slice_accessors[id]->checkPrefetch(pending)) {
      case Action::Stall:
        return;
      case Action::Drop:
        delete pending;
        break;
      case Action::Send:
        if (!slice_cpuside_ports[id].sendTimingReq(pending)) {
            waiting_for_retry = true;
            return;
        }
        break;
    }
    pending = nullptr;
}

void
L2CacheWrapper::processSendPrefetchEvent()
{
    if (prefetch_blocked) {
        return;
    }

    if (!outstanding_prefetch && prefetcher && prefetcher->hasPendingPacket() &&
        prefetcher->nextPrefetchReadyTime() <= curTick()) {
        outstanding_prefetch = prefetcher->getPacket();
    }

    if (!outstanding_prefetch) {
        scheduleSendPrefetch();
        return;
    }

    auto pkt = outstanding_prefetch;

    auto slice_id = getSliceId(pkt->getAddr());

    if (upper_req_blocked) {
        DPRINTF(L2CacheWrapper, "Upper req is blocked, holding prefetch %#x\n",
                pkt->getAddr());
        return;
    }

    dispatchPrefetch(slice_id, outstanding_prefetch, prefetch_blocked);
    if (!prefetch_blocked)
        scheduleSendPrefetch();
}

void
L2CacheWrapper::scheduleSlicePrefetches()
{
    // Queued packets can drain even when every source buffer is empty.
    Tick readyTick = l2CompositePrefetcher->nextOutputReadyTime();
    for (std::size_t id = 0; id < slicePrefetchStates.size(); ++id) {
        const auto &slice = slicePrefetchStates[id];
        if ((!slice.pending && !slice.queue.empty()) ||
            (slice.pending && !slice.waitingForRetry)) {
            readyTick = std::min(readyTick, curTick());
            break;
        }
    }
    if (readyTick == MaxTick)
        return;

    // Clock-edge arbitration runs after ordinary demand events at that edge.
    // Use the same cycle numbering as L2CacheSlice's request arbiter.
    Tick sendTick = lastPrefetchCycle == curCycle() ? nextCycle() : clockEdge();
    if (readyTick > sendTick) {
        sendTick += cyclesToTicks(ticksToCycles(readyTick - sendTick));
    }
    if (!slicePrefetchEvent.scheduled())
        schedule(slicePrefetchEvent, sendTick);
    else if (sendTick < slicePrefetchEvent.when())
        reschedule(slicePrefetchEvent, sendTick);
}

void
L2CacheWrapper::processSlicePrefetches()
{
    lastPrefetchCycle = curCycle();

    // Route by PA. The first candidate for each slice wins its input.
    std::fill(selectedPrefetchBySlice.begin(), selectedPrefetchBySlice.end(),
              std::nullopt);
    const Tick now = curTick();
    for (const auto source : prefetch::L2CompositeWithWorkerPrefetcher::outputPriority) {
        const auto candidate = l2CompositePrefetcher->peekReadyPrefetch(source, now);
        if (!candidate) {
            continue;
        }

        auto &selectedPrefetch = selectedPrefetchBySlice[getSliceId(candidate->paddr)];
        if (!selectedPrefetch) {
            selectedPrefetch = SelectedPrefetch{source, candidate->handle};
        }
    }

    // Take only the winners and advance slices even without new arrivals.
    for (std::size_t id = 0; id < slicePrefetchStates.size(); ++id) {
        PacketPtr incoming = nullptr;
        if (const auto &selectedPrefetch = selectedPrefetchBySlice[id]) {
            incoming = l2CompositePrefetcher->takeReadyPrefetch(
                selectedPrefetch->source, selectedPrefetch->handle);
            if (incoming) {
                assert(getSliceId(incoming->getAddr()) == id);
                ++prefetchStats.accepted[id];
                DPRINTF(L2CacheWrapper,
                        "Slice %d accepted prefetch %#x at ingress\n",
                        static_cast<PortID>(id), incoming->getAddr());
            }
        }
        sendSlicePrefetch(id, incoming);
    }
    scheduleSlicePrefetches();
}

void
L2CacheWrapper::SlicePrefetchState::fillSendSlot(PacketPtr &incoming)
{
    if (pending)
        return;

    // Prefer the FIFO head. Only an empty FIFO allows bypass.
    if (queue.empty()) {
        pending = std::exchange(incoming, nullptr);
    } else {
        pending = queue.front();
        queue.pop_front();
    }
}

bool
L2CacheWrapper::SlicePrefetchState::canSend(Tick cycle) const
{
    return pending && !waitingForRetry && lastRequestCycle != cycle;
}

PacketPtr
L2CacheWrapper::SlicePrefetchState::enqueueOrOverwrite(PacketPtr incoming,
                                                       unsigned capacity)
{
    PacketPtr victim = nullptr;
    if (queue.size() == capacity) {
        victim = queue.front();
        queue.pop_front();
    }
    queue.push_back(incoming);
    return victim;
}

void
L2CacheWrapper::sendSlicePrefetch(PortID id, PacketPtr incoming)
{
    auto &slice = slicePrefetchStates[id];
    const bool slotWasOccupied = slice.pending != nullptr;
    slice.fillSendSlot(incoming);
    if (slice.canSend(curCycle())) {
        const Addr addr = slice.pending->getAddr();
        dispatchPrefetch(id, slice.pending, slice.waitingForRetry);
        if (!slice.pending) {
            ++prefetchStats.sent[id];
            DPRINTF(L2CacheWrapper, "Slice %d consumed prefetch %#x\n",
                    id, addr);
            // Refill only if the FIFO has yet to advance this cycle.
            if (slotWasOccupied)
                slice.fillSendSlot(incoming);
        } else if (slice.waitingForRetry) {
            ++prefetchStats.rejected[id];
            DPRINTF(L2CacheWrapper,
                    "Slice %d rejected prefetch %#x; awaiting retry\n",
                    id, addr);
        }
    }

    // An incoming packet left after filling the slot goes into the FIFO.
    if (incoming) {
        if (auto *victim = slice.enqueueOrOverwrite(incoming, prefetchQueueSize)) {
            DPRINTF(L2CacheWrapper,
                    "Slice %d overwrote prefetch %#x with %#x\n",
                    id, victim->getAddr(), incoming->getAddr());
            delete victim;
            ++prefetchStats.overwritten[id];
        }
    }
}

bool
L2CacheWrapper::recvSliceDemand(PortID id, PacketPtr pkt)
{
    auto &slice = slicePrefetchStates[id];
    assert(!blockedDemandSlice);
    if (!slice.waitingForRetry) {
        // An upstream attempt uses the port even when the slice rejects it.
        slice.lastRequestCycle = curCycle();
        if (slice_cpuside_ports[id].sendTimingReq(pkt))
            return true;
        slice.waitingForRetry = true;
    }

    // Demand either reached a blocked slice or is waiting for the slice to
    // release a rejected prefetch. Other slices keep their own retry state.
    blockedDemandSlice = id;
    return false;
}

void
L2CacheWrapper::recvSliceRetry(PortID id)
{
    auto &slice = slicePrefetchStates[id];
    assert(slice.waitingForRetry);
    slice.waitingForRetry = false;
    if (blockedDemandSlice == id) {
        blockedDemandSlice.reset();
        cpu_side_port.sendRetryReq();
    }
    scheduleSlicePrefetches();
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

    if (owner.xsRtlPfFrameworkEnabled()) {
        if (pkt->isExpressSnoop())
            return owner.slice_cpuside_ports[slice_id].sendTimingReq(pkt);
        return owner.recvSliceDemand(slice_id, pkt);
    } else {
        if (owner.prefetch_blocked ||
            !owner.slice_cpuside_ports[slice_id].sendTimingReq(pkt)) {
            DPRINTF(L2CacheWrapper, "Slice %d is busy, blocking CPU side\n",
                    slice_id);
            owner.upper_req_blocked = true;
            return false;
        }

        owner.scheduleSendPrefetch();
        return true;
    }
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
    if (owner.xsRtlPfFrameworkEnabled()) {
        owner.recvSliceRetry(id);
    } else {
        assert(owner.prefetch_blocked || owner.upper_req_blocked);
        DPRINTF(L2CacheWrapper, "Got retry from slice %d\n", id);
        if (owner.prefetch_blocked) {
            owner.prefetch_blocked = false;
            owner.scheduleSendPrefetch();
        }
        if (owner.upper_req_blocked) {
            owner.upper_req_blocked = false;
            owner.cpu_side_port.sendRetryReq();
            owner.scheduleSendPrefetch();
        }
    }
}

void
L2CacheWrapper::SliceCPUSidePort::recvRangeChange()
{
    DPRINTF(L2CacheWrapper, "Got range change from slice %d. Propagating to CPU.\n", id);
    owner.cpu_side_port.sendRangeChange();
}

} // namespace gem5
