#include "mem/cache/openllc/openllc.hh"

#include "base/trace.hh"
#include "debug/OpenLLC.hh"

namespace gem5
{

OpenLLC::OpenLLC(const OpenLLCParams &p)
    : CacheWrapper(p),
      issueEvent([this] { issue(); }, name()),
      retryEvent([this] { retry(); }, name()),
      dataEvent([this] { inner_cpu_port.sendRetryResp(); }, name()),
      stats(this)
{
}

OpenLLC::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(accepted, statistics::units::Count::get(), "Reads buffered"),
      ADD_STAT(issued, statistics::units::Count::get(), "Reads entering S1"),
      ADD_STAT(completed, statistics::units::Count::get(), "Reads returned"),
      ADD_STAT(full, statistics::units::Count::get(), "Request buffer NAKs"),
      ADD_STAT(directory, statistics::units::Count::get(), "S3 write conflicts"),
      ADD_STAT(sameSet, statistics::units::Count::get(), "Client set hazards"),
      ADD_STAT(sameLine, statistics::units::Count::get(), "Line hazards"),
      ADD_STAT(credits, statistics::units::Count::get(), "Response full waits"),
      ADD_STAT(cacheRetries, statistics::units::Count::get(), "Inner cache NAKs"),
      ADD_STAT(dataStalls, statistics::units::Count::get(), "Data bus NAKs"),
      ADD_STAT(queueCycles, statistics::units::Cycle::get(), "Sum of S1 waits"),
      ADD_STAT(latency, statistics::units::Cycle::get(), "Read accept to return")
{
    accepted.init(Slices);
    issued.init(Slices);
    completed.init(Slices);
    latency.init(32);
}

unsigned
OpenLLC::Slice::freeRequests() const
{
    return ((1u << Requests) - 1) & ~valid & ~(freedAt == curTick() ? freed : 0);
}

bool
OpenLLC::cpuSidePortRecvTimingReq(PacketPtr pkt)
{
    // Express snoops must always make progress, including during retries.
    if (pkt->isExpressSnoop() || pkt->cacheResponding() || pkt->isStorePFTrain())
        return inner_cpu_port.sendTimingReq(pkt);

    const unsigned id = sliceOf(pkt->getAddr());
    auto &s = slices[id];
    const auto cmd = pkt->cmd;
    const bool read = cmd == MemCmd::ReadReq || cmd == MemCmd::ReadExReq ||
        cmd == MemCmd::ReadSharedReq || cmd == MemCmd::ReadCleanReq;

    if (!read || pkt->req->isUncacheable() || pkt->req->isCacheMaintenance()) {
        // Keep dirty data visible to Classic snoops. Do not pass an older
        // buffered read of this block on the way to the cache.
        for (unsigned bits = s.valid; bits; bits &= bits - 1) {
            auto older = s.requests[__builtin_ctz(bits)].pkt;
            if (older->getBlockAddr(64) == pkt->getBlockAddr(64)) {
                retrySlice = id;
                return false;
            }
        }
        if (!cacheBlocked && inner_cpu_port.sendTimingReq(pkt))
            return true;
        cacheBlocked = true;
        retrySlice = id;
        return false;
    }

    const unsigned free = s.freeRequests();
    if (!free) {
        ++stats.full;
        retrySlice = id;
        // A slot may already have been freed at this edge.
        if (s.freedAt == curTick() && !retryEvent.scheduled())
            schedule(retryEvent, nextCycle());
        return false;
    }
    const unsigned index = __builtin_ctz(free);
    s.requests[index] = {pkt, curTick()};
    s.valid |= 1u << index;
    ++stats.accepted[id];
    ++outstanding;
    DPRINTF(OpenLLC, "accept %#x slice=%u\n", pkt->getAddr(), id);
    wake();
    return true;
}

void
OpenLLC::wake()
{
    if (!cacheBlocked && !issueEvent.scheduled())
        schedule(issueEvent, nextCycle());
}

void
OpenLLC::retry()
{
    if (retrySlice >= 0 && !cacheBlocked && slices[retrySlice].freeRequests()) {
        retrySlice = -1;
        cpu_side_port.sendRetryReq();
    }
}

void
OpenLLC::innerCpuPortRecvReqRetry()
{
    cacheBlocked = false;
    retry();
    if (outstanding)
        wake();
}

void
OpenLLC::issue()
{
    bool again = false;
    for (unsigned id = 0; id < Slices && !cacheBlocked; ++id) {
        if (slices[id].valid)
            again |= tryIssue(id);
    }
    if (again)
        wake();
}

// Return true only if another arbitration cycle could make progress.
bool
OpenLLC::tryIssue(unsigned id)
{
    auto &s = slices[id];
    unsigned eligible = s.valid;
    for (unsigned bits = s.valid; bits; bits &= bits - 1) {
        const auto i = __builtin_ctz(bits);
        if (s.requests[i].accepted == curTick())
            eligible &= ~(1u << i);
    }
    if (!eligible)
        return true;

    // FastArbiter advances even when RequestArb rejects the chosen task.
    const unsigned rr = s.pending & eligible;
    const unsigned i = __builtin_ctz(rr ? rr : eligible);
    s.pending = eligible & ~((2u << i) - 1);
    const auto &req = s.requests[i];
    const Addr block = req.pkt->getBlockAddr(64);
    const unsigned set = clientSet(block);
    if (s.occupied == (1u << Responses) - 1) {
        ++stats.credits;
        return false; // A completion will wake us.
    }
    for (const auto &a : s.history) {
        if (a.write == curTick()) {
            ++stats.directory;
            return true;
        }
        if (a.release > curTick() && a.set == set) {
            ++stats.sameSet;
            return true;
        }
    }
    for (unsigned bits = s.occupied; bits; bits &= bits - 1) {
        if (s.responses[__builtin_ctz(bits)].block == block) {
            ++stats.sameLine;
            return s.valid != (1u << i);
        }
    }

    // Bus header delay is paid exactly once, inside Classic.
    if (!inner_cpu_port.sendTimingReq(req.pkt)) {
        ++stats.cacheRetries;
        cacheBlocked = true;
        return false;
    }
    const unsigned slot = __builtin_ctz(~s.occupied);
    s.occupied |= 1u << slot;
    s.responses[slot] = {req.pkt, block, req.accepted};
    s.history[curCycle() % 3] = {clockEdge(Cycles(2)), clockEdge(Cycles(4)), set};
    s.freedAt = curTick();
    s.freed = 1u << i;
    s.valid &= ~s.freed;
    ++stats.issued[id];
    stats.queueCycles += ticksToCycles(curTick() - req.accepted);
    DPRINTF(OpenLLC, "issue %#x slice=%u\n", block, id);
    if (retrySlice == id && !retryEvent.scheduled())
        schedule(retryEvent, nextCycle());
    return s.valid != 0;
}

bool
OpenLLC::innerCpuPortRecvTimingResp(PacketPtr pkt)
{
    const bool data = pkt->hasData();
    if (data && curTick() < nextData) {
        ++stats.dataStalls;
        schedule(dataEvent, nextData);
        return false;
    }
    const Addr block = pkt->getBlockAddr(64);
    const unsigned id = sliceOf(block);
    auto &s = slices[id];
    // Resolve the slot before transferring ownership to the requester.
    unsigned match = 0;
    for (unsigned bits = s.occupied; bits; bits &= bits - 1) {
        if (s.responses[__builtin_ctz(bits)].pkt == pkt) {
            match = bits & -bits;
            break;
        }
    }
    // Classic retains stalled responses for functional accesses. Its
    // queue resumes on a local data event or a forwarded upstream retry.
    if (!cpu_side_port.sendTimingResp(pkt))
        return false;
    if (data)
        nextData = clockEdge(Cycles(2));
    if (match) {
        const auto &resp = s.responses[__builtin_ctz(match)];
        s.occupied &= ~match;
        ++stats.completed[id];
        stats.latency.sample(ticksToCycles(curTick() - resp.accepted));
        DPRINTF(OpenLLC, "return %#x slice=%u\n", block, id);
        if (s.valid)
            wake();
        if (--outstanding == 0 && drainState() == DrainState::Draining)
            signalDrainDone();
    }
    return true;
}

DrainState
OpenLLC::drain()
{
    return outstanding ? DrainState::Draining : DrainState::Drained;
}

} // namespace gem5
