#ifndef __MEM_CACHE_PREFETCH_PF_REQUEST_BUFFER_HH__
#define __MEM_CACHE_PREFETCH_PF_REQUEST_BUFFER_HH__

#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

#include "mem/cache/prefetch/queued.hh"

namespace gem5::prefetch
{

/** Request metadata shared by block and region prefetch buffers. */
struct BufferedPrefetchRequest
{
    RequestPtr request;
    std::optional<Addr> paddr;
    unsigned destination;
    Tick readyTick;
    bool tagPC;

    static std::optional<BufferedPrefetchRequest> prepareForBuffering(
        Queued &owner, const Queued::AddrPriority &candidate,
        unsigned destination, bool allow_same_page = true);
    void requestTranslation(Queued &owner,
        std::function<void(std::optional<Addr>)> complete) const;
    PacketPtr createPacket(const Queued &owner, Addr paddr,
                           std::optional<Addr> vaddr = {}) const;
};

struct ReadyPrefetch
{
    Addr paddr;
    uint64_t handle;
};

/** Source-owned block entries. Translation and output share the capacity. */
class PFRequestBuffer
{
  public:
    PFRequestBuffer(Queued &owner, unsigned capacity,
        bool merge_page_translations = false, const char *stats_name = nullptr);

    bool tryInsert(const Queued::AddrPriority &candidate,
                   unsigned destination, bool allow_same_page = true);
    void setPaFilter(std::function<bool(Addr)> filter);
    bool hasPendingTranslation() const;
    void issueTranslation();
    Tick nextPrefetchReadyTime() const;
    std::optional<ReadyPrefetch> peekReadyPrefetch(Tick now) const;
    PacketPtr takeReadyPrefetch(uint64_t handle);

  private:
    struct Entry
    {
        BufferedPrefetchRequest request;
        uint64_t handle;
        uint64_t translationId;
    };

    Queued &owner;
    const bool mergePageTranslations;
    std::vector<std::optional<Entry>> entries;
    uint64_t nextHandle = 1;
    std::function<bool(Addr)> paFilter;

    struct Stats : statistics::Group
    {
        Stats(statistics::Group *parent, const char *name);
        statistics::Scalar duplicates;
        statistics::Scalar droppedFull;
        statistics::Scalar overwritten;
        statistics::Scalar translationRequests;
        statistics::Scalar mergedTranslations;
        statistics::Scalar translationFaults;
        statistics::Scalar filtered;
    } stats;

    bool sameContext(const Request &a, const Request &b) const;
    bool samePage(const Request &a, const Request &b) const;
    bool duplicate(const Entry &entry,
                   const BufferedPrefetchRequest &request) const;
};

} // namespace gem5::prefetch

#endif // __MEM_CACHE_PREFETCH_PF_REQUEST_BUFFER_HH__
