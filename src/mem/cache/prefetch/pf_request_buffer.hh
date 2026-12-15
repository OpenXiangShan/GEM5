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
    RequestPtr request;        // Candidate address, context and source
    std::optional<Addr> paddr; // Physical block or region base once known
    unsigned destination;      // Target cache level
    Tick readyTick;            // Earliest issue tick once the PA is known
    bool tagPC;                // Copy the trigger PC to the outgoing request

    /** Validate a candidate and derive its PA when the source permits it. */
    static std::optional<BufferedPrefetchRequest> prepareForBuffering(
        Queued &owner, const Queued::AddrPriority &candidate,
        unsigned destination, bool allow_same_page = true);
    /** Translate through the source's TLB and report the PA or a failure. */
    void requestTranslation(Queued &owner,
        std::function<void(std::optional<Addr>)> complete) const;
    /** Build a packet for the selected block using the buffered metadata. */
    PacketPtr createPacket(const Queued &owner, Addr paddr,
                           std::optional<Addr> vaddr = {}) const;
};

/** A candidate exposed for arbitration while its source retains ownership. */
struct ReadyPrefetch
{
    Addr paddr;      // Block PA used for slice selection
    uint64_t handle; // Source-local ID passed back to takeReadyPrefetch()
};

/** Source-owned block entries. Translation and output share the capacity. */
class PFRequestBuffer
{
  public:
    PFRequestBuffer(Queued &owner, unsigned capacity,
        bool merge_page_translations = false, const char *stats_name = nullptr);

    /** Admit a distinct block if the source has a free slot. */
    bool tryInsert(const Queued::AddrPriority &candidate,
                   unsigned destination, bool allow_same_page = true);
    /** Register a PA filter that returns true for blocks to drop. */
    void setPaFilter(std::function<bool(Addr)> filter);
    bool hasPendingTranslation() const;
    /** Start translation for the oldest eligible block. */
    void issueTranslation();
    /** Return the earliest ready tick among blocks with a PA, or MaxTick. */
    Tick nextPrefetchReadyTime() const;
    /** Peek at the oldest ready block without consuming it. */
    std::optional<ReadyPrefetch> peekReadyPrefetch(Tick now) const;
    /** Consume the selected block if its handle is still valid and ready. */
    PacketPtr takeReadyPrefetch(uint64_t handle);

  private:
    /** A block keeps its slot from admission through translation and issue. */
    struct Entry
    {
        BufferedPrefetchRequest request; // Block metadata and readiness
        uint64_t handle;                 // Insertion order and arbitration ID
        uint64_t translationId;          // In-flight lookup ID, zero if none

        bool readyForTranslation() const
        {
            return !request.paddr && !translationId;
        }
    };

    Queued &owner; // Composite prefetcher that schedules translation and issue
    const bool mergePageTranslations; // Share in-flight lookups within a page
    std::vector<std::optional<Entry>> entries;
    uint64_t nextHandle = 1;
    std::function<bool(Addr)> paFilter;

    /** Per-source admission and translation counters. */
    struct Stats : statistics::Group
    {
        Stats(statistics::Group *parent, const char *name);
        statistics::Scalar duplicates;          // Repeated buffered blocks
        statistics::Scalar droppedFull;         // Arrivals with no free slot
        statistics::Scalar translationRequests; // TLB lookups started
        statistics::Scalar mergedTranslations;  // Blocks joining a lookup
        statistics::Scalar translationFaults;   // Blocks lost on TLB failure
        statistics::Scalar filtered;            // Blocks rejected by PA checks
    } stats;

    bool tryInsert(BufferedPrefetchRequest incoming);
    /** Update or drop every block sharing the completed translation. */
    void finishTranslation(uint64_t id, std::optional<Addr> translatedPa);
    bool sameContext(const Request &a, const Request &b) const;
    bool samePage(const Request &a, const Request &b) const;
    bool duplicate(const Entry &entry,
                   const BufferedPrefetchRequest &request) const;
};

} // namespace gem5::prefetch

#endif // __MEM_CACHE_PREFETCH_PF_REQUEST_BUFFER_HH__
