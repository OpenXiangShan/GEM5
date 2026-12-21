// SPDX-License-Identifier: BSD-3-Clause

#include "mem/mcsim/mcsim.hh"

#include <algorithm>

#include "base/logging.hh"
#include "mcsim_c_api.h"
#include "params/MCSim.hh"
#include "sim/system.hh"

namespace gem5::memory
{

namespace
{

constexpr Addr LineBytes = 64;
constexpr Addr LineMask = LineBytes - 1;
constexpr Addr AddressLimit = 32ULL << 30;
bool modelInUse = false;

// Packet::trySatisfyFunctional skips masked timing writes and does not apply
// functional write masks. Preserve enabled bytes on masked writes here.
void
overlay(PacketPtr src, PacketPtr dst)
{
    if (!src->hasData() || !dst->hasData() || src->isSecure() != dst->isSecure())
        return;

    const Addr start = std::max(src->getAddr(), dst->getAddr());
    const Addr end = std::min(src->getAddr() + src->getSize(), dst->getAddr() + dst->getSize());
    const auto *from = src->getConstPtr<uint8_t>();
    // Packet::getPtr() rejects masked writes even for an enabled byte.
    auto *to = const_cast<uint8_t *>(dst->getConstPtr<uint8_t>());
    const auto enabled = [](PacketPtr pkt, Addr addr) {
        if (!pkt->isMaskedWrite())
            return true;
        const auto &mask = pkt->req->getByteEnable();
        const Addr base = pkt->req->getPaddr();
        return addr >= base && addr - base < mask.size() && mask[addr - base];
    };
    for (Addr a = start; a < end; ++a) {
        const auto i = a - src->getAddr(), j = a - dst->getAddr();
        if (enabled(src, a) && enabled(dst, a))
            to[j] = from[i];
    }
}

}  // anonymous namespace

void
MCSim::ResponseQueue::applyWrite(PacketPtr pkt)
{
    for (auto &entry : transmitList)
        overlay(pkt, entry.pkt);
}

MCSim::MemoryPort::MemoryPort(MCSim &owner)
    : QueuedResponsePort(owner.name() + ".port", queue), mem(owner), queue(owner, *this)
{
}

AddrRangeList
MCSim::MemoryPort::getAddrRanges() const
{
    return {mem.getAddrRange()};
}

Tick
MCSim::MemoryPort::recvAtomic(PacketPtr pkt)
{
    mem.access(pkt);
    return pkt->cacheResponding() ? 0 :
        50 * sim_clock::Frequency / 1'000'000'000;
}

bool
MCSim::MemoryPort::recvTimingReq(PacketPtr pkt)
{
    return mem.recvTimingReq(pkt);
}

void
MCSim::MemoryPort::recvFunctional(PacketPtr pkt)
{
    mem.recvFunctional(pkt);
}

MCSim::MCSim(const MCSimParams &p)
    : AbstractMemory(p),
      port(*this),
      queueSize(p.queue_size),
      clockHz(uint64_t(p.cpu_freq_mhz) * 1'000'000),
      tickEvent([this] { tick(); }, name())
{
}

MCSim::~MCSim()
{
    if (initialized) {
        mcsim_finish();
        modelInUse = false;
    }
}

Port &
MCSim::getPort(const std::string &if_name, PortID idx)
{
    return if_name == "port" ? port : AbstractMemory::getPort(if_name, idx);
}

void
MCSim::init()
{
    AbstractMemory::init();
    const auto range = getAddrRange();
    fatal_if(!port.isConnected() || !queueSize || isNull(), "%s requires a connected port, a queue and backing RAM",
             name());
    fatal_if(range.interleaved() || ((range.start() | range.end()) & LineMask) || range.end() > AddressLimit ||
                 system()->cacheLineSize() != LineBytes,
             "%s requires a contiguous 64-byte aligned range below 32 GiB "
             "and 64-byte cache lines",
             name());
    fatal_if(!clockHz || clockHz > sim_clock::Frequency, "%s has an invalid MCSim front-end clock", name());
    fatal_if(modelInUse, "The MCSim C API supports only one instance");
    fatal_if(mcsim_init(clockHz / 1'000'000), "Unable to initialize MCSim");
    initialized = modelInUse = true;
    port.sendRangeChange();
}

void
MCSim::startClock()
{
    if (!tickEvent.scheduled() && system()->isTimingMode())
        schedule(tickEvent, curTick());
}

void
MCSim::startup()
{
    startClock();
}
void
MCSim::drainResume()
{
    startClock();
}

DrainState
MCSim::drain()
{
    // The response queue drains separately. Keep ticking for write
    // completions even when the upstream write response has already left.
    return pending.empty() ? DrainState::Drained : DrainState::Draining;
}

bool
MCSim::full() const
{
    return pending.size() + port.queue.size() >= queueSize;
}

bool
MCSim::recvTimingReq(PacketPtr pkt)
{
    if (pkt->cacheResponding()) {
        pendingDelete.reset(pkt);
        return true;
    }
    if (retryReq || full()) {
        retryReq = true;
        return false;
    }

    fatal_if(pkt->isLLSC() || pkt->cmd == MemCmd::SwapReq, "%s does not model timing AMO or LL/SC at the memory port",
             name());
    fatal_if(pkt->getSize() && !pkt->getAddrRange().isSubset(getAddrRange()),
             "%s received an out-of-range request at %#x", name(), pkt->getAddr());

    const Addr addr = pkt->getAddr();
    const Addr line = pkt->getBlockAddr(LineBytes);
    const bool data = pkt->getSize() && (pkt->isRead() || pkt->isWrite()) && pkt->cmd != MemCmd::WritebackClean;
    const Tick ready = curTick() + pkt->headerDelay + pkt->payloadDelay;
    pkt->headerDelay = pkt->payloadDelay = 0;
    pending.push_back({pkt, ready, line, line, data ? addr + pkt->getSize() : line, pkt->isWrite(), std::nullopt});
    startClock();
    return true;
}

void
MCSim::recvFunctional(PacketPtr pkt)
{
    pkt->pushLabel(name());
    const bool write = pkt->isWrite();
    // functionalAccess turns a WriteReq into a data-less WriteResp.
    // Patch buffered timing data while the write still carries its payload.
    if (write)
        port.queue.applyWrite(pkt);
    else
        functionalAccess(pkt);
    for (const auto &req : pending) {
        if (!req.pkt || !req.write || req.first == req.end)
            continue;
        if (pkt->isRead())
            overlay(req.pkt, pkt);
        else if (write)
            overlay(pkt, req.pkt);
    }
    if (write)
        functionalAccess(pkt);
    pkt->popLabel();
}

void
MCSim::respond(PacketPtr pkt)
{
    const bool response = pkt->needsResponse();
    access(pkt);
    if (response)
        port.schedTimingResp(pkt, curTick());
    else
        pendingDelete.reset(pkt);
}

void
MCSim::issue()
{
    // The XiangShan AXI RAM has one read and one write request helper.
    bool tried[2] = {};
    for (auto it = pending.begin(); it != pending.end();) {
        auto &req = *it;
        if (req.ready > curTick() || req.id) {
            ++it;
            continue;
        }
        if (req.next >= req.end) {
            respond(req.pkt);
            it = pending.erase(it);
            continue;
        }
        const Addr line = req.next;
        // The timing model does not own bytes. Keep overlapping writes and
        // reads ordered so a read cannot see a later write in backing RAM.
        if (std::any_of(pending.begin(), it, [&](const Pending &older) {
                return (req.write || older.write) && older.first < older.end && line >= older.first &&
                       line < older.end;
            })) {
            ++it;
            continue;
        }

        if (tried[req.write]) {
            ++it;
            continue;
        }
        tried[req.write] = true;

        // Reuse IDs only after consuming the corresponding completion.
        while (std::any_of(pending.begin(), pending.end(), [this](const Pending &p) { return p.id == nextId; }))
            ++nextId;

        // The C API has no size and MCSim checks a full transaction from
        // this address. Use the line base even for a byte access; keep the
        // original address and byte enables in the GEM5 Packet.
        if (mcsim_request(line, nextId, req.write)) {
            req.id = nextId++;
            req.next += LineBytes;
            // As with DRAMsim3, the write can respond at admission, while
            // the model retains its timing transaction until completion.
            if (req.write && req.next >= req.end) {
                respond(req.pkt);
                req.pkt = nullptr;
            }
        }
        ++it;
    }
}

void
MCSim::collect(bool write)
{
    while (const uint64_t response = mcsim_response(write)) {
        const uint32_t id = response;
        auto it = std::find_if(pending.begin(), pending.end(), [id](const Pending &p) { return p.id == id; });
        panic_if(response >> 32 != 1 || it == pending.end() || it->write != write,
                 "%s received an invalid MCSim completion for ID %u", name(), id);
        it->id.reset();
        if (it->next >= it->end) {
            if (it->pkt)
                respond(it->pkt);
            pending.erase(it);
        }
    }
}

void
MCSim::tick()
{
    if (!system()->isTimingMode())
        return;

    mcsim_cpu_tick();
    collect(false);
    collect(true);
    issue();

    // Carry fractional ticks forward so the 3 GHz model clock does not drift.
    fraction += sim_clock::Frequency % clockHz;
    schedule(tickEvent, curTick() + sim_clock::Frequency / clockHz + fraction / clockHz);
    fraction %= clockHz;

    if (retryReq && !full()) {
        retryReq = false;
        port.sendRetryReq();
    }
    if (drainState() == DrainState::Draining && pending.empty())
        signalDrainDone();
}

}  // namespace gem5::memory
