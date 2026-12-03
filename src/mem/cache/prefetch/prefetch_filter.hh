// PrefetchFilter header moved out of sms.hh

#ifndef GEM5_PREFETCH_FILTER_HH
#define GEM5_PREFETCH_FILTER_HH

#include <array>
#include <cstdint>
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
class PrefetchFilter
{
  public:
    using TriggerInfo = Base::PFtriggerInfo;

    struct Entry : public TaggedEntry
    {
        Addr region_addr;    // virtual region number used by the filter tag
        uint64_t filter_bits; // which prefetch requests have been issued
        uint64_t l1_bits;     // blocks whose destination is L1
        uint64_t l2_bits;     // blocks whose destination is L2
        uint64_t l3_bits;     // blocks whose destination is L3
        bool paddr_valid;     // the translated region address is ready
        bool decr_mode;       // 1 if decrementing prefetch mode
        ContextID contextId;   // VA namespace of this region
        std::optional<BufferedPrefetchRequest> request;
        uint64_t generation{0};
        bool translating{false};

        Entry()
            : TaggedEntry(), region_addr(0), filter_bits(0),
              l1_bits(0), l2_bits(0), l3_bits(0), paddr_valid(false),
              decr_mode(false), contextId(InvalidContextID) {}
    };

    static constexpr unsigned DEFAULT_REGION_SIZE = 1024; // 1KB

    PrefetchFilter(gem5::BaseIndexingPolicy *idx_policy, gem5::replacement_policy::Base *rpl_policy,
      unsigned entries = 16, unsigned region_size = DEFAULT_REGION_SIZE,
      unsigned blk_size = 64, statistics::Group *parent = nullptr,
      unsigned vaddr_hash_width = 2, PrefetchSourceType pf_source_type = PrefetchSourceType::PF_NONE,
      const std::string &name = "prefetch_filter");
    ~PrefetchFilter();

    bool insertRegion(Queued &owner, Addr region_base, bool decr,
                      const TriggerInfo &trigger, bool allow_same_page,
                      uint64_t l1_bits, uint64_t l2_bits, uint64_t l3_bits);
    void stageRegionInput(Queued &owner, Addr region_base, uint64_t region_bits,
                          unsigned destination, const TriggerInfo &trigger);
    void commitRegionInput(Queued &owner);
    bool hasRegionInput() const { return pendingInput.has_value(); }
    bool hasPendingTranslation() const;
    bool issueTranslation(Queued &owner);
    Tick nextPrefetchReadyTime(unsigned level) const;
    std::optional<ReadyPrefetch> peekReadyPrefetch(unsigned level, Tick now) const;
    PacketPtr takeReadyPrefetch(Queued &owner, unsigned level, uint64_t handle);

  private:
    AssociativeSet<Entry> table;
    unsigned regionSize;
    unsigned blkSize;
    unsigned regionBlks;
    std::array<unsigned, 3> outputIndex{};
    unsigned translationIndex{0};
    uint64_t nextGeneration{0};
    const unsigned REGION_ADDR_RAW_WIDTH;
    const unsigned vaddrHashWidth; // width for vaddr hash (per chisel spec)
    struct RegionInput
    {
        Tick cycle;
        Addr base;
        uint64_t bits;
        unsigned destination;
        TriggerInfo trigger;
    };
    std::optional<RegionInput> pendingInput;

    uint64_t pendingForLevel(const Entry &e, unsigned level) const;
    uint64_t applyLevelBits(Entry &e, uint64_t incoming, unsigned level);
    void markBlockSent(Entry *entry, unsigned block);
    std::pair<Entry *, uint64_t> findOrInsertRegion(
        Addr region, bool secure, ContextID context, bool decr,
        const std::array<uint64_t, 3> &bits);
    void countIssued(unsigned level);

    // Compute region-hash tag as described by chisel:
    // low  = region_tag[BLK_ADDR_RAW_WIDTH-1:0]
    // high = region_tag[BLK_ADDR_RAW_WIDTH-1+3*VADDR_HASH_WIDTH : BLK_ADDR_RAW_WIDTH]
    // high_hash = xor of 3 segments of VADDR_HASH_WIDTH bits from 'high'
    // tag = concat(high_hash, low)
    Addr regionHashTag(Addr vaddr) const;

  public:
    // Statistics for the PrefetchFilter. Parent should be provided by the
    // owner (e.g. XSCompositePrefetcher::stats) so counters are exposed in
    // gem5's statistics framework.
    struct Stats : public statistics::Group
    {
      Stats(statistics::Group *parent, const std::string &name);
        statistics::Scalar insertCount;
        statistics::Scalar queryHitCount;
        statistics::Scalar prefetchIssued;
        statistics::Scalar replacementCount;
        statistics::Scalar l1Issued;
        statistics::Scalar l2Issued;
        statistics::Scalar l3Issued;
        statistics::Scalar hashcollisionCount;
        statistics::Scalar contextAliasCount;
        statistics::Scalar translationRequests;
        statistics::Scalar translationSuccess;
        statistics::Scalar translationFaults;
        statistics::Scalar overwrittenBlocks;
        statistics::Scalar inputConflicts;
    } stats;
    PrefetchSourceType pfSourceType;
};

} // namespace prefetch
} // namespace gem5

#endif // GEM5_PREFETCH_FILTER_HH
