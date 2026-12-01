#include "mem/cache/xs_l2/RequestBuffer.hh"

#include "base/trace.hh"

namespace gem5
{
RequestBuffer::RequestBuffer(unsigned size)
    : _size(size)
{
}


bool
RequestBuffer::canBuffer(const Packet *pkt) const
{
    return buffer.size() < _size || (empty() && pkt->isClean());
}

bool
RequestBuffer::empty() const
{
    return buffer.empty();
}

unsigned
RequestBuffer::size() const
{
    return buffer.size();
}

void
RequestBuffer::push(PacketPtr pkt, TaskSource source)
{
    fatal_if(!canBuffer(pkt), "RequestBuffer is full");
    buffer.push_back({pkt, source});
}

void
RequestBuffer::pop()
{
    fatal_if(empty(), "RequestBuffer is empty");
    buffer.pop_front();
}

RequestBuffer::Entry
RequestBuffer::front() const
{
    fatal_if(empty(), "RequestBuffer is empty");
    return buffer.front();
}

PacketPtr
RequestBuffer::findL1DRequest(const Packet *probe) const
{
    for (const auto &entry : buffer) {
        if (entry.pkt->isFromStrictL1D() &&
            entry.pkt->matchAddr(probe->getAddr(), probe->isSecure())) {
            return entry.pkt;
        }
    }
    return nullptr;
}

} // namespace gem5
