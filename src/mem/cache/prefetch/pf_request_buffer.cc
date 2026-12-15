#include "mem/cache/prefetch/pf_request_buffer.hh"

#include <algorithm>
#include <memory>
#include <utility>

#include "arch/generic/tlb.hh"
#include "base/trace.hh"
#include "debug/HWPrefetch.hh"
#include "mem/request.hh"
#include "sim/system.hh"

namespace gem5::prefetch
{

namespace
{

/** Return a usable PA or a failure to the buffer that issued the lookup. */
class PrefetchTranslationCallback final : public BaseMMU::Translation
{
  public:
    PrefetchTranslationCallback(
        System &system, std::function<void(std::optional<Addr>)> complete)
        : system(system), complete(std::move(complete))
    {}

    void markDelayed() override {}

    void
    finish(const Fault &fault, const RequestPtr &req, ThreadContext *,
           BaseMMU::Mode) override
    {
        std::unique_ptr<PrefetchTranslationCallback> self(this);
        if (fault == NoFault && req->hasPaddr() && !req->isUncacheable() &&
            system.isMemAddr(req->getPaddr())) {
            complete(req->getPaddr());
        } else {
            complete(std::nullopt);
        }
    }

  private:
    System &system;
    std::function<void(std::optional<Addr>)> complete;
};

} // anonymous namespace

std::optional<BufferedPrefetchRequest>
BufferedPrefetchRequest::prepareForBuffering(Queued &owner,
    const Queued::AddrPriority &candidate, unsigned destination,
    bool allow_same_page)
{
    const auto &trigger = candidate.pf_trigger_info.pkt;
    if (!trigger || !trigger->req || trigger->req->isUncacheable()) {
        return std::nullopt;
    }

    const Request &access = *trigger->req;
    const Addr addr = owner.blockAddress(candidate.addr);
    // A same-page VA can reuse the trigger's physical page when allowed.
    std::optional<Addr> known_pa;
    if (!candidate.forceTranslation) {
        if (!candidate.isVA) {
            known_pa = addr;
        } else if (allow_same_page && access.hasVaddr() && access.hasPaddr() &&
                   owner.samePage(addr, access.getVaddr())) {
            known_pa = owner.pageAddress(access.getPaddr()) + owner.pageOffset(addr);
        }
    }
    if ((!known_pa &&
         (!candidate.isVA || !owner.tlb || !access.hasContextId())) ||
        (known_pa && !owner.system->isMemAddr(*known_pa))) {
        return std::nullopt;
    }

    const auto source = owner.sanitizePfControlSourceType(candidate.pfSource);
    if (candidate.isVA && access.hasVaddr() &&
        !owner.samePage(addr, access.getVaddr())) {
        owner.statsQueued.pfSpanPage++;
        if (access.hasPaddr() &&
            owner.hasBeenPrefetched(access.getPaddr(), trigger->isSecure())) {
            owner.statsQueued.pfUsefulSpanPage++;
        }
    }
    owner.statsQueued.pfIdentified++;

    // Keep the trigger's context and security domain for translation.
    Request::Flags flags;
    if (trigger->isSecure()) {
        flags.set(Request::SECURE);
    }
    flags.set(Request::PREFETCH);
    const bool has_pc = access.hasPC();
    const Addr pc = has_pc ? access.getPC() : 0;
    RequestPtr request;
    if (candidate.isVA) {
        request = std::make_shared<Request>();
        request->setVirt(addr, owner.blkSize, flags, owner.requestorId, pc);
    } else {
        request = std::make_shared<Request>(addr, owner.blkSize, flags,
                                            owner.requestorId);
        if (has_pc) {
            request->setPC(pc);
        }
    }
    if (access.hasContextId()) {
        request->setContext(access.contextId());
    }
    request->setXsMetadata(Request::XsMetadata(source, candidate.depth));
    return BufferedPrefetchRequest{request, known_pa, destination,
        curTick() + owner.clockPeriod() * owner.latency,
        owner.tagPrefetch && has_pc};
}

void
BufferedPrefetchRequest::requestTranslation(Queued &owner,
    std::function<void(std::optional<Addr>)> complete) const
{
    // The callback may complete synchronously and remove the buffer entry.
    const RequestPtr translation_request = request;
    auto *tc = owner.system->threads[translation_request->contextId()];
    auto *translation = new PrefetchTranslationCallback(
        *owner.system, std::move(complete));
    const auto source = translation_request->getPFSource();
    BaseTLB *target = owner.translationTlb(source);
    DPRINTFS(HWPrefetch, &owner, "VA translation %s vaddr %#x target %s\n",
             prefetchSourceTypeName(source), translation_request->getVaddr(),
             target->name());
    if (owner.functionalTLB) {
        target->translateFunctional(translation_request, tc, translation,
                                    BaseMMU::Read);
    } else {
        target->translateTiming(translation_request, tc, translation,
                                BaseMMU::Read);
    }
}

PacketPtr
BufferedPrefetchRequest::createPacket(const Queued &owner, Addr paddr,
                                      std::optional<Addr> vaddr) const
{
    const Request &candidate = *request;
    const auto flags = candidate.isSecure() ?
        Request::PREFETCH | Request::SECURE : Request::PREFETCH;
    RequestPtr packet_request;
    if (candidate.hasVaddr()) {
        packet_request = std::make_shared<Request>();
        packet_request->setVirt(vaddr.value_or(candidate.getVaddr()),
                                owner.blkSize, flags, owner.requestorId,
                                candidate.getPC());
        packet_request->setPaddr(paddr);
    } else {
        packet_request = std::make_shared<Request>(paddr, owner.blkSize, flags,
                                                   owner.requestorId);
    }
    if (candidate.hasContextId()) {
        packet_request->setContext(candidate.contextId());
    }
    if (tagPC) {
        packet_request->setPC(candidate.getPC());
    }
    packet_request->setXsMetadata(candidate.getXsMetadata());
    packet_request->taskId(context_switch_task_id::Prefetcher);
    auto *pkt = new Packet(packet_request, MemCmd::HardPFReq);
    pkt->allocate();
    return pkt;
}

PFRequestBuffer::Stats::Stats(statistics::Group *parent, const char *name)
    : statistics::Group(parent, name),
      ADD_STAT(duplicates, statistics::units::Count::get(),
               "Duplicate block candidates"),
      ADD_STAT(droppedFull, statistics::units::Count::get(),
               "New block candidates dropped by a full source buffer"),
      ADD_STAT(translationRequests, statistics::units::Count::get(),
               "Translations started by the source buffer"),
      ADD_STAT(mergedTranslations, statistics::units::Count::get(),
               "Blocks joined to an existing page translation"),
      ADD_STAT(translationFaults, statistics::units::Count::get(),
               "Blocks dropped after a failed translation"),
      ADD_STAT(filtered, statistics::units::Count::get(),
               "Blocks dropped by physical address filtering")
{}

PFRequestBuffer::PFRequestBuffer(Queued &owner, unsigned capacity,
    bool merge_page_translations, const char *stats_name)
    : owner(owner), mergePageTranslations(merge_page_translations),
      entries(capacity), stats(&owner, stats_name)
{
    fatal_if(!capacity, "Invalid prefetch block buffer capacity %u", capacity);
}

void
PFRequestBuffer::setPaFilter(std::function<bool(Addr)> filter)
{
    paFilter = std::move(filter);
}

bool
PFRequestBuffer::sameContext(const Request &a, const Request &b) const
{
    return a.isSecure() == b.isSecure() &&
        a.hasContextId() == b.hasContextId() &&
        (!a.hasContextId() || a.contextId() == b.contextId());
}

bool
PFRequestBuffer::samePage(const Request &a, const Request &b) const
{
    return a.hasVaddr() && b.hasVaddr() && sameContext(a, b) &&
        owner.samePage(a.getVaddr(), b.getVaddr());
}

bool
PFRequestBuffer::duplicate(const Entry &entry,
                           const BufferedPrefetchRequest &request) const
{
    const auto &a = *entry.request.request;
    const auto &b = *request.request;
    if (entry.request.destination != request.destination ||
        !sameContext(a, b)) {
        return false;
    }
    if (a.hasVaddr() && b.hasVaddr()) {
        return a.getVaddr() == b.getVaddr();
    }
    return request.paddr && request.paddr == entry.request.paddr;
}

bool
PFRequestBuffer::tryInsert(const Queued::AddrPriority &candidate,
                           unsigned destination, bool allow_same_page)
{
    auto prepared = BufferedPrefetchRequest::prepareForBuffering(
        owner, candidate, destination, allow_same_page);
    return prepared && tryInsert(std::move(*prepared));
}

bool
PFRequestBuffer::tryInsert(BufferedPrefetchRequest incoming)
{
    // Scan past holes to catch duplicates and in-flight page translations.
    unsigned free_slot = entries.size();
    uint64_t translation_id = 0;
    for (unsigned slot = 0; slot < entries.size(); ++slot) {
        const auto &entry = entries[slot];
        if (!entry) {
            free_slot = std::min(free_slot, slot);
        } else if (duplicate(*entry, incoming)) {
            ++stats.duplicates;
            return false;
        } else if (mergePageTranslations && !incoming.paddr &&
                   entry->translationId &&
                   samePage(*entry->request.request, *incoming.request)) {
            translation_id = entry->translationId;
        }
    }
    if (free_slot == entries.size()) {
        ++stats.droppedFull;
        return false;
    }
    if (incoming.paddr && paFilter && paFilter(*incoming.paddr)) {
        ++stats.filtered;
        return false;
    }
    entries[free_slot] = Entry{std::move(incoming), nextHandle++, translation_id};
    const auto &request = entries[free_slot]->request;
    // A merged block waits for the existing callback to wake the sender.
    if (request.paddr) {
        owner.notifyPrefetchReady(request.readyTick);
    } else if (translation_id) {
        ++stats.mergedTranslations;
    } else {
        owner.schedulePrefetchBufferProcessing();
    }
    return true;
}

bool
PFRequestBuffer::hasPendingTranslation() const
{
    return std::any_of(entries.begin(), entries.end(), [](const auto &entry) {
        return entry && entry->readyForTranslation();
    });
}

void
PFRequestBuffer::issueTranslation()
{
    Entry *oldest = nullptr;
    for (auto &entry : entries) {
        if (entry && entry->readyForTranslation() &&
            (!oldest || entry->handle < oldest->handle)) {
            oldest = &*entry;
        }
    }
    if (!oldest) {
        return;
    }
    // Bind all waiters before issuing, since the TLB may finish inline.
    const uint64_t id = oldest->handle;
    const RequestPtr request = oldest->request.request;
    oldest->translationId = id;
    if (mergePageTranslations) {
        for (auto &entry : entries) {
            if (entry && entry->readyForTranslation() &&
                samePage(*request, *entry->request.request)) {
                entry->translationId = id;
                ++stats.mergedTranslations;
            }
        }
    }
    ++stats.translationRequests;
    oldest->request.requestTranslation(owner, [this, id](auto pa) {
        finishTranslation(id, pa);
    });
}

void
PFRequestBuffer::finishTranslation(uint64_t id, std::optional<Addr> translatedPa)
{
    Tick readyTick = MaxTick;
    bool released = false;
    for (auto &entry : entries) {
        if (!entry || entry->translationId != id) {
            continue;
        }
        if (!translatedPa) {
            ++stats.translationFaults;
            entry.reset();
            released = true;
            continue;
        }

        // Each block joined to this translation keeps its own page offset.
        const Addr paddr = owner.pageAddress(*translatedPa) +
            owner.pageOffset(entry->request.request->getVaddr());
        if (!owner.system->isMemAddr(paddr) || (paFilter && paFilter(paddr))) {
            ++stats.filtered;
            entry.reset();
            released = true;
            continue;
        }

        entry->request.paddr = paddr;
        entry->request.readyTick = std::max(curTick(), entry->request.readyTick);
        entry->translationId = 0;
        readyTick = std::min(readyTick, entry->request.readyTick);
    }
    // One completion can make several blocks ready at different ticks.
    if (readyTick != MaxTick) {
        owner.notifyPrefetchReady(readyTick);
    }
    if (released) {
        owner.schedulePrefetchBufferProcessing();
    }
}

Tick
PFRequestBuffer::nextPrefetchReadyTime() const
{
    Tick ready = MaxTick;
    for (const auto &entry : entries) {
        if (entry && entry->request.paddr) {
            ready = std::min(ready, entry->request.readyTick);
        }
    }
    return ready;
}

std::optional<ReadyPrefetch>
PFRequestBuffer::peekReadyPrefetch(Tick now) const
{
    const Entry *oldest = nullptr;
    for (const auto &entry : entries) {
        if (entry && entry->request.paddr && entry->request.readyTick <= now &&
            (!oldest || entry->handle < oldest->handle)) {
            oldest = &*entry;
        }
    }
    if (oldest) {
        return ReadyPrefetch{*oldest->request.paddr, oldest->handle};
    }
    return std::nullopt;
}

PacketPtr
PFRequestBuffer::takeReadyPrefetch(uint64_t handle)
{
    for (auto &entry : entries) {
        if (entry && entry->handle == handle && entry->request.paddr &&
            entry->request.readyTick <= curTick()) {
            auto *pkt = entry->request.createPacket(owner,
                                                   *entry->request.paddr);
            entry.reset();
            return pkt;
        }
    }
    return nullptr;
}

} // namespace gem5::prefetch
