/*
 * Copyright (c) 2026 Institute of Computing Technology, CAS
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "arch/riscv/prefetch_ptw.hh"

#include <algorithm>
#include <iterator>

#include "arch/riscv/page_size.hh"
#include "arch/riscv/pagetable_walker.hh"
#include "cpu/thread_context.hh"
#include "sim/faults.hh"

namespace gem5::RiscvISA
{

PrefetchPTW::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent, "prefetchFilter"),
      ADD_STAT(requests, statistics::units::Count::get(),
               "PTWFilterEntry tlb_req_count"),
      ADD_STAT(allocated, statistics::units::Count::get(),
               "PTWFilterEntry tlb_req_count_filtered"),
      ADD_STAT(full, statistics::units::Count::get(),
               "PTWFilterEntry tlb_req_full_count"),
      ADD_STAT(duplicate, statistics::units::Count::get(),
               "Requests matching an entry or earlier input"),
      ADD_STAT(responseBypass, statistics::units::Count::get(),
               "Inputs matching the registered response"),
      ADD_STAT(portConflict, statistics::units::Count::get(),
               "Adapter inputs exceeding one request per port per cycle"),
      ADD_STAT(lookupRequests, statistics::units::Count::get(),
               "Supported initial prefetch L1 TLB queries, including hits"),
      ADD_STAT(lookupOverrun, statistics::units::Count::get(),
               "Initial queries bypassing an occupied L1 request port"),
      ADD_STAT(lookupBlocked, statistics::units::Count::get(),
               "Client readiness attempts blocked by an occupied L1 port"),
      ADD_STAT(entryCycles, statistics::units::Cycle::get(),
               "PTWFilterEntry entry_cycle"),
      ADD_STAT(sentEntryCycles, statistics::units::Cycle::get(),
               "PTWFilterEntry sent_entry_cycle"),
      ADD_STAT(issued, statistics::units::Count::get(),
               "PTWFilterEntry ptw_req_count"),
      ADD_STAT(blocked, statistics::units::Count::get(),
               "PTWFilterEntry ptw_req_blocked"),
      ADD_STAT(responseMatch, statistics::units::Count::get(),
               "PTWFilterEntry ptw_resp_match_count"),
      ADD_STAT(released, statistics::units::Count::get(),
               "Entries released by response broadcasts"),
      ADD_STAT(refill, statistics::units::Count::get(),
               "Registered responses installed in the prefetch L1 TLB"),
      ADD_STAT(stale, statistics::units::Count::get(),
               "Late results discarded after context invalidation"),
      ADD_STAT(flushed, statistics::units::Count::get(),
               "Filter flushes")
{}

PrefetchPTW::PrefetchPTW(TLB &tlb)
    : tlb(tlb), event([this] { tick(); }, tlb.name() + ".prefetchFilter"),
      stats(&tlb)
{}

std::optional<unsigned>
PrefetchPTW::port(const RequestPtr &req)
{
    switch (req->getPFSource()) {
      case enums::CDP:
      case enums::HWP_BOP:
        return 0;
      case enums::Berti:
        return 1;
      case enums::SPht:
        return 2;
      default:
        return std::nullopt;
    }
}

bool
PrefetchPTW::lookupReady(const RequestPtr &req)
{
    const auto index = port(req);
    if (!req->isPrefetch() || !index)
        return true;
    const bool ready = lastLookup[*index] != tlb.getWalker()->clockEdge();
    stats.lookupBlocked += !ready;
    return ready;
}

void
PrefetchPTW::recordLookup(const RequestPtr &req)
{
    const auto index = port(req);
    if (!req->isPrefetch() || !index)
        return;
    const Tick edge = tlb.getWalker()->clockEdge();
    ++stats.lookupRequests;
    stats.lookupOverrun += lastLookup[*index] == edge;
    lastLookup[*index] = edge;
}

bool
PrefetchPTW::valid(const Waiter &waiter) const
{
    return tlb.translationContextValid(waiter.context, waiter.tc,
                                        waiter.req, waiter.mode);
}

void
PrefetchPTW::wake()
{
    if (!event.scheduled())
        tlb.schedule(event, tlb.getWalker()->clockEdge(Cycles(1)));
}

void
PrefetchPTW::enqueue(const RequestPtr &req, ThreadContext *tc,
                     BaseMMU::Translation *translation, Mode mode)
{
    const unsigned index = *port(req);
    const Tick ready = tlb.getWalker()->clockEdge(Cycles(1));
    Waiter waiter{req, tc, translation, mode,
                  tlb.captureTranslationContext(tc, req, mode)};
    auto &input = inputs[ready][index];
    if (input) {
        ++stats.portConflict;
        rejected.emplace_back(ready, std::move(waiter));
    } else {
        input = std::move(waiter);
    }
    wake();
}

PrefetchPTW::Translation::Translation(PrefetchPTW &owner,
                                     const Waiter &origin)
    : owner(owner), origin(origin), epoch(owner.epoch)
{
    // The internal operation must outlive the requesting callback and slot.
    this->origin.req = std::make_shared<Request>(*origin.req);
    this->origin.translation = nullptr;
}

bool
PrefetchPTW::Translation::squashed() const
{
    return epoch != owner.epoch || !owner.valid(origin);
}

void
PrefetchPTW::Translation::finish(const Fault &fault, const RequestPtr &req,
                                 ThreadContext *tc, Mode mode)
{
    if (squashed()) {
        ++owner.stats.stale;
    } else {
        owner.responses.push_back(Result{
            owner.tlb.getWalker()->clockEdge(Cycles(1)), epoch,
            origin, fault, std::move(refill)});
        owner.wake();
    }
    delete this;
}

bool
PrefetchPTW::owns(BaseMMU::Translation *translation) const
{
    const auto *proxy = dynamic_cast<Translation *>(translation);
    return proxy && &proxy->owner == this;
}

bool
PrefetchPTW::capture(BaseMMU::Translation *translation,
                     const TlbEntry &entry)
{
    auto *proxy = dynamic_cast<Translation *>(translation);
    if (!proxy || &proxy->owner != this)
        return false;
    proxy->refill = entry;
    if (!entry.isCompressed && tlb.isL1DirectCompressionEnabled()) {
        TlbEntry compressed;
        if (tlb.buildSingleL1CompressedEntry(proxy->origin.req->getVaddr(),
                                               entry, direct, compressed))
            proxy->refill = compressed;
    }
    proxy->refill->trieHandle = nullptr;
    return true;
}

PrefetchPTW::Filter::Response
PrefetchPTW::response(const Result &result) const
{
    Filter::Response resp;
    resp.vpn = result.origin.req->getVaddr() >> PageShift;
    resp.asid = result.origin.context.satp.asid;
    resp.validMask = 1U << (resp.vpn & 7);
    if (result.refill) {
        resp.level = result.refill->level;
        resp.global = result.refill->pte.g;
        if (result.refill->isCompressed)
            resp.validMask = result.refill->validIdx;
    }
    return resp;
}

void
PrefetchPTW::complete(Waiter waiter, const Result *result)
{
    Fault fault = std::make_shared<ReExec>();
    if (result && valid(waiter) && valid(result->origin) &&
        result->epoch == epoch) {
        fault = result->fault;
        if (fault == NoFault && result->refill) {
            waiter.req->setPaddr(tlb.getEntryPaddr(
                &*result->refill, waiter.req->getVaddr()));
            tlb.pma->check(waiter.req);
            fault = tlb.pmp->pmpCheck(waiter.req, waiter.mode,
                                      tlb.getMemPriv(waiter.tc, waiter.mode),
                                      waiter.tc);
        } else if (fault == NoFault) {
            fault = std::make_shared<ReExec>();
        }
    }
    waiter.translation->finish(fault, waiter.req, waiter.tc, waiter.mode);
}

void
PrefetchPTW::flush()
{
    ++epoch;
    ++stats.flushed;
    filter.advance({}, {}, 0, false, true);
    std::vector<Waiter> cancelled;
    for (auto &slot : waiters) {
        std::move(slot.begin(), slot.end(), std::back_inserter(cancelled));
        slot.clear();
    }
    // Inputs have already returned markDelayed to their clients. Complete
    // them once; issued operation proxies retain their own independent life.
    for (auto &[ready, frame] : inputs) {
        for (auto &input : frame) {
            if (input)
                cancelled.push_back(std::move(*input));
        }
    }
    inputs.clear();
    for (auto &refill : refills)
        std::move(refill.waiters.begin(), refill.waiters.end(),
                  std::back_inserter(cancelled));
    refills.clear();
    responses.clear();
    for (auto &waiter : cancelled)
        complete(std::move(waiter));
}

void
PrefetchPTW::tick()
{
    // Validate contexts before they can refill or issue. ASID/root changes
    // without an explicit local flush must not preserve old filter entries.
    bool stale = false;
    for (const auto &slot : waiters)
        stale |= !slot.empty() && !valid(slot.front());
    if (stale)
        flush();

    while (!refills.empty() && refills.front().ready <= curTick()) {
        auto refill = std::move(refills.front());
        refills.pop_front();
        if (refill.install && refill.result.epoch == epoch &&
            valid(refill.result.origin) &&
            refill.result.fault == NoFault && refill.result.refill) {
            const auto &entry = *refill.result.refill;
            tlb.insert(entry.vaddr, entry, false, direct);
            if (entry.isCompressed)
                tlb.recordL1CompressedEntry(entry);
            ++stats.refill;
        }
        for (auto &waiter : refill.waiters)
            complete(std::move(waiter),
                     refill.install ? &refill.result : nullptr);
    }
    while (!rejected.empty() && rejected.front().first <= curTick()) {
        auto waiter = std::move(rejected.front().second);
        rejected.pop_front();
        complete(std::move(waiter));
    }

    std::optional<Result> result;
    if (!responses.empty() && responses.front().ready <= curTick()) {
        result = std::move(responses.front());
        responses.pop_front();
        if (result->epoch != epoch || !valid(result->origin)) {
            ++stats.stale;
            result.reset();
        }
    }
    std::array<std::optional<Waiter>, Filter::Width> frame{};
    if (!inputs.empty() && inputs.begin()->first <= curTick()) {
        frame = std::move(inputs.begin()->second);
        inputs.erase(inputs.begin());
    }
    Filter::Inputs requests{};
    uint16_t asid = result ? result->origin.context.satp.asid : 0;
    for (unsigned port = 0; port < Filter::Width; ++port) {
        if (!frame[port])
            continue;
        if (!valid(*frame[port])) {
            complete(std::move(*frame[port]));
            frame[port].reset();
            continue;
        }
        asid = frame[port]->context.satp.asid;
        requests[port] = Filter::Request{
            frame[port]->req->getVaddr() >> PageShift};
    }
    const auto issue = filter.issue();
    std::optional<Waiter> origin;
    if (issue) {
        assert(!waiters[issue->index].empty());
        origin = waiters[issue->index].front();
    }
    const auto resp = result ? std::make_optional(response(*result)) :
                              std::nullopt;
    // The existing shared walker accepts a query every cycle. Its load/store
    // request arbitration is an explicit remaining boundary of this adapter.
    const auto events = filter.advance(requests, resp, asid, true);
    stats.requests += events.requests;
    stats.allocated += events.allocated;
    stats.full += events.full;
    stats.entryCycles += events.entryCycles;
    stats.sentEntryCycles += events.sentEntryCycles;
    stats.issued += events.issued;
    stats.blocked += events.blocked;
    stats.responseMatch += events.released != 0;
    std::vector<Waiter> completed;
    for (unsigned port = 0; port < Filter::Width; ++port) {
        if (!frame[port])
            continue;
        const auto &decision = events.ports[port];
        if (decision.responseMatch) {
            ++stats.responseBypass;
            completed.push_back(std::move(*frame[port]));
        } else if (decision.full) {
            complete(std::move(*frame[port]));
        } else {
            stats.duplicate += decision.entryMatch || decision.sameCycleMatch;
            waiters[decision.index].push_back(std::move(*frame[port]));
        }
    }
    for (unsigned i = 0; i < Filter::Size; ++i) {
        if (!(events.released & (1U << i)))
            continue;
        ++stats.released;
        std::move(waiters[i].begin(), waiters[i].end(),
                  std::back_inserter(completed));
        waiters[i].clear();
    }
    if (result && (events.released || !completed.empty())) {
        refills.push_back(Refill{tlb.getWalker()->clockEdge(Cycles(1)),
            std::move(*result), events.released != 0, std::move(completed)});
    }
    if (events.issued) {
        auto *proxy = new Translation(*this, *origin);
        tlb.startFilteredPtw(proxy->origin.req, proxy->origin.tc, proxy,
                              proxy->origin.mode);
    }
    const auto &entries = filter.inspect();
    if (!inputs.empty() || !responses.empty() || !refills.empty() ||
        !rejected.empty() || std::any_of(entries.begin(), entries.end(),
            [](const auto &entry) { return entry.valid; }))
        wake();
}

} // namespace gem5::RiscvISA
