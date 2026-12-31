#include "mem/cache/xs_l2/L2CacheSlice.hh"

#include "base/trace.hh"
#include "debug/L2CacheSlice.hh"
#include "mem/cache/cache.hh"
#include "mem/packet.hh"
#include "params/CacheWrapper.hh"
#include "sim/eventq.hh"

namespace gem5
{

L2CacheSlice::L2CacheSlice(const L2CacheSliceParams &p)
    : CacheWrapper(p),
      requestBuffer(p.buffer_size),
      reqArb(this),
      trySendEvent([this]{ trySendFromBuffer(); }, name()),
      processResponsesEvent([this]{ processResponses(); }, name(), false,
                            processResponsesPri),
      tickMainPipeEvent([this]{ tickMainPipe(); }, name(), false,
                        tickMainPipePri),
      arbFailRetryEvent([this]{ innerCpuPortRecvReqRetry(); }, name(), false,
                        arbFailRetryPri),
      mainPipe(this, p.pipeline_depth),
      stats(this)
{
}

L2CacheSlice::L2CacheSliceStats::L2CacheSliceStats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(l1ReqArbFail, statistics::units::Count::get(),
             "Number of failed arbitrations in ReqArb for L1 MSHR requests"),
      ADD_STAT(l1ReqEnterPipeFail, statistics::units::Count::get(),
               "Number of failed entrances to L2MainPipe for L1 MSHR requests"),
      ADD_STAT(l1ReqPipeSetConflict, statistics::units::Count::get(),
               "Number of Set Conflicts in L2MainPipe for L1 MSHR requests"),
      ADD_STAT(l1ReqPipeMCP2Stall, statistics::units::Count::get(),
               "Number of MCP2 stalls in L2MainPipe for L1 MSHR requests"),
      ADD_STAT(l1ReqPipeDirSramStall, statistics::units::Count::get(),
               "Number of DirSram stalls in L2MainPipe for L1 MSHR requests"),
      ADD_STAT(pfBlockedByMSHR, statistics::units::Count::get(),
               "Prefetch intake attempts stalled by cache or MSHR pressure"),
      ADD_STAT(pfBlockedByReqBuf, statistics::units::Count::get(),
               "Prefetch intake attempts stalled by request buffer occupancy"),
      ADD_STAT(pfDuplicate, statistics::units::Count::get(),
               "Prefetches matching a buffered request or an existing miss"),
      ADD_STAT(pfRejectedByPolicy, statistics::units::Count::get(),
               "Incoming prefetches rejected by the prefetcher"),
      ADD_STAT(pfEnterMainPipe, statistics::units::Count::get(),
               "Prefetches entering S1"),
      ADD_STAT(pfIssueInMainPipe, statistics::units::Count::get(),
               "Prefetches reaching the S3 lookup"),
      ADD_STAT(pfMSHRAllocated, statistics::units::Count::get(),
               "Prefetch misses allocated at S3"),
      ADD_STAT(pfMSHRAllocFailed, statistics::units::Count::get(),
               "Prefetch misses losing MSHR capacity or bandwidth at S3")
{
}

DrainState
L2CacheSlice::drain()
{
    return requestBuffer.empty() && !mainPipe.hasWork() ?
        DrainState::Drained : DrainState::Draining;
}

void
L2CacheSlice::scheduleTickMainPipe()
{
    if (mainPipe.hasWork() && !tickMainPipeEvent.scheduled()) {
        schedule(tickMainPipeEvent, nextCycle());
    }
}

/* Memory-Side internal logic */
bool
L2CacheSlice::innerMemPortRecvTimingReq(PacketPtr pkt)
{
    return CacheWrapper::innerMemPortRecvTimingReq(pkt);
}

void
L2CacheSlice::memSidePortRecvTimingSnoopReq(PacketPtr pkt)
{
    if (ownsAddr && !ownsAddr(pkt->getAddr())) {
        DPRINTF(L2CacheSlice,
                "Dropping foreign timing snoop for addr %#x on slice %s\n",
                pkt->getAddr(), name());
        return;
    }
    CacheWrapper::memSidePortRecvTimingSnoopReq(pkt);
}

void
L2CacheSlice::memSidePortRecvFunctionalSnoop(PacketPtr pkt)
{
    if (ownsAddr && !ownsAddr(pkt->getAddr())) {
        DPRINTF(L2CacheSlice,
                "Dropping foreign functional snoop for addr %#x on slice %s\n",
                pkt->getAddr(), name());
        return;
    }
    CacheWrapper::memSidePortRecvFunctionalSnoop(pkt);
}

Tick
L2CacheSlice::memSidePortRecvAtomicSnoop(PacketPtr pkt)
{
    if (ownsAddr && !ownsAddr(pkt->getAddr())) {
        DPRINTF(L2CacheSlice,
                "Dropping foreign atomic snoop for addr %#x on slice %s\n",
                pkt->getAddr(), name());
        return 0;
    }
    return CacheWrapper::memSidePortRecvAtomicSnoop(pkt);
}

bool
L2CacheSlice::memSidePortRecvTimingResp(PacketPtr pkt)
{
    DPRINTF(L2CacheSlice, "Got resp from memory side for addr: %#x\n", pkt->getAddr());

    ready_responses.push_back(pkt);

    if (!processResponsesEvent.scheduled()) {
        schedule(processResponsesEvent, nextCycle());
    }

    return true;
}

void
L2CacheSlice::processResponses()
{
    // advance pipeline
    mainPipe.advance(curCycle());

    PacketPtr pkt = ready_responses.empty() ? nullptr : ready_responses.front();

    const auto resources = pkt ?
        mainPipe.getPipelineResources(pkt, TaskSource::L2MSHRGrant) :
        PipelineResources::Free;
    if (pkt &&
        reqArb.arbitrate(TaskSource::L2MSHRGrant, curCycle()) &&
        mainPipe.isTaskAvailable(pkt, TaskSource::L2MSHRGrant, resources))
    {
        DPRINTF(L2CacheSlice, "Building L2 MSHR grant task for addr: %#x\n", pkt->getAddr());
        mainPipe.buildTask(pkt->getAddr(), TaskSource::L2MSHRGrant,
                           resources, pkt);
        scheduleTickMainPipe();
        ready_responses.pop_front();
    }

    // Reschedule for the next cycle if there is more work to do
    if (!ready_responses.empty() && !processResponsesEvent.scheduled()) {
        schedule(processResponsesEvent, nextCycle());
    }
}

void
L2CacheSlice::tickMainPipe()
{
    mainPipe.advance(curCycle());
    scheduleTickMainPipe();
    if (drainState() == DrainState::Draining &&
        requestBuffer.empty() && !mainPipe.hasWork()) {
        signalDrainDone();
    }
}

void
L2CacheSlice::innerMemPortRecvRespRetry()
{
    panic("L2CacheSlice should not receive resp retry from inner L2");
}

/* CPU-Side internal logic */
bool
L2CacheSlice::canIssuePrefetch() const
{
    return cache_accessor->hasL2PrefetchCapacity(mainPipe.pendingPrefetchCount());
}

bool
L2CacheSlice::hasReadyBufferedRequest() const
{
    return requestBuffer.nextReadyIndex(canIssuePrefetch()).has_value();
}

bool
L2CacheSlice::isDuplicatePrefetch(PacketPtr pkt) const
{
    return requestBuffer.hasMatch(pkt, cache_accessor->getBlockSize()) ||
           cache_accessor->hasMatchingL2Miss(pkt);
}

L2CacheSlice::PrefetchAction
L2CacheSlice::checkPrefetch(PacketPtr pkt)
{
    // Duplicates can drain even when the buffer or MSHRs are full.
    const bool duplicate = isDuplicatePrefetch(pkt);
    if (!duplicate) {
        if (!requestBuffer.canAcceptPrefetch()) {
            ++stats.pfBlockedByReqBuf;
            return PrefetchAction::Stall;
        }
        if (!canIssuePrefetch()) {
            ++stats.pfBlockedByMSHR;
            return PrefetchAction::Stall;
        }
    }

    // Apply policy to all requests that can drain, including duplicates.
    if (!cache_accessor->admitL2Prefetch(pkt)) {
        ++stats.pfRejectedByPolicy;
        return PrefetchAction::Drop;
    }
    if (duplicate) {
        ++stats.pfDuplicate;
        return PrefetchAction::Drop;
    }
    return PrefetchAction::Send;
}

void
L2CacheSlice::issuePrefetch(std::unique_ptr<Packet> pkt)
{
    ++stats.pfIssueInMainPipe;
    const auto result = cache_accessor->issueL2Prefetch(std::move(pkt));
    if (result == BaseCache::PrefetchOutcome::Allocated)
        ++stats.pfMSHRAllocated;
    else if (result == BaseCache::PrefetchOutcome::NoMSHR)
        ++stats.pfMSHRAllocFailed;
}

bool
L2CacheSlice::cpuSidePortRecvTimingReq(PacketPtr pkt)
{
    DPRINTF(L2CacheSlice, "Got req from CPU side for addr: %#x\n", pkt->getAddr());

    // Only the wrapper sends HardPFReq, after checking slice admission.
    bool is_prefetch = pkt->cmd.isHWPrefetch();

    // Express snoop packets should bypass any flow control,
    // so always let express snoop packets through even if blocked
    if (pkt->isExpressSnoop()) {
        DPRINTF(L2CacheSlice, "Express snoop request, forwarding directly to inner cache\n");
        return CacheWrapper::cpuSidePortRecvTimingReq(pkt);
    }
    assert(!pending_l1_retry);

    // If the request is from write_queue(WriteBackClean/CleanEvict etc.),
    // we cannot buffer it and just forward it to inner cache
    if (!pkt->needsResponse() && !is_prefetch) {
        if (inner_cache_blocked || hasReadyBufferedRequest()) {
            DPRINTF(L2CacheSlice, "Inner cache busy, rejecting WQ request from CPU side\n");
            pending_l1_retry = true;
            return false;
        }
        // directly send to inner cache
        bool success = innerCpuPortSendTimingReq(pkt, TaskSource::L1WQ);
        if (!success) {
            DPRINTF(L2CacheSlice, "Inner cache busy, rejecting WQ request from CPU side\n");
            inner_cache_blocked = true;
            pending_l1_retry = true;
        } else {
            DPRINTF(L2CacheSlice, "WQ request forwarded to inner cache\n");
        }
        return success;
    }

    // Then the request is from L1 MSHR(ReadEx/ReadShare etc.) or L2 PF,
    // we can buffer it
    TaskSource source = is_prefetch ? TaskSource::L2PF : TaskSource::L1MSHR;
    if (inner_cache_blocked || !requestBuffer.empty()) {
        // If the Wrapper is waiting for inner cache's retry or some pending requestes
        // are in the buffer, we cannot forward it directly to inner cache
        if (requestBuffer.isFull()) {
            DPRINTF(L2CacheSlice, "Buffer full, rejecting request from CPU side\n");
            pending_l1_retry = true;
            return false;
        }
        requestBuffer.push(pkt, source);
        DPRINTF(L2CacheSlice, "Request buffered, buffer size: %d\n", requestBuffer.size());
        return true;
    }
    // If the Wrapper is not waiting for inner cache's retry and
    // there is no pending request in the buffer,
    // we can try to forward it directly to inner cache
    if (!innerCpuPortSendTimingReq(pkt, source)) {
        inner_cache_blocked = true;
        DPRINTF(L2CacheSlice, "Inner cache busy, try buffering request and blocking\n");
        if (requestBuffer.isFull()) {
            DPRINTF(L2CacheSlice, "Buffer full, rejecting request from CPU side\n");
            pending_l1_retry = true;
            return false;
        }
        requestBuffer.push(pkt, source);
        DPRINTF(L2CacheSlice, "Request buffered, buffer size: %d\n", requestBuffer.size());
        return true;
    }
    DPRINTF(L2CacheSlice, "Request forwarded directly to inner cache\n");
    return true;
}

void
L2CacheSlice::innerCpuPortRecvReqRetry()
{
    DPRINTF(L2CacheSlice, "Got req retry from inner cache\n");
    assert(inner_cache_blocked);
    assert(!requestBuffer.empty() || pending_l1_retry);

    // inner cache is not blocked anymore
    inner_cache_blocked = false;

    // resend the request from the buffer
    trySendFromBuffer();
}

void
L2CacheSlice::trySendFromBuffer()
{
    if (inner_cache_blocked)
        return;

    const auto ready_index = requestBuffer.nextReadyIndex(canIssuePrefetch());
    if (ready_index) {
        const auto entry = requestBuffer.at(*ready_index);
        if (!innerCpuPortSendTimingReq(entry.pkt, entry.source)) {
            inner_cache_blocked = true;
            return;
        }
        requestBuffer.pop(*ready_index);
    }

    // Throttling does not generate a port retry. Recheck credits next cycle.
    if (!requestBuffer.empty() && !trySendEvent.scheduled())
        schedule(trySendEvent, nextCycle());

    if (pending_l1_retry && !hasReadyBufferedRequest()) {
        pending_l1_retry = false;
        cpu_side_port.sendRetryReq();
    }
}

/* Send request to inner cache cpu side port */
bool
L2CacheSlice::innerCpuPortSendTimingReq(PacketPtr pkt, TaskSource source)
{
    // Snapshot before the cache can allocate a block or consume the packet.
    const Addr addr = pkt->getAddr();
    if (reqArb.arbitrate(source, curCycle())) {
        const auto resources = mainPipe.getPipelineResources(pkt, source);
        if (mainPipe.isTaskAvailable(pkt, source, resources)) {
            PacketPtr prefetch = nullptr;
            if (source == TaskSource::L2PF) {
                ++stats.pfEnterMainPipe;
                prefetch = pkt;
            } else if (!CacheWrapper::cpuSidePortRecvTimingReq(pkt)) {
                return false;
            }
            mainPipe.buildTask(addr, source, resources, prefetch);
            scheduleTickMainPipe();
            return true;
        }
    }
    schedule(arbFailRetryEvent, nextCycle());
    return false;
}

} // namespace gem5
