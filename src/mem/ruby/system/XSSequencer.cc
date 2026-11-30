// SPDX-License-Identifier: BSD-3-Clause
#include "mem/ruby/system/XSSequencer.hh"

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
