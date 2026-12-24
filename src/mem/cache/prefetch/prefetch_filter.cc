#include "mem/cache/prefetch/prefetch_filter.hh"

#include <algorithm>

#include "base/logging.hh"
#include "mem/cache/prefetch/associative_set_impl.hh"
#include "sim/cur_tick.hh"

namespace gem5::prefetch
{

PrefetchFilter::Stats::Stats(statistics::Group *parent, const std::string &name)
    : statistics::Group(parent, name.c_str()),
      ADD_STAT(insertCount, statistics::units::Count::get(), "Region inputs"),
      ADD_STAT(queryHitCount, statistics::units::Count::get(), "Region merges"),
      ADD_STAT(prefetchIssued, statistics::units::Count::get(), "Blocks sent"),
      ADD_STAT(streamIssued, statistics::units::Count::get(),
               "Blocks sent from Stream, including StoreStream"),
      ADD_STAT(strideIssued, statistics::units::Count::get(),
               "Blocks sent from Stride"),
      ADD_STAT(replacementCount, statistics::units::Count::get(), "Region allocations"),
      ADD_STAT(l1Issued, statistics::units::Count::get(), "Blocks sent to L1"),
      ADD_STAT(l2Issued, statistics::units::Count::get(), "Blocks sent to L2"),
      ADD_STAT(l3Issued, statistics::units::Count::get(), "Blocks sent to L3"),
      ADD_STAT(hashcollisionCount, statistics::units::Count::get(), "Region tag collisions"),
      ADD_STAT(contextAliasCount, statistics::units::Count::get(), "Regions shared by different contexts"),
      ADD_STAT(translationRequests, statistics::units::Count::get(), "Region translations started"),
      ADD_STAT(translationSuccess, statistics::units::Count::get(), "Region translations completed"),
      ADD_STAT(translationFaults, statistics::units::Count::get(), "Regions dropped after translation"),
      ADD_STAT(overwrittenBlocks, statistics::units::Count::get(), "Unsent blocks removed by region replacement"),
      ADD_STAT(inputConflicts, statistics::units::Count::get(), "Region inputs lost in the same cycle")
{
    streamIssued.flags(statistics::nozero);
    strideIssued.flags(statistics::nozero);
}

PrefetchFilter::PrefetchFilter(gem5::BaseIndexingPolicy *indexing,
    gem5::replacement_policy::Base *replacement, unsigned entries,
    unsigned region_size, unsigned block_size, statistics::Group *parent,
    unsigned hash_width, PrefetchSourceType source, const std::string &name)
    : indexingPolicy(*indexing),
      table(indexing->getAssociativity(), entries, indexing, replacement),
      regionSize(region_size), blkSize(block_size),
      regionBlks(region_size / block_size), REGION_ADDR_RAW_WIDTH(6),
      vaddrHashWidth(hash_width), stats(parent, name), pfSourceType(source)
{
}

PrefetchFilter::~PrefetchFilter() = default;

uint64_t
PrefetchFilter::pendingForLevel(const Entry &entry, unsigned level) const
{
    const uint64_t bits[] = {entry.l1_bits, entry.l2_bits, entry.l3_bits};
    const uint64_t mask = regionBlks == 64 ? ~uint64_t(0) :
        (uint64_t(1) << regionBlks) - 1;
    return bits[level - 1] & ~entry.filter_bits & mask;
}

uint64_t
PrefetchFilter::applyLevelBits(Entry &entry, uint64_t incoming, unsigned level)
{
    const uint64_t closer[] = {0, entry.l1_bits,
                               entry.l1_bits | entry.l2_bits};
    uint64_t *levels[] = {&entry.l1_bits, &entry.l2_bits, &entry.l3_bits};
    const uint64_t accepted = incoming & ~(*levels[level - 1] |
                                          closer[level - 1]);
    // Moving towards the core can reissue a block previously sent farther.
    entry.filter_bits &= ~accepted;
    for (unsigned farther = level; farther < 3; ++farther) {
        *levels[farther] &= ~accepted;
    }
    *levels[level - 1] |= accepted;
    return accepted;
}

void
PrefetchFilter::markBlockSent(Entry *entry, unsigned block)
{
    entry->filter_bits |= uint64_t(1) << block;
    table.accessEntry(entry);
}

std::pair<PrefetchFilter::Entry *, uint64_t>
PrefetchFilter::findOrInsertRegion(Addr region, bool secure, ContextID context,
    bool decr, const std::array<uint64_t, 3> &bits)
{
    ++stats.insertCount;
    const Addr key = contextKey(regionHashTag(region), context);
    const Addr tag = indexingPolicy.extractTag(key);
    // Verify the full region and context before sharing a translation.
    Entry *entry = nullptr;
    for (auto *way : table.getPossibleEntries(key)) {
        const Entry &candidate = *way;

        if (!candidate.isValid() || candidate.isSecure() != secure) {
            continue;
        }
        if (candidate.region_addr == region && candidate.contextId != context) {
            ++stats.contextAliasCount;
        }
        if (candidate.getTag() == tag) {
            if (candidate.region_addr == region &&
                candidate.contextId == context) {
                entry = way;
                break;
            }
            ++stats.hashcollisionCount;
        }
    }

    if (entry) {
        ++stats.queryHitCount;
        table.accessEntry(entry);
    } else {
        ++stats.replacementCount;
        entry = table.findVictim(key);
        // findVictim invalidates the tag. Only a live victim still owns
        // a request, since failed translations release theirs immediately.
        if (entry->request) {
            const uint64_t unsent = pendingForLevel(*entry, 1) |
                pendingForLevel(*entry, 2) | pendingForLevel(*entry, 3);
            stats.overwrittenBlocks += __builtin_popcountll(unsent);
        }
        entry->region_addr = region;
        entry->filter_bits = 0;
        entry->l1_bits = 0;
        entry->l2_bits = 0;
        entry->l3_bits = 0;
        entry->stride_bits = 0;
        entry->decr_mode = decr;
        entry->contextId = context;
        entry->request.reset();
        entry->generation = ++nextGeneration;
        entry->translating = false;
        table.insertEntry(key, secure, entry);
    }
    const uint64_t accepted1 = applyLevelBits(*entry, bits[0], 1);
    const uint64_t accepted2 = applyLevelBits(*entry, bits[1], 2);
    const uint64_t accepted3 = applyLevelBits(*entry, bits[2], 3);
    return {entry, accepted1 | accepted2 | accepted3};
}

bool
PrefetchFilter::tryInsert(Queued &owner, Addr base, bool decr,
    const TriggerInfo &trigger, bool allow_same_page,
    const std::array<uint64_t, 3> &bits)
{
    const auto &[l1_bits, l2_bits, l3_bits] = bits;
    if (!trigger.pkt || !trigger.pkt->req || !(l1_bits | l2_bits | l3_bits)) {
        return false;
    }
    const auto &request = *trigger.pkt->req;
    if (!request.hasVaddr() || !request.hasContextId()) {
        return false;
    }

    const unsigned destination = l1_bits ? 1 : l2_bits ? 2 : 3;
    const auto source = trigger.pfSourceType == PrefetchSourceType::PF_NONE ?
        pfSourceType : trigger.pfSourceType;
    const Addr region = base / regionSize;
    const auto [entry, accepted] = findOrInsertRegion(
        region, request.isSecure(), request.contextId(), decr, bits);
    // Attribute only newly accepted blocks. Training keeps the region source.
    if (source == PrefetchSourceType::SStride) {
        entry->stride_bits |= accepted;
    } else {
        entry->stride_bits &= ~accepted;
    }

    // A hit inherits the pending, in-flight or completed region translation.
    if (entry->request) {
        if (accepted && entry->request->paddr) {
            owner.notifyPrefetchReady(entry->request->readyTick);
        }
        return accepted != 0;
    }

    // Only a new region needs its own request for the base address.
    auto metadata = BufferedPrefetchRequest::prepareForBuffering(
        owner, AddrPriority(base, 0, source, trigger), destination,
        allow_same_page);
    if (!metadata) {
        table.invalidate(entry);
        return false;
    }

    entry->request = std::move(metadata);
    if (entry->request->paddr) {
        owner.notifyPrefetchReady(entry->request->readyTick);
    } else {
        owner.schedulePrefetchBufferProcessing();
    }
    return true;
}

bool
PrefetchFilter::hasPendingTranslation() const
{
    return std::any_of(table.begin(), table.end(), [](const Entry &entry) {
        return entry.readyForTranslation();
    });
}

bool
PrefetchFilter::issueTranslation(Queued &owner)
{
    const unsigned size = table.end() - table.begin();
    for (unsigned offset = 0; offset < size; ++offset) {
        const unsigned slot = (translationIndex + offset) % size;
        Entry &entry = table.begin()[slot];
        if (!entry.readyForTranslation()) {
            continue;
        }
        // Publish the grant before a possible synchronous TLB callback.
        entry.translating = true;
        translationIndex = (slot + 1) % size;
        ++stats.translationRequests;
        const auto generation = entry.generation;
        entry.request->requestTranslation(owner,
            [this, &owner, slot, generation](std::optional<Addr> paddr) {
                finishTranslation(owner, slot, generation, paddr);
            });
        return true;
    }
    return false;
}

void
PrefetchFilter::finishTranslation(Queued &owner, unsigned slot,
                                  uint64_t generation, std::optional<Addr> paddr)
{
    Entry &entry = table.begin()[slot];
    // The region may have been replaced while the lookup was in flight.
    if (!entry.isValid() || entry.generation != generation) {
        return;
    }
    entry.translating = false;
    if (!paddr) {
        ++stats.translationFaults;
        entry.request.reset();
        table.invalidate(&entry);
        return;
    }
    ++stats.translationSuccess;
    entry.request->paddr = paddr;
    entry.request->readyTick = std::max(curTick(), entry.request->readyTick);
    owner.notifyPrefetchReady(entry.request->readyTick);
}

Tick
PrefetchFilter::nextPrefetchReadyTime(unsigned level) const
{
    Tick ready = MaxTick;
    for (const auto &entry : table) {
        if (entry.hasPhysicalAddress() && pendingForLevel(entry, level)) {
            ready = std::min(ready, entry.request->readyTick);
        }
    }
    return ready;
}

std::optional<ReadyPrefetch>
PrefetchFilter::peekReadyPrefetch(unsigned level, Tick now) const
{
    const auto begin = table.begin();
    const unsigned size = table.end() - begin;
    for (unsigned offset = 0; offset < size; ++offset) {
        const unsigned slot = (outputIndex[level - 1] + offset) % size;
        const Entry &entry = begin[slot];
        if (!entry.hasPhysicalAddress() || entry.request->readyTick > now) {
            continue;
        }
        const uint64_t pending = pendingForLevel(entry, level);
        if (!pending) {
            continue;
        }
        const unsigned block = entry.decr_mode ? 63 - __builtin_clzll(pending) :
            __builtin_ctzll(pending);
        // The low six handle bits identify one of up to 64 region blocks.
        return ReadyPrefetch{
            *entry.request->paddr + Addr(block) * blkSize,
            entry.generation * 64 + block};
    }
    return std::nullopt;
}

PacketPtr
PrefetchFilter::takeReadyPrefetch(Queued &owner, unsigned level, uint64_t handle)
{
    const unsigned block = handle % 64;
    const uint64_t generation = handle / 64;
    for (auto &entry : table) {
        const uint64_t bit = uint64_t(1) << block;
        if (!entry.hasPhysicalAddress() || entry.generation != generation ||
            entry.request->readyTick > curTick() ||
            !(pendingForLevel(entry, level) & bit)) {
            continue;
        }
        const unsigned slots = table.end() - table.begin();
        outputIndex[level - 1] = (&entry - &*table.begin() + 1) % slots;
        markBlockSent(&entry, block);
        // Reuse the same block offset in the virtual and physical regions.
        const Addr offset = Addr(block) * blkSize;
        countIssued(level, (entry.stride_bits & bit) != 0);
        return entry.request->createPacket(
            owner, *entry.request->paddr + offset,
            entry.region_addr * regionSize + offset);
    }
    return nullptr;
}

void
PrefetchFilter::countIssued(unsigned level, bool from_stride)
{
    ++stats.prefetchIssued;

    if (pfSourceType == PrefetchSourceType::SStream) {
        auto &counter = from_stride ? stats.strideIssued : stats.streamIssued;
        ++counter;
    }

    statistics::Scalar *issued[] = {
        &stats.l1Issued, &stats.l2Issued, &stats.l3Issued};
    ++*issued[level - 1];
}

Addr
PrefetchFilter::regionHashTag(Addr region) const
{
    const Addr low = region & ((Addr(1) << REGION_ADDR_RAW_WIDTH) - 1);
    const Addr high = region >> REGION_ADDR_RAW_WIDTH;
    const Addr mask = (Addr(1) << vaddrHashWidth) - 1;
    const Addr hash = (high ^ (high >> vaddrHashWidth) ^
                      (high >> (2 * vaddrHashWidth))) & mask;
    return (hash << REGION_ADDR_RAW_WIDTH) | low;
}

} // namespace gem5::prefetch
