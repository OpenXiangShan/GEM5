#include "mem/cache/prefetch/cdp_request_buffer.hh"

#include <algorithm>
#include <memory>
#include <utility>

#include "arch/generic/tlb.hh"
#include "base/bitfield.hh"
#include "debug/CDPdebug.hh"
#include "mem/request.hh"

namespace gem5::prefetch
{

struct CDPRequestBuffer::OutputPipeline
{
    struct Query
    {
        size_t slot;
        uint64_t handle;
        bool filtered = false;
    };

    CDPRequestBuffer &buffer;
    std::function<bool(Addr)> filter;
    FilterReadGrant grantRead;
    std::optional<Query> filterReadStage;
    std::optional<Query> filterResponseStage;
    std::optional<ReadyPrefetch> readyPrefetch;
    EventFunctionWrapper event;

    OutputPipeline(CDPRequestBuffer &buffer, std::function<bool(Addr)> filter, FilterReadGrant grantRead)
        : buffer(buffer),
          filter(std::move(filter)),
          grantRead(std::move(grantRead)),
          event([this] { step(); }, buffer.owner.name() + ".cdpFilter", false, Event::Default_Pri + 3)
    {
    }

    void wake(Tick when)
    {
        auto &owner = buffer.owner;
        if (!event.scheduled())
            owner.schedule(event, when);
        else if (when < event.when())
            owner.reschedule(event, when);
    }

    std::optional<Query> findNextQuery(Tick &nextReady) const
    {
        std::optional<Query> next;
        for (size_t slot = 0; slot < buffer.entries.size(); ++slot) {
            const auto &entry = buffer.entries[slot];
            if (!entry || !entry->request.paddr || (filterReadStage && filterReadStage->handle == entry->handle) ||
                (filterResponseStage && filterResponseStage->handle == entry->handle)) {
                continue;
            }
            if (entry->request.readyTick > curTick()) {
                nextReady = std::min(nextReady, entry->request.readyTick);
            } else if (!next || entry->handle < next->handle) {
                next = Query{slot, entry->handle};
            }
        }
        return next;
    }

    void grantQuery(std::optional<Query> &query, Tick &nextReady)
    {
        if (!grantRead)
            return;

        const bool granted = grantRead(query.has_value());
        if (query && granted) {
            const auto &request = buffer.entries[query->slot]->request;
            query->filtered = filter(*request.paddr);
        } else if (query) {
            query.reset();
            nextReady = buffer.owner.nextCycle();
        }
    }

    void finishFilterResponse()
    {
        if (!filterResponseStage)
            return;

        auto &owner = buffer.owner;
        auto &entry = buffer.entries[filterResponseStage->slot];
        if (!entry || entry->handle != filterResponseStage->handle)
            return;

        const Addr paddr = *entry->request.paddr;
        const bool filtered = grantRead ? filterResponseStage->filtered : filter(paddr);
        if (filtered) {
            ++buffer.stats.filtered;
            buffer.eraseEntry(filterResponseStage->slot);
            owner.schedulePrefetchBufferProcessing();
        } else {
            readyPrefetch = ReadyPrefetch{paddr, entry->handle};
            owner.notifyPrefetchReady(curTick());
        }
    }

    void step()
    {
        auto &owner = buffer.owner;
        // A request that lost last cycle's downstream arbitration can query again.
        readyPrefetch.reset();
        Tick nextReady = MaxTick;
        auto nextQuery = findNextQuery(nextReady);
        grantQuery(nextQuery, nextReady);
        finishFilterResponse();

        filterResponseStage = filterReadStage;
        filterReadStage = std::move(nextQuery);
        if (filterReadStage || filterResponseStage || readyPrefetch)
            wake(owner.nextCycle());
        else if (nextReady != MaxTick)
            wake(nextReady);
    }
};

CDPRequestBuffer::TlbRetryStats::TlbRetryStats(statistics::Group *parent)
    : statistics::Group(parent, "tlbRetry"),
      ADD_STAT(missResponses, statistics::units::Count::get(), "First-level TLB miss responses to source lookups"),
      ADD_STAT(retryRequests, statistics::units::Count::get(),
               "TLB lookups issued by entries that saw a previous miss"),
      ADD_STAT(retryMissResponses, statistics::units::Count::get(),
               "Retry lookups that missed in the first-level TLB"),
      ADD_STAT(firstMissBlocks, statistics::units::Count::get(), "Blocks marked for retry on their first page miss"),
      ADD_STAT(droppedBlocks, statistics::units::Count::get(), "Blocks dropped on a subsequent miss for their page"),
      ADD_STAT(firstMissesWithClear, statistics::units::Count::get(),
               "First lookup miss responses that cleared at least one block"),
      ADD_STAT(retryMissesWithClear, statistics::units::Count::get(),
               "Retry miss responses that cleared at least one block"),
      ADD_STAT(firstClearedBlocks, statistics::units::Count::get(), "Blocks cleared by a first lookup miss response"),
      ADD_STAT(retryClearedBlocks, statistics::units::Count::get(), "Blocks cleared by a retry miss response"),
      ADD_STAT(firstLookupsWithMarkedPeer, statistics::units::Count::get(),
               "First lookups issued with a marked block on the same page"),
      ADD_STAT(firstHitsWithMarkedPeer, statistics::units::Count::get(),
               "Successful first lookups issued with a marked same-page block"),
      ADD_STAT(firstMissesWithMarkedPeer, statistics::units::Count::get(),
               "First-level misses on first lookups issued with a marked "
               "same-page block"),
      ADD_STAT(blocksJoinedInFlight, statistics::units::Count::get(),
               "Newly inserted blocks that joined an in-flight lookup")
{
}

CDPRequestBuffer::CDPRequestBuffer(Queued &owner, unsigned capacity, bool mergePageTranslations, const char *statsName,
                                   Cycles tlbRetryInterval, std::function<bool(Addr)> filter,
                                   FilterReadGrant grantRead)
    : PFRequestBuffer(owner, capacity, mergePageTranslations, statsName),
      outputPipeline(std::make_unique<OutputPipeline>(*this, std::move(filter), std::move(grantRead))),
      retryAtBySlot(capacity, 0)
{
    if (tlbRetryInterval != Cycles(0)) {
        fatal_if(capacity > 64, "CDP translation mask supports up to 64 slots");
        tlbRetryStats.emplace(&stats);
        pageTranslation.emplace(tlbRetryInterval);
    }
}

CDPRequestBuffer::~CDPRequestBuffer() = default;

void
CDPRequestBuffer::prepareEntryForInsert(BufferedPrefetchRequest &request)
{
    if (request.paddr)
        request.readyTick = std::max(request.readyTick, owner.nextCycle());
}

void
CDPRequestBuffer::entryInserted(size_t slot)
{
    retryAtBySlot[slot] = 0;
}

void
CDPRequestBuffer::entryBecameReady(Tick readyTick)
{
    outputPipeline->wake(readyTick);
}

void
CDPRequestBuffer::entryJoinedTranslation()
{
    if (tlbRetryStats)
        ++tlbRetryStats->blocksJoinedInFlight;
}

void
CDPRequestBuffer::entryRemoved(size_t slot, uint64_t)
{
    retryAtBySlot[slot] = 0;
}

void
CDPRequestBuffer::selectTranslationCandidate()
{
    if (!pageTranslation || usesFunctionalTlb() || pageTranslation->selected)
        return;

    uint64_t readySlots = 0;
    for (unsigned slot = 0; slot < entries.size(); ++slot) {
        const auto &entry = entries[slot];
        if (!entry || !entry->readyForTranslation() || retryAtBySlot[slot] > curTick()) {
            continue;
        }
        const bool pageBusy =
            std::any_of(pageTranslation->inFlightPages.begin(), pageTranslation->inFlightPages.end(),
                        [&](const RequestPtr &page) { return samePage(*entry->request.request, *page); });
        if (!pageBusy)
            readySlots |= uint64_t{1} << slot;
    }
    if (!readySlots)
        return;

    const unsigned slot = pageTranslation->arbiter.selectSlot(readySlots, entries.size());
    pageTranslation->selected = SelectedEntry{*entries[slot], slot};
}

bool
CDPRequestBuffer::hasPendingTranslation() const
{
    if (pageTranslation && !usesFunctionalTlb())
        return pageTranslation->selected.has_value();
    return PFRequestBuffer::hasPendingTranslation();
}

void
CDPRequestBuffer::issueTranslation()
{
    if (pageTranslation && !usesFunctionalTlb()) {
        issuePageTranslation();
        return;
    }
    PFRequestBuffer::issueTranslation();
}

void
CDPRequestBuffer::wakeOutputPipeline()
{
    outputPipeline->wake(owner.nextCycle());
}

unsigned
CDPRequestBuffer::TranslationArbiter::selectSlot(uint64_t ready, unsigned capacity)
{
    // Match SentUnit's TwoLevelRRArbiter. Only the winning half advances.
    const uint64_t low = ready & mask(capacity / 2);
    const uint64_t high = ready & ~low;
    const bool useLow = low && (!high || preferLow);
    const uint64_t candidates = useLow ? low : high;
    uint64_t &preferred = useLow ? nextLow : nextHigh;

    // FastArbiter remembers the first pending slot above the previous grant.
    // If it disappeared, fall back to the lowest currently ready slot.
    const unsigned slot = findLsbSet((preferred & candidates) ? preferred : candidates);
    const uint64_t remaining = candidates & ~mask(slot + 1);
    preferred = remaining & -remaining;
    preferLow = useLow ? !high : low != 0;
    return slot;
}

void
CDPRequestBuffer::handleTlbMiss(const Request &request, bool isRetry)
{
    // The miss edge sets retryEn. The timer starts counting on the next
    // edge, and arbitration sees the expired timer one edge later.
    const Tick retryAt = owner.clockEdge(pageTranslation->retryInterval + Cycles(1));
    unsigned firstMissBlocks = 0;
    unsigned droppedBlocks = 0;
    for (unsigned slot = 0; slot < entries.size(); ++slot) {
        const auto &entry = entries[slot];
        if (!entry || !samePage(request, *entry->request.request))
            continue;

        if (retryAtBySlot[slot]) {
            eraseEntry(slot);
            ++droppedBlocks;
        } else {
            retryAtBySlot[slot] = retryAt;
            entries[slot]->translationId = 0;
            ++firstMissBlocks;
        }
    }
    ++tlbRetryStats->missResponses;
    if (isRetry) {
        ++tlbRetryStats->retryMissResponses;
        tlbRetryStats->retryMissesWithClear += droppedBlocks != 0;
        tlbRetryStats->retryClearedBlocks += droppedBlocks;
    } else {
        tlbRetryStats->firstMissesWithClear += droppedBlocks != 0;
        tlbRetryStats->firstClearedBlocks += droppedBlocks;
    }
    tlbRetryStats->firstMissBlocks += firstMissBlocks;
    tlbRetryStats->droppedBlocks += droppedBlocks;
    DPRINTFS(CDPdebug, &owner, "CDP TLB miss va=%#x first=%u dropped=%u retry_at=%llu\n", request.getVaddr(),
             firstMissBlocks, droppedBlocks, retryAt);
    if (firstMissBlocks) {
        // The owner schedules arbitration on the next edge. Wake one edge
        // earlier, after that edge's arbitration, to compete at expiry.
        auto *wakeup = new EventFunctionWrapper([this] { owner.schedulePrefetchBufferProcessing(); },
                                                owner.name() + ".cdpTlbRetry", true, Event::Default_Pri + 1);
        owner.schedule(wakeup, retryAt - owner.clockPeriod());
    }
}

void
CDPRequestBuffer::releasePageAfterResponse(const RequestPtr &request, Tick when)
{
    auto *release = new EventFunctionWrapper(
        [this, request] {
            auto &pages = pageTranslation->inFlightPages;
            auto it = std::find(pages.begin(), pages.end(), request);
            assert(it != pages.end());
            pages.erase(it);
            owner.schedulePrefetchBufferProcessing();
        },
        owner.name() + ".cdpTlbRelease", true, Event::Default_Pri + 1);
    owner.schedule(release, when);
}

void
CDPRequestBuffer::issuePageTranslation()
{
    SelectedEntry selected = std::move(*pageTranslation->selected);
    pageTranslation->selected.reset();
    const RequestPtr request = selected.entry.request.request;
    const bool retry = retryAtBySlot[selected.slot] != 0;
    bool markedPeer = false;
    if (!retry) {
        for (size_t slot = 0; slot < entries.size(); ++slot) {
            const auto &entry = entries[slot];
            if (entry && retryAtBySlot[slot] && samePage(*request, *entry->request.request)) {
                markedPeer = true;
                break;
            }
        }
    }
    ++stats.translationRequests;
    tlbRetryStats->retryRequests += retry;
    tlbRetryStats->firstLookupsWithMarkedPeer += markedPeer;
    pageTranslation->inFlightPages.push_back(request);
    DPRINTFS(CDPdebug, &owner, "CDP TLB lookup va=%#x handle=%llu retry_at=%llu\n", request->getVaddr(),
             selected.entry.handle, retryAtBySlot[selected.slot]);

    auto miss = [this, request, retry, markedPeer] {
        tlbRetryStats->firstMissesWithMarkedPeer += markedPeer;
        auto *response = new EventFunctionWrapper([this, request, retry] { handleTlbMiss(*request, retry); },
                                                  owner.name() + ".cdpTlbMiss", true);
        owner.schedule(response, owner.nextCycle());
        releasePageAfterResponse(request, owner.clockEdge(Cycles(2)));
    };
    auto hit = [this, request, markedPeer](std::optional<Addr> pa) {
        if (markedPeer && pa)
            ++tlbRetryStats->firstHitsWithMarkedPeer;
        const Tick responseTick = owner.clockEdge(Cycles(2));
        auto *response = new EventFunctionWrapper([this, request, pa] { finishPageTranslation(*request, pa); },
                                                  owner.name() + ".cdpTlbHit", true);
        owner.schedule(response, responseTick);
        releasePageAfterResponse(request, responseTick);
    };
    selected.entry.request.requestTranslation(owner, std::move(hit), std::move(miss), leafReturnExtra);
}

void
CDPRequestBuffer::finishPageTranslation(const Request &page, std::optional<Addr> translatedPa)
{
    for (unsigned slot = 0; slot < entries.size(); ++slot) {
        auto &entry = entries[slot];
        if (!entry || !samePage(page, *entry->request.request))
            continue;
        if (!translatedPa) {
            ++stats.translationFaults;
            eraseEntry(slot);
            continue;
        }
        if (entry->request.paddr)
            continue;
        if (retryAtBySlot[slot]) {
            DPRINTFS(CDPdebug, &owner, "CDP TLB translated after miss va=%#x handle=%llu\n",
                     entry->request.request->getVaddr(), entry->handle);
        }

        const Addr paddr = physicalAddress(*translatedPa, entry->request.request->getVaddr());
        if (!isMemoryAddress(paddr)) {
            ++stats.filtered;
            eraseEntry(slot);
            continue;
        }

        entry->request.paddr = paddr;
        entry->request.readyTick = std::max(owner.nextCycle(), entry->request.readyTick);
        entry->translationId = 0;
        entryBecameReady(entry->request.readyTick);
    }
}

Tick
CDPRequestBuffer::nextPrefetchReadyTime() const
{
    return outputPipeline->readyPrefetch ? curTick() : MaxTick;
}

std::optional<ReadyPrefetch>
CDPRequestBuffer::peekReadyPrefetch(Tick) const
{
    return outputPipeline->readyPrefetch;
}

PacketPtr
CDPRequestBuffer::takeReadyPrefetch(uint64_t handle)
{
    if (!outputPipeline->readyPrefetch || outputPipeline->readyPrefetch->handle != handle) {
        return nullptr;
    }
    auto *packet = PFRequestBuffer::takeReadyPrefetch(handle);
    if (packet)
        outputPipeline->readyPrefetch.reset();
    return packet;
}

}  // namespace gem5::prefetch
