#include "mem/cache/openllc/openllc.hh"

#include <memory>

#include "base/trace.hh"
#include "debug/OpenLLC.hh"
#include "mem/cache/base.hh"

namespace gem5
{

OpenLLC::OpenLLC(const OpenLLCParams &p)
    : CacheWrapper(p), cache(p.cache), copybackDelay(p.copyback_delay),
      setMask(p.conflict_sets - 1),
      issueEvent([this] { issue(); }, name()),
      retryEvent([this] { retry(); }, name()),
      dataEvent([this] { inner_cpu_port.sendRetryResp(); }, name()),
      stats(this)
{
    fatal_if(!p.conflict_sets || (p.conflict_sets & setMask),
             "OpenLLC conflict_sets must be a power of two");
    if (cache->prefetcher)
        cache->openLLC = this;
    fatal_if(copybackDelay < Cycles(2),
             "Copyback data must complete after S4 allocation");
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
      ADD_STAT(wbAccepted, statistics::units::Count::get(),
               "Buffered eviction headers"),
      ADD_STAT(wbIssued, statistics::units::Count::get(),
               "Eviction headers entering S1"),
      ADD_STAT(wbDone, statistics::units::Count::get(),
               "Completed evictions"),
      ADD_STAT(headerOnly, statistics::units::Count::get(),
               "Evictions without TXDAT"),
      ADD_STAT(txBeats, statistics::units::Count::get(),
               "Reserved TXDAT beats"),
      ADD_STAT(txWait, statistics::units::Cycle::get(),
               "Cycles waiting for TXDAT"),
      ADD_STAT(refillIssued, statistics::units::Count::get(),
               "Writeback refills entering S1"),
      ADD_STAT(refillPriority, statistics::units::Count::get(),
               "Refills issued ahead of eligible headers"),
      ADD_STAT(wbLineRetries, statistics::units::Count::get(),
               "NAKs behind same-line evictions"),
      ADD_STAT(refillFull, statistics::units::Count::get(),
               "Refill buffer full waits"),
      ADD_STAT(pfAccepted, statistics::units::Count::get(),
               "Stash headers buffered"),
      ADD_STAT(pfIssued, statistics::units::Count::get(),
               "Stash headers entering S1"),
      ADD_STAT(pfMiss, statistics::units::Count::get(),
               "Stash MSHRs allocated"),
      ADD_STAT(pfCanceled, statistics::units::Count::get(),
               "Stashes squashed by upstream snoops"),
      ADD_STAT(pfRefill, statistics::units::Count::get(),
               "Stash refills entering S1"),
      ADD_STAT(pfDone, statistics::units::Count::get(),
               "Stashes completed excluding squashes"),
      ADD_STAT(pfHeaderWait, statistics::units::Count::get(),
               "Blocked stash admission attempts"),
      ADD_STAT(headerRetries, statistics::units::Count::get(),
               "Headers retried due to TXREQ arbitration"),
      ADD_STAT(latency, statistics::units::Cycle::get(), "Read accept to return")
{
    accepted.init(Slices);
    issued.init(Slices);
    completed.init(Slices);
    latency.init(32);
}

void
OpenLLC::offerPrefetch(PacketPtr pkt)
{
    assert(!pendingPF && pkt->cmd == MemCmd::HardPFReq);
    pendingPF = pkt;
    ++outstanding;
    if (!admitPrefetch())
        wake();
}

bool
OpenLLC::admitPrefetch()
{
    const Addr block = pendingPF->getBlockAddr(64);
    const unsigned id = sliceOf(block);
    auto &s = slices[id];
    const unsigned free = s.freeRequests();
    if (!free || curTick() < nextHeader ||
        (retrySlice >= 0 && !preferPF && !cacheBlocked &&
         slices[retrySlice].freeRequests())) {
        ++stats.pfHeaderWait;
        preferPF = true;
        return false;
    }
    const unsigned slot = __builtin_ctz(free);
    s.requests[slot] = {pendingPF, curTick(), block, Kind::Stash};
    s.valid |= 1u << slot;
    pendingPF = nullptr;
    pfHeaderUntil = nextHeader = nextCycle();
    preferPF = false;
    ++stats.pfAccepted;
    DPRINTF(OpenLLC, "pfAccept %#x slice=%u\n", block, id);
    wake();
    return true;
}

void
OpenLLC::startPrefetch(const RequestSlot &req, ResponseSlot &resp)
{
    ++stats.pfIssued;
    // Tag and MSHR checks consume S1 even if Classic suppresses the
    // request. A stash header does not write the client directory.
    const auto result = cache->handlePrefetch(
        std::unique_ptr<Packet>(req.pkt), BaseCache::PrefetchIssuePath::OpenLLC,
        clockEdge(Cycles(4)));
    resp.stash = result.mshr;
    resp.pkt = nullptr;
    DPRINTF(OpenLLC, "pfIssue %#x miss=%d hit=%d\n", req.block,
            resp.stash != nullptr,
            result.status == BaseCache::PrefetchOutcome::CacheHit);
    if (resp.stash) {
        ++stats.pfMiss;
        resp.allocate = clockEdge(Cycles(3));
        resp.release = resp.dataReady = MaxTick;
        wake(resp.allocate);
    } else {
        resp.release = clockEdge(Cycles(5));
        wake(resp.release);
    }
}

bool
OpenLLC::deferPrefetch(MSHR *mshr, PacketPtr pkt)
{
    if (!mshr)
        return false;
    auto &s = slices[sliceOf(mshr->blkAddr)];
    for (unsigned bits = s.filling; bits; bits &= bits - 1) {
        auto &r = s.refills[__builtin_ctz(bits)];
        if (r.stash != mshr)
            continue;
        assert(!r.data && !r.issued);
        r.data = pkt;
        // Account for the final data beat and the next arbitration edge.
        r.ready = clockEdge(Cycles(2));
        wake(r.ready);
        DPRINTF(OpenLLC, "pfData %#x\n", r.block);
        return true;
    }
    return false;
}

void
OpenLLC::cancelPrefetch(MSHR *mshr)
{
    // An upstream snoop can squash a prefetch after MSHR allocation.
    const unsigned id = sliceOf(mshr->blkAddr);
    auto &s = slices[id];
    for (unsigned bits = s.filling; bits; bits &= bits - 1) {
        const auto &r = s.refills[__builtin_ctz(bits)];
        if (r.stash == mshr) {
            assert(!r.data);
            s.filling &= ~(bits & -bits);
            for (unsigned slots = s.timed; slots; slots &= slots - 1) {
                auto &resp = s.responses[__builtin_ctz(slots)];
                if (resp.stash == mshr) {
                    s.timed &= ~(slots & -slots);
                    s.occupied &= ~(slots & -slots);
                    ++stats.pfCanceled;
                    finish(id);
                    wake();
                    return;
                }
            }
            panic("Missing stash response");
        }
    }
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

    const Addr block = pkt->getBlockAddr(64);
    const bool demand = read && !pkt->req->isUncacheable() &&
        !pkt->req->isCacheMaintenance();
    const bool eviction = pkt->isWriteback() || cmd == MemCmd::CleanEvict;

    // The upper XBar already serializes ordinary headers. Its local
    // prefetch peer alternates with a retried header under contention.
    const bool pf_turn = pendingPF && preferPF &&
        slices[sliceOf(pendingPF->getAddr())].freeRequests();
    if ((demand || eviction) && (curTick() < pfHeaderUntil || pf_turn)) {
        ++stats.headerRetries;
        retrySlice = id;
        if (!retryEvent.scheduled())
            schedule(retryEvent, nextCycle());
        return false;
    }

    // Classic takes ownership of evictions immediately for functional and
    // snoop visibility. Never let a later request observe that early update.
    for (unsigned bits = s.valid; bits; bits &= bits - 1) {
        const auto &older = s.requests[__builtin_ctz(bits)];
        if (older.block == block && (!demand ||
            (older.kind != Kind::Read && older.kind != Kind::Stash))) {
            if (older.kind != Kind::Read && older.kind != Kind::Stash)
                ++stats.wbLineRetries;
            retrySlice = id;
            return false;
        }
    }
    for (unsigned bits = s.timed; bits; bits &= bits - 1) {
        const auto &resp = s.responses[__builtin_ctz(bits)];
        if (resp.block == block && !(demand && resp.prefetch)) {
            if (!resp.prefetch)
                ++stats.wbLineRetries;
            retrySlice = id;
            return false;
        }
    }
    for (unsigned bits = s.filling; bits; bits &= bits - 1) {
        const auto &r = s.refills[__builtin_ctz(bits)];
        if (r.block == block && !(demand && r.stash)) {
            if (!r.stash)
                ++stats.wbLineRetries;
            retrySlice = id;
            return false;
        }
    }

    const unsigned free = s.freeRequests();
    if ((demand || eviction) && !free) {
        ++stats.full;
        retrySlice = id;
        // A slot may already have been freed at this edge.
        if (s.freedAt == curTick() && !retryEvent.scheduled())
            schedule(retryEvent, nextCycle());
        return false;
    }
    Kind kind = Kind::Read;
    if (!demand) {
        if (eviction) {
            kind = Kind::Header;
            if (pkt->isWriteback() && !cache->inCache(block, pkt->isSecure()))
                kind = Kind::Refill;
            else if (cmd == MemCmd::WritebackDirty)
                kind = Kind::Data;
        }
        if (cacheBlocked || !inner_cpu_port.sendTimingReq(pkt)) {
            cacheBlocked = true;
            retrySlice = id;
            return false;
        }
        if (!eviction)
            return true;
        pkt = nullptr;
    }
    nextHeader = nextCycle();
    const unsigned index = __builtin_ctz(free);
    s.requests[index] = {pkt, curTick(), block, kind};
    s.valid |= 1u << index;
    ++outstanding;
    if (demand) {
        ++stats.accepted[id];
        DPRINTF(OpenLLC, "accept %#x slice=%u\n", block, id);
    } else {
        ++stats.wbAccepted;
        DPRINTF(OpenLLC, "wbAccept %#x slice=%u\n", block, id);
    }
    wake();
    return true;
}

void
OpenLLC::wake(Tick when)
{
    if (!when)
        when = nextCycle();
    if (!issueEvent.scheduled())
        schedule(issueEvent, when);
    else if (when < issueEvent.when())
        reschedule(issueEvent, when);
}

void
OpenLLC::retry()
{
    if (retrySlice < 0 || cacheBlocked)
        return;
    const auto &s = slices[retrySlice];
    if (s.freeRequests()) {
        retrySlice = -1;
        cpu_side_port.sendRetryReq();
    } else if (s.freedAt == curTick() && !retryEvent.scheduled()) {
        // A write completion may have already scheduled this retry when
        // S1 freed a slot on the same edge. It is usable one cycle later.
        schedule(retryEvent, nextCycle());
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
OpenLLC::finishWrite(unsigned id)
{
    ++stats.wbDone;
    finish(id);
}

void
OpenLLC::finish(unsigned id)
{
    if (retrySlice == id && !retryEvent.scheduled())
        schedule(retryEvent, nextCycle());
    if (--outstanding == 0 && drainState() == DrainState::Draining)
        signalDrainDone();
}

// Both RTL FastArbiters advance on selection, even when S1 stalls.
static unsigned
choose(unsigned valid, unsigned &pending)
{
    assert(valid);
    const unsigned rr = pending & valid;
    const unsigned i = __builtin_ctz(rr ? rr : valid);
    pending = valid & ~((2u << i) - 1);
    return i;
}

void
OpenLLC::issue()
{
    bool again = false;
    if (pendingPF) {
        if (admitPrefetch()) {
            cache->schedMemSideSendEvent(nextCycle());
        } else {
            again = slices[sliceOf(pendingPF->getAddr())].freeRequests();
        }
    }
    Tick next = MaxTick;
    for (unsigned id = 0; id < Slices; ++id) {
        auto &s = slices[id];
        unsigned ready = 0;
        for (unsigned bits = s.filling; bits; bits &= bits - 1) {
            const auto &r = s.refills[__builtin_ctz(bits)];
            if (r.ready > curTick()) {
                next = std::min(next, r.ready);
            } else if (r.issued) {
                s.filling &= ~(bits & -bits);
                if (r.stash) {
                    // Remove the reservation first so the callback can
                    // install the line without re-entering the pipeline.
                    assert(r.data);
                    cache->recvTimingResp(r.data);
                    ++stats.pfDone;
                    finish(id);
                } else {
                    finishWrite(id);
                }
            } else {
                ready |= bits & -bits;
            }
        }
        for (unsigned bits = s.timed; bits; bits &= bits - 1) {
            auto &resp = s.responses[__builtin_ctz(bits)];
            if (resp.allocate && resp.allocate <= curTick()) {
                // RefillUnit takes the lowest free slot at S4, after
                // previous refills have had a chance to release entries.
                const unsigned slot = __builtin_ctz(~s.filling);
                assert(slot < s.refills.size());
                s.filling |= 1u << slot;
                s.refills[slot] = {resp.block, resp.dataReady, false,
                                   resp.stash};
                resp.allocate = 0;
                next = std::min(next, resp.dataReady);
            }
            if (resp.release > curTick()) {
                const Tick due = resp.allocate ? resp.allocate : resp.release;
                next = std::min(next, due);
                continue;
            }
            s.timed &= ~(bits & -bits);
            s.occupied &= ~(bits & -bits);
            if (!resp.dataReady) {
                if (resp.prefetch) {
                    ++stats.pfDone;
                    finish(id);
                } else {
                    finishWrite(id);
                }
            }
        }
        RefillSlot *candidate = nullptr;
        if (ready)
            candidate = &s.refills[choose(ready, s.refillPending)];
        if (candidate || (s.valid && !cacheBlocked))
            again |= tryIssue(id, candidate);
    }
    if (again)
        wake();
    else if (next != MaxTick)
        wake(next);
}

void
OpenLLC::startWrite(const RequestSlot &req, ResponseSlot &resp)
{
    ++stats.wbIssued;
    // A writeback occupies S2-S4, then Response until CompDBIDResp
    // has fired. A clean hit needs the returning CompAck as well.
    resp.release = clockEdge(Cycles(req.kind == Kind::Header ? 6 : 5));
    const bool refill = req.kind == Kind::Refill;
    Tick start = 0;
    if (req.kind == Kind::Header) {
        ++stats.headerOnly;
    } else {
        const Tick earliest = clockEdge(copybackDelay);
        start = std::max(earliest, nextTxData);
        nextTxData = start + 2 * clockPeriod();
        stats.txBeats += 2;
        stats.txWait += ticksToCycles(start - earliest);
        if (refill) {
            resp.allocate = clockEdge(Cycles(3));
            resp.dataReady = nextTxData;
        } else {
            resp.release = nextTxData;
        }
    }
    wake(refill ? resp.allocate : resp.release);
    DPRINTF(OpenLLC, "wbIssue %#x slice=%u txStart=%llu refill=%d\n",
            req.block, sliceOf(req.block), start, refill);
}

bool
OpenLLC::conflict(const Slice &s, unsigned set)
{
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
    return false;
}

void
OpenLLC::record(Slice &s, unsigned set, bool refill, bool write)
{
    s.history[curCycle() % 3] = {
        write ? clockEdge(Cycles(2)) : 0, clockEdge(Cycles(4)), set, refill};
}

bool
OpenLLC::tryIssue(unsigned id, RefillSlot *refill)
{
    auto &s = slices[id];
    unsigned eligible = s.valid;
    for (unsigned bits = s.valid; bits; bits &= bits - 1) {
        const auto i = __builtin_ctz(bits);
        if (s.requests[i].accepted == curTick())
            eligible &= ~(1u << i);
    }
    // FastArbiter advances even when the refill wins the shared S1.
    const unsigned i = eligible ? choose(eligible, s.pending) : 0;
    if (refill) {
        const unsigned set = clientSet(refill->block);
        if (conflict(s, set))
            return true;
        record(s, set, true);
        refill->issued = true;
        refill->ready = clockEdge(Cycles(2));
        wake(refill->ready);
        if (refill->stash) {
            ++stats.pfRefill;
            for (unsigned slots = s.timed; slots; slots &= slots - 1) {
                auto &resp = s.responses[__builtin_ctz(slots)];
                if (resp.stash == refill->stash) {
                    resp.release = nextCycle();
                    wake(resp.release);
                    break;
                }
            }
        } else {
            ++stats.refillIssued;
        }
        if (eligible)
            ++stats.refillPriority;
        DPRINTF(OpenLLC, "%s %#x slice=%u headers=%#x\n",
                refill->stash ? "pfRefill" : "refill",
                refill->block, id, eligible);
        return true;
    }
    if (!eligible)
        return true;
    const auto &req = s.requests[i];
    const Addr block = req.block;
    const unsigned set = clientSet(block);
    // A full RefillBuffer blocks every bus task, but never its own drain.
    const unsigned filling = __builtin_popcount(s.filling);
    if (filling + s.history.size() >= s.refills.size()) {
        unsigned potential = 0;
        for (const auto &a : s.history)
            potential += a.release > curTick();
        if (filling + potential >= s.refills.size()) {
            ++stats.refillFull;
            return potential != 0;
        }
    }
    // RequestArb counts potential allocations in S2-S4, including
    // refills. Reads and writebacks already reserved a slot at S1.
    const unsigned reserved = __builtin_popcount(s.occupied);
    unsigned used = reserved + (s.ackUntil > curTick());
    for (const auto &a : s.history)
        used += a.refill && a.release > curTick();
    if (used >= Responses) {
        ++stats.credits;
        // A blocked FastArbiter still rotates every cycle. Only sleep
        // when a single candidate is waiting on an external completion.
        return (s.valid & (s.valid - 1)) || used > reserved;
    }
    if (conflict(s, set))
        return true;
    for (unsigned bits = s.occupied; bits; bits &= bits - 1) {
        if (s.responses[__builtin_ctz(bits)].block == block) {
            ++stats.sameLine;
            return s.valid != (1u << i);
        }
    }

    // A queued prefetch can outlive the MSHR capacity check at dequeue.
    if (req.kind == Kind::Stash && !cache->canPrefetch())
        return true;

    // Bus header delay is paid exactly once, inside Classic.
    if (req.kind == Kind::Read && !inner_cpu_port.sendTimingReq(req.pkt)) {
        ++stats.cacheRetries;
        cacheBlocked = true;
        return false;
    }
    const unsigned slot = __builtin_ctz(~s.occupied);
    s.occupied |= 1u << slot;
    s.responses[slot] = {req.pkt, block, req.accepted};
    record(s, set, false, req.kind != Kind::Stash);
    if (req.kind == Kind::Stash) {
        s.timed |= 1u << slot;
        s.responses[slot].prefetch = true;
        startPrefetch(req, s.responses[slot]);
    } else if (req.kind != Kind::Read) {
        s.timed |= 1u << slot;
        startWrite(req, s.responses[slot]);
    } else {
        ++stats.issued[id];
        stats.queueCycles += ticksToCycles(curTick() - req.accepted);
        DPRINTF(OpenLLC, "issue %#x slice=%u\n", block, id);
    }
    s.freedAt = curTick();
    s.freed = 1u << i;
    s.valid &= ~s.freed;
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
        // The RN acknowledges one cycle after the last beat. The entry
        // stops blocking on the following edge. RXDAT spaces lines by two
        // cycles, so at most one such reservation is live per slice.
        if (data)
            s.ackUntil = clockEdge(Cycles(2));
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
