// SPDX-License-Identifier: BSD-3-Clause
#include "mem/ruby/system/XSSequencer.hh"

#include <algorithm>

#include "cpu/base.hh"
#include "debug/RubySequencer.hh"
#include "mem/ruby/system/RubySystem.hh"

namespace gem5::ruby
{

XSSequencer::XSSequencer(const XSSequencerParams &p)
    : Sequencer(p), writeStats(this)
{}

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
