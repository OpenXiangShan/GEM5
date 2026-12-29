#include "mem/baiyang/baiyang.hh"

#include <algorithm>

#include "debug/Baiyang.hh"
#include "mem/baiyang/mapping.hh"
#include "mem/packet_access.hh"
#include "params/Baiyang.hh"
#include "sim/core.hh"
#include "sim/system.hh"

namespace gem5::memory
{

namespace
{

constexpr Tick ReferenceHz = 3'000'000'000ULL;
constexpr Addr LineMask = YuQuan::LineBytes - 1;
constexpr unsigned StallLimit = 1'000'000;

// Packet::trySatisfyFunctional skips masked writes. Copy only the
// overlapping enabled bytes when updating pending data or a held response.
void
copyFunctionalBytes(PacketPtr src, PacketPtr dst,
                    const std::vector<bool> &src_mask = {},
                    const std::vector<bool> &dst_mask = {})
{
    if (src->isSecure() != dst->isSecure())
        return;
    const Addr start = std::max(src->getAddr(), dst->getAddr());
    const Addr end = std::min(src->getAddr() + src->getSize(),
                             dst->getAddr() + dst->getSize());
    if (start >= end)
        return;

    const auto *from = src->getConstPtr<uint8_t>();
    // The destination may be a pending masked write, for which getPtr()
    // rejects access. Only the enabled bytes of its buffer are modified.
    auto *to = const_cast<uint8_t *>(dst->getConstPtr<uint8_t>());
    for (Addr addr = start; addr < end; ++addr) {
        const Addr i = addr - src->getAddr(), j = addr - dst->getAddr();
        if ((src_mask.empty() || src_mask[i]) &&
            (dst_mask.empty() || dst_mask[j]))
            to[j] = from[i];
    }
}

} // anonymous namespace

void
Baiyang::ResponseQueue::applyMaskedWrite(PacketPtr pkt)
{
    for (const auto &entry : transmitList) {
        if (entry.pkt->isRead() && entry.pkt->hasData())
            copyFunctionalBytes(pkt, entry.pkt, pkt->req->getByteEnable());
    }
}

Baiyang::MemoryPort::MemoryPort(Baiyang &owner)
    : QueuedResponsePort(owner.name() + ".port", queue), mem(owner),
      queue(owner, *this)
{}

AddrRangeList
Baiyang::MemoryPort::getAddrRanges() const
{
    return {mem.getAddrRange()};
}

Tick
Baiyang::MemoryPort::recvAtomic(PacketPtr pkt)
{
    mem.access(pkt);
    return pkt->cacheResponding() ? 0 : mem.atomicLatency;
}

bool
Baiyang::MemoryPort::recvTimingReq(PacketPtr pkt)
{
    return mem.recvTimingReq(pkt);
}

void
Baiyang::MemoryPort::recvFunctional(PacketPtr pkt)
{
    mem.recvFunctional(pkt);
}

Baiyang::Baiyang(const BaiyangParams &params)
    : AbstractMemory(params), port(*this), queueSize(params.queue_size),
      atomicLatency(params.atomic_latency), axi(params.axi_outstanding),
      clockEvent([this] { step(); }, name())
{}

Baiyang::~Baiyang() = default;

Port &
Baiyang::getPort(const std::string &if_name, PortID idx)
{
    return if_name == "port" ? port : AbstractMemory::getPort(if_name, idx);
}

void
Baiyang::init()
{
    AbstractMemory::init();
    const auto range = getAddrRange();
    fatal_if(!port.isConnected() || !queueSize || isNull(),
             "%s requires a connected port, a request queue and backing RAM",
             name());
    fatal_if(range.interleaved() || ((range.start() | range.end()) & LineMask) ||
                 range.end() > YuQuan::AddressLimit,
             "%s requires a 64-byte aligned contiguous range below 32 GiB",
             name());
    fatal_if(system()->cacheLineSize() != YuQuan::LineBytes,
             "%s requires 64-byte cache lines", name());
    fatal_if(axi.empty() || axi.size() > 256,
             "%s requires axi_outstanding in [1, 256]", name());
    rtl = std::make_unique<YuQuan>(range.start(), range.size(), BaiyangMap3,
                                  this, readRam, writeRam);
    port.sendRangeChange();
}

void
Baiyang::startClock()
{
    if (!clockEvent.scheduled() && system()->isTimingMode())
        schedule(clockEvent, curTick());
}

void Baiyang::startup() { startClock(); }
void Baiyang::drainResume() { startClock(); }

DrainState
Baiyang::drain()
{
    // RespPacketQueue participates in the drain independently.
    return dataDrained() ? DrainState::Drained : DrainState::Draining;
}

bool
Baiyang::dataDrained() const
{
    return pending.empty() && !inFlight && rtl && rtl->dataIdle();
}

bool
Baiyang::readRam(void *owner, uint64_t off, uint32_t *data)
{
    auto &mem = *static_cast<Baiyang *>(owner);
    panic_if(!mem.pmemAddr, "Baiyang DFI read before backing store binding");
    auto *bytes = mem.pmemAddr + off;
    for (unsigned i = 0; i < 8; ++i) {
        data[i] = 0;
        for (unsigned j = 0; j < 4; ++j)
            data[i] |= uint32_t(bytes[i*4 + j]) << (j*8);
    }
    return true;
}

bool
Baiyang::writeRam(void *owner, uint64_t off, const uint32_t *data,
                  uint32_t enable)
{
    auto &mem = *static_cast<Baiyang *>(owner);
    panic_if(!mem.pmemAddr, "Baiyang DFI write before backing store binding");
    const Addr addr = mem.range.start() + off, line = addr & ~LineMask;
    const auto it = std::find_if(mem.axi.begin(), mem.axi.end(),
        [line](const Burst &b) {
            return b.request && b.line == line && b.request->pkt->isWrite();
        });
    const unsigned half = (addr - line) / YuQuan::BeatBytes;
    panic_if(it == mem.axi.end() || (it->commitBeats & (1U << half)),
             "Unexpected shared RAM commit at %#x", addr);
    const unsigned offInLine = addr - line;
    panic_if(enable != uint32_t(it->payload.mask >> offInLine),
             "DFI write mask mismatch at %#x", addr);
    auto *pkt = it->request->pkt;
    for (unsigned i = 0; i < YuQuan::BeatBytes; ++i) {
        if ((enable >> i) & 1U) {
            const uint8_t byte = data[i / 4] >> (8 * (i % 4));
            panic_if(byte != it->payload.bytes[offInLine + i],
                     "DFI write data mismatch at %#x", addr + i);
            // A later functional write may have updated the pending Packet.
            // It wins over the previously latched AXI payload.
            mem.pmemAddr[off + i] = pkt->getConstPtr<uint8_t>()[
                addr + i - pkt->getAddr()];
        }
    }
    it->commitBeats |= 1U << half;
    if (it->commitBeats == 3 && it->bReceived)
        mem.retireBurst(*it);
    return true;
}

bool
Baiyang::reclaimWriteback(const Packet &read)
{
    if (!read.isRead() || !read.needsResponse() ||
        read.getSize() != YuQuan::LineBytes || (read.getAddr() & LineMask) ||
        read.req->isStrictlyOrdered() || read.req->isUncacheable() ||
        read.req->isInstFetch() || read.isLLSC() || read.cmd == MemCmd::SwapReq ||
        !read.getAddrRange().isSubset(getAddrRange()))
        return false;

    // OpenNCB makes each completed transaction eligible to free its entry.
    // Reuse a GEM5 entry at admission once its write has reached backing RAM.
    // B alone does not establish that, so keep the existing burst check.
    for (auto it = pending.begin(); it != pending.end(); ++it) {
        const auto &req = *it;
        const auto &pkt = *req.pkt;
        if (pkt.cmd != MemCmd::WritebackDirty || pkt.needsResponse() ||
            pkt.req->isStrictlyOrdered() || pkt.isMaskedWrite() ||
            pkt.getSize() != YuQuan::LineBytes || (pkt.getAddr() & LineMask) ||
            !req.done() || req.available > curTick() ||
            pkt.getAddr() == read.getAddr())
            continue;

        const Addr line = pkt.getAddr();
        const bool blocked = std::any_of(pending.begin(), pending.end(),
            [&](const Pending &other) {
                if (&other == &req)
                    return false;
                const auto &peer = *other.pkt;
                if (peer.req->isStrictlyOrdered() ||
                    peer.cmd == MemCmd::MemFenceReq ||
                    peer.cmd == MemCmd::MemSyncReq)
                    return true;
                const Addr first = peer.getAddr() & ~LineMask;
                return first < other.end && first < req.end && line < other.end;
            });
        if (blocked)
            continue;

        const bool prefetch = read.cmd.isPrefetch() || read.req->isPrefetch() ||
                              read.req->isPrefetchEx();
        DPRINTF(Baiyang, "%s reclaimed committed writeback %#x (read %#x)\n",
                prefetch ? "Prefetch" : "Read", line, read.getAddr());
        const auto finished = req;
        pending.erase(it);
        complete(finished);
        return true;
    }
    return false;
}

bool
Baiyang::recvTimingReq(PacketPtr pkt)
{
    if (pkt->cacheResponding()) {
        pendingDelete.reset(pkt);
        return true;
    }
    if (retryReq)
        return false;
    if (pending.size() + port.queue.size() >= queueSize &&
        !reclaimWriteback(*pkt)) {
        retryReq = true;
        return false;
    }

    // A cache miss can inherit the CPU's atomic Request, but its
    // ReadExReq is an ordinary line fill. Only SwapReq executes an AMO
    // at the memory port, as in AbstractMemory::accessImpl.
    fatal_if(pkt->isLLSC() || pkt->cmd == MemCmd::SwapReq,
             "%s does not model timing AMO or LL/SC", name());
    fatal_if(pkt->getSize() && !pkt->getAddrRange().isSubset(getAddrRange()),
             "%s received an out-of-range request at %#x", name(), pkt->getAddr());
    const Tick available = curTick() + pkt->headerDelay + pkt->payloadDelay;
    pkt->headerDelay = pkt->payloadDelay = 0;
    const Addr addr = pkt->getAddr();
    const bool needs_axi = pkt->getSize() && (pkt->isRead() || pkt->isWrite())
                           && pkt->cmd != MemCmd::WritebackClean;
    const Addr line = addr & ~LineMask;
    pending.push_back({pkt, available, line,
                       needs_axi ? addr + pkt->getSize() : line});
    startClock();
    return true;
}

void
Baiyang::recvFunctional(PacketPtr pkt)
{
    pkt->pushLabel(name());
    const bool functional_masked = pkt->isMaskedWrite();
    functionalAccess(pkt);
    if (pkt->isRead() || pkt->isWrite()) {
        for (auto &req : pending) {
            auto *other = req.pkt;
            // A functional write may supersede bytes already sampled by DFI.
            if (pkt->isWrite() && other->isRead() &&
                pkt->getAddrRange().intersects(other->getAddrRange()))
                req.refreshRead = true;
            if (!other->isWrite() || !other->hasData() ||
                other->cmd == MemCmd::WritebackClean)
                continue;
            const auto &mask = other->req->getByteEnable();
            if (pkt->isRead())
                copyFunctionalBytes(other, pkt, mask);
            else if (functional_masked)
                copyFunctionalBytes(pkt, other, pkt->req->getByteEnable(), mask);
            else
                copyFunctionalBytes(pkt, other, {}, mask);
        }
    }
    // A buffered read response may need a functional write update.
    if (functional_masked)
        port.queue.applyMaskedWrite(pkt);
    else if (pkt->isWrite() || pkt->isPrint())
        port.trySatisfyFunctional(pkt);
    pkt->popLabel();
}

void
Baiyang::complete(const Pending &req)
{
    auto *pkt = req.pkt;
    const bool respond = pkt->needsResponse();
    if (pkt->getSize() && pkt->cmd != MemCmd::WritebackClean &&
        (pkt->isWrite() || (pkt->isRead() && !req.refreshRead)))
        completeExternalAccess(pkt);
    else
        access(pkt);
    if (respond)
        port.schedTimingResp(pkt, curTick());
    else
        pendingDelete.reset(pkt);
}

void
Baiyang::issue()
{
    if (inFlight == axi.size())
        return;
    for (auto it = pending.begin(); it != pending.end(); ++it) {
        auto &req = *it;
        const bool write = req.pkt->isWrite();
        if (req.nextLine >= req.end || req.available > curTick() ||
            !rtl->canStart(write))
            continue;

        // Keep overlapping reads/writes ordered as seen at the port. Hold
        // each line until the older Packet can retire to backing memory.
        const Addr line = req.nextLine;
        const auto conflict = std::any_of(pending.begin(), it,
            [&](const Pending &older) {
                return (write || older.pkt->isWrite()) &&
                    (older.pkt->getAddr() & ~LineMask) <= line &&
                    line < older.end;
            });
        if (conflict)
            continue;
        const auto slot = std::find_if(axi.begin(), axi.end(),
            [](const Burst &burst) { return !burst.request; });
        assert(slot != axi.end());
        slot->request = &req;
        slot->line = line;
        if (write) {
            const auto *pkt = req.pkt;
            const auto &mask = pkt->req->getByteEnable();
            for (Addr addr = std::max(line, pkt->getAddr());
                 addr < std::min(line + YuQuan::LineBytes, req.end); ++addr) {
                const auto i = addr - pkt->getAddr();
                if (mask.empty() || mask[i]) {
                    slot->payload.mask |= uint64_t{1} << (addr - line);
                    slot->payload.bytes[addr - line] = pkt->getConstPtr<uint8_t>()[i];
                }
            }
        }
        // Match the XS bridge for naturally aligned sub-line accesses.
        // Irregular fragments still use the line path with byte strobes.
        const Addr start = std::max(line, req.pkt->getAddr());
        const unsigned bytes = std::min(line + YuQuan::LineBytes, req.end) - start;
        const bool single = bytes <= YuQuan::BeatBytes &&
            !(bytes & (bytes - 1)) && !(start & (bytes - 1));
        slot->readBeats = single ? 1 : 2;
        slot->readOffset = single && start - line >= YuQuan::BeatBytes ?
            YuQuan::BeatBytes : 0;
        rtl->start(single ? start : line, write, slot - axi.begin(),
                   slot->payload, single ? bytes : YuQuan::LineBytes);
        req.nextLine += YuQuan::LineBytes;
        ++req.bursts;
        ++inFlight;
        return;
    }
}

void
Baiyang::receive(unsigned id, const YuQuan::ReadBeat *read)
{
    panic_if(id >= axi.size() || !axi[id].request ||
                 axi[id].request->pkt->isWrite() != (read == nullptr),
             "%s received a response for unexpected AXI ID %u", name(), id);
    auto &burst = axi[id];
    if (read) {
        panic_if(!burst.readBeats || read->last != (burst.readBeats == 1),
                 "%s received unexpected AXI RLAST on ID %u", name(), id);
        auto *pkt = burst.request->pkt;
        const Addr base = burst.line + burst.readOffset;
        const Addr end = std::min(base + YuQuan::BeatBytes, burst.request->end);
        auto *dst = pkt->getPtr<uint8_t>();
        for (Addr addr = std::max(base, pkt->getAddr()); addr < end; ++addr) {
            const unsigned lane = addr - base;
            dst[addr - pkt->getAddr()] = read->data[lane / 4] >> (8 * (lane % 4));
        }
        burst.readOffset += YuQuan::BeatBytes;
        if (--burst.readBeats == 0)
            retireBurst(burst);
    } else {
        panic_if(burst.bReceived, "%s received duplicate B for ID %u", name(), id);
        burst.bReceived = true;
        if (burst.commitBeats == 3)
            retireBurst(burst);
    }
}

void
Baiyang::retireBurst(Burst &burst)
{
    --burst.request->bursts;
    burst = {};
    --inFlight;
}

void
Baiyang::step()
{
    if (!system()->isTimingMode())
        return;

    const bool ready = rtl->ready();
    if (ready)
        issue();

    const auto resp = rtl->step();
    if (resp.write)
        receive(*resp.write, nullptr);
    if (resp.read)
        receive(resp.read->id, &*resp.read);
    const bool progress = resp.write || resp.read;

    if (!ready && rtl->ready())
        DPRINTF(Baiyang, "YuQuan initialization complete\n");

    bool retired = false;
    while (rtl->ready() && !pending.empty() && pending.front().done() &&
           pending.front().available <= curTick()) {
        const auto req = pending.front();
        pending.pop_front();
        complete(req);
        retired = true;
    }

    // As in OpenNCB, a read can return once its own AXI transaction is
    // complete. Keep the order of overlapping Packets and leave a read
    // invalidated by a functional write on the normal completion path.
    if (retired || (resp.read && resp.read->last)) {
        for (auto it = pending.begin(); it != pending.end();) {
            const auto &req = *it;
            if (!req.pkt->isRead() || !req.pkt->getSize() ||
                req.pkt->req->isStrictlyOrdered() || req.refreshRead ||
                !req.done() || req.available > curTick()) {
                ++it;
                continue;
            }
            const Addr first = req.pkt->getAddr() & ~LineMask;
            const bool ordered = std::any_of(pending.begin(), it,
                [&](const Pending &older) {
                    if (older.pkt->req->isStrictlyOrdered() ||
                        older.pkt->cmd == MemCmd::MemFenceReq ||
                        older.pkt->cmd == MemCmd::MemSyncReq)
                        return true;
                    const Addr olderFirst = older.pkt->getAddr() & ~LineMask;
                    return olderFirst < older.end && first < older.end &&
                           olderFirst < req.end;
                });
            if (ordered) {
                ++it;
                continue;
            }
            const auto completed = req;
            it = pending.erase(it);
            complete(completed);
        }
    }
    stallCycles = ((!rtl->ready() || inFlight) && !progress) ?
        stallCycles + 1 : 0;
    fatal_if(stallCycles == StallLimit, "%s stalled waiting for YuQuan", name());

    clockFraction += sim_clock::Frequency % ReferenceHz;
    const Tick period = sim_clock::Frequency / ReferenceHz;
    fatal_if(!period, "Global tick frequency is below Baiyang reference clock");
    schedule(clockEvent, curTick() + period + clockFraction / ReferenceHz);
    clockFraction %= ReferenceHz;

    if (retryReq && pending.size() + port.queue.size() < queueSize) {
        retryReq = false;
        port.sendRetryReq();
    }
    if (drainState() == DrainState::Draining && dataDrained())
        signalDrainDone();
}

} // namespace gem5::memory
