#ifndef __MEM_CACHE_XS_L2_REQUEST_BUFFER_HH__
#define __MEM_CACHE_XS_L2_REQUEST_BUFFER_HH__

#include <deque>

#include "mem/cache/xs_l2/TaskSource.hh"
#include "mem/packet.hh"

namespace gem5
{

class RequestBuffer
{
  public:
    struct Entry
    {
        PacketPtr pkt;
        TaskSource source;
    };

    explicit RequestBuffer(unsigned size);
    ~RequestBuffer();

    bool isFull() const;
    bool empty() const;
    unsigned size() const;
    bool canAcceptPrefetch() const;
    bool hasMatch(PacketPtr pkt, unsigned block_size) const;

    /** Return size() when all buffered requests are throttled. */
    unsigned nextReady(bool allow_prefetch) const;
    void push(PacketPtr pkt, TaskSource source);
    Entry at(unsigned index) const { return buffer.at(index); }
    void pop(unsigned index);

  private:
    const unsigned _size;
    std::deque<Entry> buffer;
};

} // namespace gem5

#endif // __MEM_CACHE_XS_L2_REQUEST_BUFFER_HH__
