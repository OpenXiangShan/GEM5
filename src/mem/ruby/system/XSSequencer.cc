// SPDX-License-Identifier: BSD-3-Clause
#include "mem/ruby/system/XSSequencer.hh"

#include <algorithm>

#include "cpu/base.hh"
#include "debug/RubySequencer.hh"
#include "mem/ruby/network/MessageBuffer.hh"

#ifdef PROTOCOL_CHI
#include "mem/ruby/protocol/CHIDataMsg.hh"

#endif
#include "mem/ruby/slicc_interface/AbstractController.hh"
#include "mem/ruby/system/RubySystem.hh"

namespace gem5::ruby
{

XSSequencer::XSSequencer(const XSSequencerParams &p)
    : Sequencer(p), refillBusHoldCycles(p.refill_bus_hold_cycles),
      writeStats(this)
{}

XSSequencer::~XSSequencer()
{
    for (const auto &[line, read] : hintedReads) {
        if (read.pending)
            deschedule(read.pending);
    }
}

void
XSSequencer::init()
{
    Sequencer::init();
    if (auto *queue = params().refill_hint_queue) {
        queue->setEnqueueObserver([this](const Message &msg, Tick arrival) {
            observeRefill(msg, arrival);
        });
    }
}

void
XSSequencer::observeRefill(const Message &message, Tick arrival)
{
    if (!cpu)
        return;
#ifdef PROTOCOL_CHI
    const auto &data = dynamic_cast<const CHIDataMsg &>(message);
    switch (data.m_type) {
      case CHIDataType_CompData_UC:
      case CHIDataType_CompData_SC:
      case CHIDataType_CompData_UD_PD:
      case CHIDataType_CompData_SD_PD:
      case CHIDataType_DataSepResp_UC:
        break;
      default:
        return;
    }
    // Split beats use normal completion until their joint arrival is known.
    if (!data.m_bitMask.isFull() || arrival < curTick() + cpu->clockPeriod())
        return;
    const Addr line = data.m_addr;
    const auto it = m_RequestTable.find(line);
    if (it == m_RequestTable.end() || it->second.front().m_type != RubyRequestType_LD)
        return;
    auto req = it->second.front().pkt->req;
    if (req->requestorId() != cpu->dataRequestorId() || !req->hasInstSeqNum() ||
        req->isPrefetch() || req->isUncacheable() || req->isLLSC() ||
        !m_controller->pendingDemandRead(line, req))
        return;

    // Only one forwarding window per line. During an existing window a
    // duplicate refill uses normal completion and leaves its clear intact.
    auto [hint, inserted] = hintedReads.emplace(line, HintedRead{req});
    if (!inserted)
        return;
    const Tick when = arrival - cpu->clockPeriod();
    if (when == curTick()) {
        sendRefillHint(line);
    } else {
        hint->second.pending = new EventFunctionWrapper(
            [this, line] { sendRefillHint(line); }, name() + ".refillHint", true);
        schedule(hint->second.pending, when);
    }
#endif
}

void
XSSequencer::readCallback(Addr address, DataBlock &data,
                          const bool externalHit, const MachineType mach,
                          const Cycles initialRequestTime,
                          const Cycles forwardRequestTime,
                          const Cycles firstResponseTime)
{
    Sequencer::readCallback(address, data, externalHit, mach,
                            initialRequestTime, forwardRequestTime,
                            firstResponseTime);

    const auto it = hintedReads.find(address);
    if (it == hintedReads.end() || !it->second.port || it->second.pending)
        return;

    it->second.pending = new EventFunctionWrapper(
        [this, address] { clearReadRefill(address); }, name() + ".busClear", true);
    schedule(it->second.pending, cpu->clockEdge(refillBusHoldCycles));
}

void
XSSequencer::sendRefillHint(Addr line)
{
    auto &hint = hintedReads.at(line);
    hint.pending = nullptr;
    const auto it = m_RequestTable.find(line);
    if (it != m_RequestTable.end() &&
        it->second.front().pkt->req == hint.request &&
        m_controller->pendingDemandRead(line, hint.request)) {
        PacketPtr pkt = it->second.front().pkt;
        if (auto *state = pkt->findNextSenderState<RubyPort::SenderState>()) {
            hint.port = state->port;
            hint.port->sendCustomSignal(pkt, DcacheRespType::Hint);
            return;
        }
    }
    // A delayed hint may outlive the original read.
    hintedReads.erase(line);
    testDrainComplete();
}

void
XSSequencer::clearReadRefill(Addr line)
{
    const auto it = hintedReads.find(line);
    assert(it != hintedReads.end());
    Packet clear(it->second.request, MemCmd::CustomBusClear);
    clear.setAddr(line);
    it->second.port->sendCustomSignal(&clear, DcacheRespType::Bus_Clear);
    hintedReads.erase(it);
    testDrainComplete();
}

XSSequencer::WriteStats::WriteStats(statistics::Group *parent)
    : statistics::Group(parent, "localWriteSnoops"),
      ADD_STAT(stores, statistics::units::Count::get(),
               "Local writes published to sibling harts"),
      ADD_STAT(storeConditionals, statistics::units::Count::get(),
               "Successful local store conditionals published to sibling harts"),
      ADD_STAT(atomics, statistics::units::Count::get(),
               "Locally executed atomics published to sibling harts")
{}

void
XSSequencer::releaseReservation(ContextID context)
{
    auto it = reservations.find(context);
    if (it == reservations.end())
        return;
    const Addr line = it->second;
    reservations.erase(it);
    if (std::none_of(reservations.begin(), reservations.end(),
                     [line](const auto &r) { return r.second == line; })) {
        llscClearMonitor(line);
    }
}

void
XSSequencer::llscLoadLinked(Addr line, ContextID context)
{
    releaseReservation(context);
    if (!llscCheckMonitor(line)) {
        // Eviction, a write, or a permission change invalidated the old
        // monitor. Its holders must not inherit the reservation below.
        for (auto it = reservations.begin(); it != reservations.end();) {
            if (it->second == line)
                it = reservations.erase(it);
            else
                ++it;
        }
    }
    Sequencer::llscLoadLinked(line, context);
    if (llscCheckMonitor(line))
        reservations.emplace(context, line);
}

bool
XSSequencer::llscStoreConditional(Addr line, ContextID context)
{
    const auto it = reservations.find(context);
    if (it == reservations.end() || it->second != line) {
        releaseReservation(context);
        return false;
    }
    reservations.erase(it);
    // Success invalidates every other holder via the cache entry's bit.
    return Sequencer::llscStoreConditional(line, context);
}

void
XSSequencer::notifyLocalWrite(PacketPtr pkt)
{
    if (!cpu || cpu->numContexts() < 2 || !pkt->req->hasContextId() ||
        pkt->req->requestorId() != cpu->dataRequestorId() ||
        pkt->localWriteSnoopSent()) {
        return;
    }

    auto *state = pkt->findNextSenderState<RubyPort::SenderState>();
    if (!state || !state->port->isSnooping())
        return;

    const unsigned size = RubySystem::getBlockSizeBytes();
    auto req = std::make_shared<Request>(
        pkt->getBlockAddr(size), size,
        pkt->isSecure() ? Request::SECURE : Request::Flags{},
        pkt->req->requestorId());
    req->setContext(pkt->req->contextId());
    Packet snoop(req, MemCmd::InvalidateReq);
    snoop.setExpressSnoop();
    snoop.setLocalWriteSnoop();
    state->port->sendTimingSnoopReq(&snoop);
    pkt->setLocalWriteSnoopSent();

    if (pkt->isLLSC())
        ++writeStats.storeConditionals;
    else if (pkt->isAtomicOp())
        ++writeStats.atomics;
    else
        ++writeStats.stores;
    DPRINTF(RubySequencer, "Local write snoop for context %d at %#x (%s)\n",
            req->contextId(), req->getPaddr(), pkt->cmdString());
}

} // namespace gem5::ruby
