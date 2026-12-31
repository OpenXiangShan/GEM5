#include "mem/cache/xs_l2/RequestBuffer.hh"

#include <algorithm>

#include "base/trace.hh"

namespace gem5
{
RequestBuffer::RequestBuffer(unsigned size)
    : _size(size)
{
}

RequestBuffer::~RequestBuffer()
{
    for (const auto &entry : buffer) {
        if (entry.source == TaskSource::L2PF)
            delete entry.pkt;
    }
}

bool
RequestBuffer::isFull() const
{
    return buffer.size() >= _size;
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

bool
RequestBuffer::canAcceptPrefetch() const
{
    // Total buffer occupancy throttles only incoming prefetches.
    constexpr unsigned PrefetchOccupancyLimit = 2;
    return !isFull() && size() < PrefetchOccupancyLimit;
}

bool
RequestBuffer::hasMatch(PacketPtr pkt, unsigned block_size) const
{
    return std::any_of(buffer.begin(), buffer.end(), [=](const Entry &entry) {
        return entry.pkt->matchBlockAddr(pkt, block_size);
    });
}

std::optional<unsigned>
RequestBuffer::nextReadyIndex(bool allow_prefetch) const
{
    // Demand can bypass throttled prefetches. Otherwise preserve FIFO order.
    for (unsigned index = 0; index < size(); ++index) {
        if (allow_prefetch || buffer[index].source != TaskSource::L2PF)
            return index;
    }
    return std::nullopt;
}

void
RequestBuffer::push(PacketPtr pkt, TaskSource source)
{
    fatal_if(isFull(), "RequestBuffer is full");
    buffer.push_back({pkt, source});
}

void
RequestBuffer::pop(unsigned index)
{
    assert(index < size());
    buffer.erase(buffer.begin() + index);
}

} // namespace gem5
