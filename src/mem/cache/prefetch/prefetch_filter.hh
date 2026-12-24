#ifndef GEM5_PREFETCH_FILTER_HH
#define GEM5_PREFETCH_FILTER_HH

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>

#include "base/statistics.hh"
#include "base/types.hh"
#include "mem/cache/prefetch/associative_set.hh"
#include "mem/cache/prefetch/context_key.hh"
#include "mem/cache/prefetch/pf_request_buffer.hh"
#include "mem/cache/tags/tagged_entry.hh"

namespace gem5 {
namespace prefetch {
class BaseIndexingPolicy;
class Base;
namespace replacement_policy { class Base; }
using AddrPriority = gem5::prefetch::Queued::AddrPriority;
/** Offer a virtual region and block mask to the parent's input arbiter. */
using InsertRegionCallback = std::function<void(
    Addr base, uint64_t bits, unsigned level, const PFTriggerInfo &trigger)>;

/** Merge block masks and translate each resident region as a unit. */
class PrefetchFilter
{
  public:
    using TriggerInfo = Base::PFtriggerInfo;

    /** One virtual region with a shared translation and per-level masks. */
    struct Entry : public TaggedEntry
    {
        Addr region_addr;     // Virtual region number used for matching
        uint64_t filter_bits; // Blocks already sent to their target level
        uint64_t l1_bits;     // Blocks targeting L1
        uint64_t l2_bits;     // Blocks targeting L2
        uint64_t l3_bits;     // Blocks targeting L3
        uint64_t stride_bits{0}; // Stride contributions, for statistics only
        bool decr_mode;       // Select the highest pending block first
        ContextID contextId;  // Trigger context used for region matching
        // All blocks share the region base PA and ready tick.
        std::optional<BufferedPrefetchRequest> request;
        uint64_t generation{0};  // Allocation ID for callbacks and handles
        bool translating{false}; // Region translation in flight

        Entry()
            : TaggedEntry(), region_addr(0), filter_bits(0),
              l1_bits(0), l2_bits(0), l3_bits(0),
              decr_mode(false), contextId(InvalidContextID) {}

        bool readyForTranslation() const
        {
            return isValid() && request && !request->paddr && !translating;
        }

        bool hasPhysicalAddress() const
        {
            return isValid() && request && request->paddr;
        }
    };

    static constexpr unsigned DEFAULT_REGION_SIZE = 1024; // 1KB

    PrefetchFilter(gem5::BaseIndexingPolicy *idx_policy, gem5::replacement_policy::Base *rpl_policy,
      unsigned entries = 16, unsigned region_size = DEFAULT_REGION_SIZE,
      unsigned blk_size = 64, statistics::Group *parent = nullptr,
      unsigned vaddr_hash_width = 2, PrefetchSourceType pf_source_type = PrefetchSourceType::PF_NONE,
      const std::string &name = "prefetch_filter");
    ~PrefetchFilter();

    /** Merge blocks on a hit or prepare the base address of a new region. */
    bool tryInsert(Queued &owner, Addr region_base, bool decr,
                   const TriggerInfo &trigger, bool allow_same_page,
                   const std::array<uint64_t, 3> &bits);
    bool hasPendingTranslation() const;
    /** Grant one pending region a TLB lookup in round-robin order. */
    bool issueTranslation(Queued &owner);
    Tick nextPrefetchReadyTime(unsigned level) const;
    /** Select a ready block for this level without marking it sent. */
    std::optional<ReadyPrefetch> peekReadyPrefetch(unsigned level, Tick now) const;
    /** Revalidate the selection and mark only the chosen block sent. */
    PacketPtr takeReadyPrefetch(Queued &owner, unsigned level, uint64_t handle);

  private:
    const gem5::BaseIndexingPolicy &indexingPolicy;
    AssociativeSet<Entry> table;
    unsigned regionSize;
    unsigned blkSize;
    unsigned regionBlks;
    std::array<unsigned, 3> outputIndex{}; // Next region to scan per level
    unsigned translationIndex{0};          // Next region to scan for the TLB
    uint64_t nextGeneration{0};
    const unsigned REGION_ADDR_RAW_WIDTH;
    const unsigned vaddrHashWidth; // width for vaddr hash (per chisel spec)

    /** Apply the TLB response only to the allocation that requested it. */
    void finishTranslation(Queued &owner, unsigned slot, uint64_t generation,
                           std::optional<Addr> paddr);
    uint64_t pendingForLevel(const Entry &e, unsigned level) const;
    /** Keep the closest target level for each block and return new bits. */
    uint64_t applyLevelBits(Entry &e, uint64_t incoming, unsigned level);
    void markBlockSent(Entry *entry, unsigned block);
    /** Find or allocate the region and return the accepted block mask. */
    std::pair<Entry *, uint64_t> findOrInsertRegion(
        Addr region, bool secure, ContextID context, bool decr,
        const std::array<uint64_t, 3> &bits);
    void countIssued(unsigned level, bool from_stride);

    // Compute region-hash tag as described by chisel:
    // low  = region_tag[BLK_ADDR_RAW_WIDTH-1:0]
    // high = region_tag[BLK_ADDR_RAW_WIDTH-1+3*VADDR_HASH_WIDTH : BLK_ADDR_RAW_WIDTH]
    // high_hash = xor of 3 segments of VADDR_HASH_WIDTH bits from 'high'
    // tag = concat(high_hash, low)
    Addr regionHashTag(Addr vaddr) const;

  public:
    /** Region-level admission and translation, block-level issue and loss. */
    struct Stats : public statistics::Group
    {
      Stats(statistics::Group *parent, const std::string &name);
        statistics::Scalar insertCount;         // Region lookups
        statistics::Scalar queryHitCount;       // Resident region matches
        statistics::Scalar prefetchIssued;      // Blocks taken across levels
        statistics::Scalar streamIssued;        // Includes store streams
        statistics::Scalar strideIssued;        // Blocks accepted from Stride
        statistics::Scalar replacementCount;    // All new region allocations
        statistics::Scalar l1Issued;            // Blocks taken for L1
        statistics::Scalar l2Issued;            // Blocks taken for L2
        statistics::Scalar l3Issued;            // Blocks taken for L3
        statistics::Scalar hashcollisionCount;  // Tag matches rejected
        statistics::Scalar contextAliasCount;   // Same VA in another context
        statistics::Scalar translationRequests; // Region lookups sent to TLB
        statistics::Scalar translationSuccess;  // Region PAs installed
        statistics::Scalar translationFaults;   // Regions dropped on failure
        statistics::Scalar overwrittenBlocks;   // Unsent blocks evicted
        statistics::Scalar inputConflicts;      // Same-cycle input conflicts
    } stats;
    PrefetchSourceType pfSourceType;
};

} // namespace prefetch
} // namespace gem5

#endif // GEM5_PREFETCH_FILTER_HH
