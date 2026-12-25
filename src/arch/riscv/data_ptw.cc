/*
 * Copyright (c) 2026 Institute of Computing Technology, CAS
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "arch/riscv/data_ptw.hh"

#include <algorithm>
#include <iterator>
#include <type_traits>

#include "arch/riscv/faults.hh"
#include "arch/riscv/page_size.hh"
#include "arch/riscv/pagetable_walker.hh"
#include "cpu/thread_context.hh"
#include "sim/faults.hh"

namespace gem5::RiscvISA
{

DataPTW::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent, "dataFilter"),
      ADD_STAT(requests, statistics::units::Count::get(),
               "PTWFilterEntry tlb_req_count"),
      ADD_STAT(allocated, statistics::units::Count::get(),
               "PTWFilterEntry tlb_req_count_filtered"),
      ADD_STAT(full, statistics::units::Count::get(),
               "PTWFilterEntry tlb_req_full_count"),
      ADD_STAT(duplicate, statistics::units::Count::get(),
               "Inputs matching an entry or an earlier input"),
      ADD_STAT(responseBypass, statistics::units::Count::get(),
               "Inputs matching the registered response"),
      ADD_STAT(lookupRequests, statistics::units::Count::get(),
               "Initial L1 queries accepted on physical request ports"),
      ADD_STAT(lookupBlocked, statistics::units::Count::get(),
               "Client readiness attempts on occupied L1 ports"),
      ADD_STAT(lookupOverrun, statistics::units::Count::get(),
               "Queries rejected on occupied L1 request ports"),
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
               "Entries released by registered response broadcasts"),
      ADD_STAT(refill, statistics::units::Count::get(),
               "Physical L1 refills installed after the Filter register"),
      ADD_STAT(retry, statistics::units::Count::get(),
               "Rejected or invalidated callbacks returned to their clients"),
      ADD_STAT(fastHint, statistics::units::Count::get(),
               "Registered exact-VPN load hint pulses"),
      ADD_STAT(stale, statistics::units::Count::get(),
               "Late responses discarded after invalidation"),
      ADD_STAT(flushed, statistics::units::Count::get(),
               "Shared Filter flushes")
{}

DataPTW::Filters
DataPTW::makeFilter(unsigned group)
{
    switch (group) {
      case 0: return ptw_rtl::LoadFilter{};
      case 1: return ptw_rtl::StoreFilter{};
      case 2: return ptw_rtl::PrefetchFilter{};
      case 3: return InstructionFilter{};
      default: panic("Invalid data PTW group");
    }
}

DataPTW::Group::Group(TLB &tlb, unsigned index)
    : tlb(tlb), filter(makeFilter(index)), stats(&tlb)
{}

DataPTW::PteStats::PteStats(statistics::Group *parent)
    : statistics::Group(parent, "ptePrefetch"),
      ADD_STAT(inputs, statistics::units::Count::get(),
               "L2TlbPrefetch l2tlb_prefetch_input_count"),
      ADD_STAT(accepted, statistics::units::Count::get(),
               "L2TlbPrefetch l2tlb_prefetch_valid_count"),
      ADD_STAT(issued, statistics::units::Count::get(),
               "L2TlbPrefetch l2tlb_prefetch_output_count"),
      ADD_STAT(blockedCycles, statistics::units::Cycle::get(),
               "Internal PTE request valid without a cache-port grant"),
      ADD_STAT(overwritten, statistics::units::Count::get(),
               "Pending payload overwritten by a different input line"),
      ADD_STAT(historySuppressed, statistics::units::Count::get(),
               "Inputs suppressed by the four fired-line records"),
      ADD_STAT(responses, statistics::units::Count::get(),
               "Internal replies consumed without an external broadcast"),
      ADD_STAT(stale, statistics::units::Count::get(),
               "Internal callbacks canceled after context invalidation")
{}

DataPTW::DataPTW(TLB &load, TLB &store, TLB &prefetch, bool model_service,
                 bool pte_prefetch, bool indexed_slots, TLB *instruction_tlb)
    : walker(*load.getWalker()), modelService(model_service),
      ptePrefetchEnabled(pte_prefetch),
      indexedSlots(indexed_slots),
      instructionService(instruction_tlb != nullptr),
      event([this] { tick(); }, load.name() + ".dataPtw", false,
            Event::Default_Pri + 1)
{
    groups.resize(instructionService ? 4 : 3);
    fatal_if(store.getWalker() != &walker || prefetch.getWalker() != &walker,
             "Data PTW Filters must share a walker clock and service");
    const std::array<TLB *, 3> tlbs{{&load, &store, &prefetch}};
    for (unsigned i = 0; i < tlbs.size(); ++i) {
        groups[i] = std::make_unique<Group>(*tlbs[i], i);
        tlbs[i]->attachDataPtw(*this);
    }
    if (modelService) {
        walker.attachDataService(*this);
        load.attachL2Service(*this);
    }
    if (ptePrefetchEnabled)
        pteStats = std::make_unique<PteStats>(&walker);
    if (instructionService) {
        groups[3] = std::make_unique<Group>(*instruction_tlb, 3);
        instruction_tlb->attachInstructionPtw(*this, walker);
    }
}

unsigned
DataPTW::groupIndex(const TLB &tlb) const
{
    for (unsigned i = 0; i < groups.size(); ++i) {
        if (&groups[i]->tlb == &tlb)
            return i;
    }
    panic("L1 TLB is not attached to this data PTW Filter");
}

unsigned
DataPTW::port(unsigned group, const RequestPtr &req) const
{
    if (group == 3)
        return 0;
    if (group == 2) {
        switch (req->getPFSource()) {
          case enums::CDP:
          case enums::HWP_BOP: return 0;
          case enums::Berti: return 1;
          case enums::SPht: return 2;
          default: panic("Unsupported source on the prefetch L1 TLB");
        }
    }
    if (group == 0 && req->isPrefetch())
        return 3;
    const int index = req->translationPort();
    panic_if(index < 0 || index >= (group == 0 ? 3 : 2),
             "Data PTW needs the physical CPU translation port, got %d", index);
    return index;
}

DataPTW::Waiter
DataPTW::waiter(unsigned group, const RequestPtr &req, ThreadContext *tc,
                BaseMMU::Translation *translation, Mode mode)
{
    return Waiter{group, req, tc, translation, mode,
        groups[group]->tlb.captureTranslationContext(tc, req, mode)};
}

bool
DataPTW::valid(const Waiter &waiter) const
{
    return groups[waiter.group]->tlb.translationContextValid(
        waiter.context, waiter.tc, waiter.req, waiter.mode);
}

bool
DataPTW::lookupReady(const TLB &tlb, const RequestPtr &req)
{
    const unsigned index = groupIndex(tlb);
    auto &group = *groups[index];
    const bool ready = clearAt == MaxTick &&
        group.lastLookup[port(index, req)] != walker.clockEdge();
    group.stats.lookupBlocked += !ready;
    return ready;
}

void
DataPTW::beginInstructionGroup()
{
    if (instructionService) {
        assert(!instructionGroupActive);
        instructionGroupActive = true;
        instructionLookup.reset();
    }
}

void
DataPTW::endInstructionGroup()
{
    instructionGroupActive = false;
    instructionLookup.reset();
}

bool
DataPTW::recordLookup(TLB &tlb, const RequestPtr &req, ThreadContext *tc,
                      BaseMMU::Translation *translation, Mode mode)
{
    const unsigned index = groupIndex(tlb);
    auto &group = *groups[index];
    const unsigned input = port(index, req);
    if (index == 3 && instructionGroupActive) {
        if (clearAt == MaxTick && instructionLookup &&
            group.lastLookup[input] == walker.clockEdge() &&
            (instructionLookup->req->getVaddr() >> PageShift) ==
                (req->getVaddr() >> PageShift) &&
            instructionLookup->tc == tc &&
            instructionLookup->context ==
                tlb.captureTranslationContext(tc, req, mode)) {
            // ICachePrefetchPipe uses the first cache line's page tag for
            // both same-page blocks. Keep per-fragment permission/PMP checks
            // and callbacks, but consume only that one physical lookup.
            return true;
        }
    }
    if (clearAt != MaxTick || group.lastLookup[input] == walker.clockEdge()) {
        ++group.stats.lookupOverrun;
        retries.emplace_back(walker.clockEdge(Cycles(1)),
                             waiter(index, req, tc, translation, mode));
        wake();
        return false;
    }
    ++group.stats.lookupRequests;
    group.lastLookup[input] = walker.clockEdge();
    if (index == 3 && instructionGroupActive)
        instructionLookup = waiter(index, req, tc, nullptr, mode);
    return true;
}

void
DataPTW::enqueue(TLB &tlb, const RequestPtr &req, ThreadContext *tc,
                 BaseMMU::Translation *translation, Mode mode)
{
    const unsigned index = groupIndex(tlb);
    auto &group = *groups[index];
    const Tick ready = walker.clockEdge(Cycles(1));
    auto &input = group.inputs[ready][port(index, req)];
    if (index == 3 && input) {
        assert(instructionGroupActive &&
            (input->req->getVaddr() >> PageShift) ==
                (req->getVaddr() >> PageShift));
        group.inputAliases[ready].push_back(
            waiter(index, req, tc, translation, mode));
        wake();
        return;
    }
    assert(!input);
    input = waiter(index, req, tc, translation, mode);
    wake();
}

DataPTW::Translation::Translation(DataPTW &owner, const Waiter &origin,
                                 bool internal)
    : owner(owner), origin(origin), epoch(owner.epoch), internal(internal)
{
    this->origin.req = std::make_shared<Request>(*origin.req);
    this->origin.translation = nullptr;
}

bool
DataPTW::Translation::squashed() const
{
    return epoch != owner.epoch || !owner.valid(origin);
}

void
DataPTW::Translation::finish(const Fault &fault, const RequestPtr &req,
                            ThreadContext *tc, Mode mode)
{
    if (squashed()) {
        if (internal)
            ++owner.pteStats->stale;
        else
            ++owner.groups[origin.group]->stats.stale;
        if (heldLevel >= 0)
            owner.walker.releaseDataResponse(heldLevel, heldSlot);
    } else {
        const unsigned priority = cacheReply ? 2 :
            refill && refill->level != 0 ? 1 : 0;
        owner.responses.push_back(Result{owner.walker.clockEdge(), epoch,
            origin, fault, std::move(refill), priority, heldLevel, internal,
            heldSlot});
        if (owner.modelService && !cacheReply)
            owner.responses.back().ready = owner.walker.clockEdge(Cycles(1));
        owner.wake();
    }
    delete this;
}

bool
DataPTW::owns(BaseMMU::Translation *translation) const
{
    const auto *proxy = dynamic_cast<Translation *>(translation);
    return proxy && &proxy->owner == this;
}

bool
DataPTW::internal(BaseMMU::Translation *translation) const
{
    const auto *proxy = dynamic_cast<Translation *>(translation);
    return proxy && &proxy->owner == this && proxy->internal;
}

bool
DataPTW::hasLlResponse(Addr vpn) const
{
    return std::any_of(responses.begin(), responses.end(),
        [&](const auto &reply) {
            return reply.heldSlot >= 0 && reply.epoch == epoch &&
                (reply.origin.req->getVaddr() >> (PageShift + 3)) ==
                    (vpn >> 3);
        });
}

bool
DataPTW::cacheResponseReady(BaseMMU::Translation *translation) const
{
    const auto *proxy = dynamic_cast<Translation *>(translation);
    assert(proxy && &proxy->owner == this);
    return proxy->origin.group != 3 || !instructionResponse;
}

void
DataPTW::observePteQuery(TLB &source, const RequestPtr &req, ThreadContext *tc,
                         Mode mode)
{
    if (!ptePrefetchEnabled)
        return;
    assert(!pteInput);
    pteInput = waiter(groupIndex(source), std::make_shared<Request>(*req),
                       tc, nullptr, mode);
    ++pteStats->inputs;
}

bool
DataPTW::capture(BaseMMU::Translation *translation, const TlbEntry &entry)
{
    auto *proxy = dynamic_cast<Translation *>(translation);
    if (!proxy || &proxy->owner != this)
        return false;
    auto &tlb = groups[proxy->origin.group]->tlb;
    proxy->refill = entry;
    if (!entry.isCompressed) {
        TlbEntry compressed;
        if (tlb.buildSingleL1CompressedEntry(proxy->origin.req->getVaddr(),
                                              entry, direct, compressed))
            proxy->refill = compressed;
    }
    proxy->refill->trieHandle = nullptr;
    return true;
}

void
DataPTW::markCacheReply(BaseMMU::Translation *translation)
{
    auto *proxy = dynamic_cast<Translation *>(translation);
    assert(proxy && &proxy->owner == this);
    proxy->cacheReply = true;
}

bool
DataPTW::holdWalkResponse(BaseMMU::Translation *translation, int level,
                           int slot)
{
    auto *proxy = dynamic_cast<Translation *>(translation);
    if (!modelService || !proxy || &proxy->owner != this)
        return false;
    assert(proxy->heldLevel == -1);
    proxy->heldLevel = level;
    proxy->heldSlot = slot;
    return true;
}

void
DataPTW::enqueueL2Fill(TLB &tlb, Addr vpn, const TlbEntry &entry,
                      int level, int choose, unsigned pte)
{
    assert(modelService);
    // A physical read can complete several coalesced waiters. Merge identical
    // row writes, while distinct refills compete for the single cache port.
    const unsigned shift = PageShift + level * LEVEL_BITS + 3;
    auto matching = std::find_if(l2Fills.rbegin(), l2Fills.rend(),
        [&](const auto &fill) {
            const auto &first = fill.writes.front();
            return fill.born == curTick() && first.choose == choose &&
                first.entry.asid == entry.asid &&
                (first.vpn >> shift) == (vpn >> shift);
        });
    L2Write write{&tlb, vpn, entry, level, choose, pte};
    write.entry.trieHandle = nullptr;
    if (matching != l2Fills.rend()) {
        const auto duplicate = std::find_if(matching->writes.begin(),
            matching->writes.end(), [&](const auto &old) {
                return old.pte == pte;
            });
        if (duplicate == matching->writes.end()) {
            matching->writes.push_back(std::move(write));
            wake();
            return;
        }
        if (duplicate->entry.pte == entry.pte)
            return;
    }
    l2Fills.push_back(L2Fill{curTick(), walker.clockEdge(Cycles(1)), epoch,
        {std::move(write)}});
    wake();
}

DataPTW::Filter::Response
DataPTW::response(const Result &result) const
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
DataPTW::retry(Waiter waiter)
{
    ++groups[waiter.group]->stats.retry;
    if (waiter.translation->timingRetry(waiter.req))
        return;
    panic_if(!waiter.req->isPrefetch(),
             "Data PTW rejection requires a replay-capable CPU client");
    waiter.translation->finish(std::make_shared<ReExec>(), waiter.req,
                                waiter.tc, waiter.mode);
}

void
DataPTW::issueExternal(const Waiter &origin)
{
    if (modelService) {
        assert(outstanding < 40);
        ++outstanding;
        walker.recordDataRequest();
    }
    auto *proxy = new Translation(*this, origin);
    groups[origin.group]->tlb.startFilteredPtw(proxy->origin.req,
        proxy->origin.tc, proxy, proxy->origin.mode);
}

void
DataPTW::complete(Waiter waiter, const Result &result)
{
    if (result.epoch != epoch || !valid(waiter) || !valid(result.origin)) {
        retry(std::move(waiter));
        return;
    }
    auto &tlb = groups[waiter.group]->tlb;
    Fault fault;
    if (result.refill) {
        const auto &entry = *result.refill;
        // A shared response can satisfy different access modes. Recheck the
        // PTE and PMP for each waiter instead of broadcasting the origin's
        // load/store fault or physical address.
        fault = tlb.L2TLBCheck(entry.pte, entry.level, waiter.context.status,
            waiter.context.pmode, waiter.req->getVaddr(), waiter.mode,
            waiter.req, false, false);
        if (fault == NoFault) {
            waiter.req->setPaddr(tlb.getEntryPaddr(&entry,
                                                   waiter.req->getVaddr()));
            tlb.pma->check(waiter.req);
            fault = tlb.pmp->pmpCheck(waiter.req, waiter.mode,
                                      waiter.context.pmode, waiter.tc);
        }
    } else if (result.fault != NoFault) {
        const auto cause = result.fault->exception();
        if (cause == LOAD_PAGE || cause == STORE_PAGE || cause == INST_PAGE) {
            fault = tlb.createPagefault(waiter.req->getVaddr(), 0,
                                         waiter.mode, false);
        } else if (cause == LOAD_ACCESS || cause == STORE_ACCESS ||
                   cause == INST_ACCESS) {
            fault = std::make_shared<AddressFault>(waiter.req->getVaddr(), 0,
                waiter.mode == BaseMMU::Execute ? INST_ACCESS :
                waiter.mode == BaseMMU::Write ? STORE_ACCESS : LOAD_ACCESS);
        } else {
            retry(std::move(waiter));
            return;
        }
    } else {
        retry(std::move(waiter));
        return;
    }
    waiter.translation->finish(fault, waiter.req, waiter.tc, waiter.mode);
}

void
DataPTW::wake()
{
    if (!event.scheduled())
        groups[0]->tlb.schedule(event, walker.clockEdge(Cycles(1)));
}

void
DataPTW::flush()
{
    if (lastFlush == curTick())
        return;
    lastFlush = curTick();
    instructionLookup.reset();
    ++epoch;
    outstanding = 0;
    l2Fills.clear();
    clearAt = walker.clockEdge(Cycles(2));
    if (ptePrefetchEnabled) {
        ptePrefetch.advance(std::nullopt, false, true);
        pteInput.reset();
        pteOrigin.reset();
    }
    std::vector<Waiter> cancelled;
    for (auto &group : groups) {
        ++group->stats.flushed;
        for (auto &slot : group->waiters) {
            std::move(slot.begin(), slot.end(), std::back_inserter(cancelled));
            slot.clear();
        }
        for (auto &[ready, frame] : group->inputs) {
            for (auto &input : frame) {
                if (input)
                    cancelled.push_back(std::move(*input));
            }
        }
        group->inputs.clear();
        for (auto &[ready, aliases] : group->inputAliases)
            std::move(aliases.begin(), aliases.end(),
                      std::back_inserter(cancelled));
        group->inputAliases.clear();
    }
    for (auto &refill : refills)
        std::move(refill.waiters.begin(), refill.waiters.end(),
                  std::back_inserter(cancelled));
    refills.clear();
    hints.clear();
    for (const auto &result : responses) {
        if (result.heldLevel >= 0)
            walker.releaseDataResponse(result.heldLevel, result.heldSlot);
    }
    responses.clear();
    if (indexedSlots)
        walker.flushDataSlots();
    registered.reset();
    if (instructionRequest)
        instructionRequest.reset();
    instructionResponse.reset();
    instructionRegistered.reset();
    for (auto &waiter : cancelled)
        retry(std::move(waiter));
    wake();
}

void
DataPTW::advance(unsigned index, const std::optional<Result> &result,
                  uint16_t asid, bool ready, bool flush)
{
    auto &group = *groups[index];
    std::array<std::optional<Waiter>, 4> frame{};
    std::vector<Waiter> aliases;
    if (!group.inputs.empty() && group.inputs.begin()->first <= curTick()) {
        const Tick ready = group.inputs.begin()->first;
        frame = std::move(group.inputs.begin()->second);
        group.inputs.erase(group.inputs.begin());
        const auto found = group.inputAliases.find(ready);
        if (found != group.inputAliases.end()) {
            aliases = std::move(found->second);
            group.inputAliases.erase(found);
        }
    }
    const auto resp = result ? std::make_optional(response(*result)) :
                              std::nullopt;
    std::visit([&](auto &filter) {
        using F = std::decay_t<decltype(filter)>;
        typename F::Inputs inputs{};
        for (unsigned p = 0; p < F::Width; ++p) {
            if (frame[p]) {
                inputs[p] = typename F::Request{
                    frame[p]->req->getVaddr() >> PageShift};
            }
        }
        std::optional<typename F::Response> translated;
        if (resp) {
            translated = typename F::Response{resp->vpn, resp->level,
                resp->validMask, resp->asid, resp->global};
        }
        const auto issue = filter.issue();
        std::optional<Waiter> origin;
        if (issue && ready) {
            assert(!group.waiters[issue->index].empty());
            origin = group.waiters[issue->index].front();
        }
        const auto events = filter.advance(inputs, translated, asid, ready,
                                             flush);
        auto &stats = group.stats;
        stats.requests += events.requests;
        stats.allocated += events.allocated;
        stats.full += events.full;
        stats.entryCycles += events.entryCycles;
        stats.sentEntryCycles += events.sentEntryCycles;
        stats.issued += events.issued;
        stats.blocked += events.blocked;
        stats.responseMatch += events.released != 0;
        std::vector<Waiter> completed;
        for (unsigned p = 0; p < F::Width; ++p) {
            if (!frame[p])
                continue;
            const auto &decision = events.ports[p];
            if (decision.responseMatch) {
                ++stats.responseBypass;
                if (events.released)
                    completed.push_back(std::move(*frame[p]));
                else
                    retries.emplace_back(walker.clockEdge(Cycles(1)),
                                          std::move(*frame[p]));
            } else if (decision.full) {
                retries.emplace_back(walker.clockEdge(Cycles(1)),
                                      std::move(*frame[p]));
            } else {
                stats.duplicate += decision.entryMatch ||
                                   decision.sameCycleMatch;
                group.waiters[decision.index].push_back(std::move(*frame[p]));
            }
        }
        if (!aliases.empty()) {
            assert(index == 3 && events.requests == 1);
            const auto &decision = events.ports[0];
            for (auto &alias : aliases) {
                if (decision.responseMatch && events.released) {
                    completed.push_back(std::move(alias));
                } else if (decision.responseMatch || decision.full) {
                    retries.emplace_back(walker.clockEdge(Cycles(1)),
                                          std::move(alias));
                } else {
                    group.waiters[decision.index].push_back(std::move(alias));
                }
            }
        }
        for (unsigned i = 0; i < F::Size; ++i) {
            if (!(events.released & (1U << i)))
                continue;
            ++stats.released;
            std::move(group.waiters[i].begin(), group.waiters[i].end(),
                      std::back_inserter(completed));
            group.waiters[i].clear();
        }
        if (result && events.released) {
            refills.push_back(Refill{walker.clockEdge(Cycles(1)), *result,
                index, std::move(completed)});
        }
        if (events.issued) {
            if (index == 3) {
                assert(!instructionRequest);
                instructionRequest = std::make_pair(
                    walker.clockEdge(Cycles(1)), *origin);
            } else {
                issueExternal(*origin);
            }
        }
    }, group.filter);
}

void
DataPTW::tick()
{
    // The RTL outstanding counter gives no same-cycle response credit.
    const unsigned startOutstanding = outstanding;
    bool stale = false;
    if (pteOrigin && ptePrefetch.valid())
        stale |= !valid(*pteOrigin);
    for (const auto &group : groups) {
        for (const auto &slot : group->waiters)
            stale |= !slot.empty() && !valid(slot.front());
        for (const auto &[ready, frame] : group->inputs) {
            for (const auto &input : frame)
                stale |= input && !valid(*input);
        }
    }
    if (stale)
        flush();

    l2RefillBusy = false;
    if (modelService && !l2Fills.empty() &&
        l2Fills.front().ready <= curTick()) {
        auto fill = std::move(l2Fills.front());
        l2Fills.pop_front();
        if (fill.epoch == epoch) {
            l2RefillBusy = true;
            walker.notifyDataFill(fill.writes.front().entry);
            for (const auto &write : fill.writes) {
                write.tlb->L2TLBInsert(write.vpn, write.entry, write.level,
                    write.choose, write.pte, false, direct);
            }
        }
    }
    if (modelService)
        walker.advanceDataService();

    while (!refills.empty() && refills.front().ready <= curTick()) {
        auto refill = std::move(refills.front());
        refills.pop_front();
        auto &group = *groups[refill.group];
        if (refill.result.epoch == epoch && valid(refill.result.origin) &&
            refill.result.refill) {
            const auto &entry = *refill.result.refill;
            group.tlb.insert(entry.vaddr, entry, false, direct);
            if (entry.isCompressed)
                group.tlb.recordL1CompressedEntry(entry);
            ++group.stats.refill;
        }
        for (auto &waiter : refill.waiters)
            complete(std::move(waiter), refill.result);
    }
    while (!hints.empty() && hints.front().ready <= curTick()) {
        const auto hint = hints.front();
        hints.pop_front();
        if (hint.epoch != epoch)
            continue;
        ++groups[0]->stats.fastHint;
        for (unsigned i = 0; i < 16; ++i) {
            if (hint.mask & (1U << i)) {
                for (auto &waiter : groups[0]->waiters[i]) {
                    if (valid(waiter))
                        waiter.translation->timingHint(waiter.req);
                }
            }
        }
    }
    while (!retries.empty() && retries.front().first <= curTick()) {
        auto waiter = std::move(retries.front().second);
        retries.pop_front();
        retry(std::move(waiter));
    }

    std::optional<Result> raw;
    int llOutput = 6;
    if (indexedSlots) {
        for (const auto &reply : responses) {
            if (reply.ready <= curTick() && reply.heldSlot >= 0)
                llOutput = std::min(llOutput, reply.heldSlot);
        }
    }
    // Internal PTE sources are always ready and do not use the external
    // cache/upper/LL response arbiter or the outstanding counter.
    for (auto it = responses.begin(); it != responses.end();) {
        if (!it->internal || it->ready > curTick() ||
            (indexedSlots && it->heldSlot >= 0 &&
             it->heldSlot != llOutput)) {
            ++it;
            continue;
        }
        if (it->heldLevel >= 0)
            walker.releaseDataResponse(it->heldLevel, it->heldSlot);
        if (it->epoch == epoch && valid(it->origin))
            ++pteStats->responses;
        else
            ++pteStats->stale;
        it = responses.erase(it);
    }
    auto selectResponse = [&](bool instruction) -> std::optional<Result> {
        auto selected = responses.end();
        for (auto it = responses.begin(); it != responses.end(); ++it) {
            if (!modelService && it != responses.begin())
                break;
            if (it->ready > curTick() || it->internal ||
                (it->origin.group == 3) != instruction)
                continue;
            if (indexedSlots && it->heldSlot >= 0 &&
                it->heldSlot != llOutput)
                continue;
            if (selected == responses.end() ||
                (modelService && it->priority > selected->priority))
                selected = it;
            if (!modelService)
                break;
        }
        if (selected == responses.end())
            return std::nullopt;
        auto reply = std::move(*selected);
        responses.erase(selected);
        if (reply.heldLevel >= 0) {
            walker.releaseDataResponse(reply.heldLevel, reply.heldSlot);
            reply.heldLevel = -1;
        }
        if (modelService && reply.epoch == epoch) {
            assert(outstanding != 0);
            --outstanding;
        }
        if (reply.epoch != epoch || !valid(reply.origin)) {
            ++groups[reply.origin.group]->stats.stale;
            return std::nullopt;
        }
        return reply;
    };
    raw = selectResponse(false);
    std::optional<Result> instructionRaw;
    const bool instructionResponseFull = bool(instructionResponse);
    if (instructionResponse && instructionResponse->ready <= curTick()) {
        instructionRaw = std::move(instructionResponse);
        instructionResponse.reset();
    }
    if (instructionService && !instructionResponseFull) {
        instructionResponse = selectResponse(true);
        if (instructionResponse)
            instructionResponse->ready = walker.clockEdge(Cycles(1));
    }
    if (raw) {
        uint16_t mask = 0;
        const auto &filter = std::get<ptw_rtl::LoadFilter>(groups[0]->filter);
        for (unsigned i = 0; i < filter.Size; ++i) {
            const auto &entry = filter.inspect()[i];
            if (entry.valid && entry.request.vpn ==
                (raw->origin.req->getVaddr() >> PageShift))
                mask |= 1U << i;
        }
        if (mask)
            hints.push_back(Hint{walker.clockEdge(Cycles(1)), epoch, mask});
    }

    const bool clearing = clearAt != MaxTick;
    const bool flushNow = clearing && clearAt <= curTick();
    if (modelService) {
        const bool valid = instructionRequest ||
            std::any_of(groups.begin(), groups.begin() + 3,
            [](const auto &group) {
                return std::visit([](const auto &f) { return bool(f.issue()); },
                                   group->filter);
            });
        walker.recordDataServiceCycle(startOutstanding, valid, l2RefillBusy);
    }
    unsigned chosen = 3;
    const bool instructionRequestFull = bool(instructionRequest);
    const bool serviceReady = !modelService ||
        (!l2RefillBusy && walker.dataServiceReady());
    const bool handoff = modelService && !clearing && serviceReady &&
        walker.dataHandoffReady();
    if (handoff)
        walker.issueDataHandoff();
    const bool replay = modelService && !clearing && serviceReady && !handoff &&
        walker.dataReplayReady();
    if (replay)
        walker.issueDataReplay();
    const bool instructionGrant = instructionRequest &&
        instructionRequest->first <= curTick() && !clearing && serviceReady &&
        !handoff && !replay && startOutstanding < 40;
    if (instructionGrant) {
        const auto origin = instructionRequest->second;
        instructionRequest.reset();
        issueExternal(origin);
    }
    if (!clearing && serviceReady && !handoff && !replay && !instructionGrant &&
        (!modelService || startOutstanding < 40)) {
        for (unsigned offset = 1; offset <= 3; ++offset) {
            const unsigned index = (lastGrant + offset) % 3;
            if (std::visit([](auto &f) { return bool(f.issue()); },
                           groups[index]->filter)) {
                chosen = index;
                break;
            }
        }
    }
    uint16_t asid = registered ? registered->origin.context.satp.asid : 0;
    for (const auto &group : groups) {
        if (!group->inputs.empty()) {
            for (const auto &input : group->inputs.begin()->second) {
                if (input)
                    asid = input->context.satp.asid;
            }
        }
    }
    // Data Filters share RR arbitration. The instruction Filter feeds its
    // separate non-passthrough request and response repeater registers.
    for (unsigned i = 0; i < 3; ++i)
        advance(i, registered, asid, chosen == i, flushNow);
    if (instructionService) {
        const uint16_t instructionAsid = instructionRegistered ?
            instructionRegistered->origin.context.satp.asid : asid;
        advance(3, instructionRegistered, instructionAsid,
                  !clearing && !instructionRequestFull, flushNow);
    }
    if (ptePrefetchEnabled) {
        const bool ready = !clearing && serviceReady && !handoff && !replay &&
            chosen == 3 && !instructionGrant;
        const bool fire = ptePrefetch.valid() && ready;
        if (fire) {
            assert(pteOrigin);
            auto origin = *pteOrigin;
            const Addr address = sext<50>(ptePrefetch.vpn() << PageShift);
            origin.group = 0;
            origin.mode = BaseMMU::Read;
            origin.req = std::make_shared<Request>(address, 8,
                Request::PREFETCH, origin.req->requestorId(), 0,
                origin.tc->contextId());
            origin.context = groups[0]->tlb.captureTranslationContext(
                origin.tc, origin.req, origin.mode);
            auto *proxy = new Translation(*this, origin, true);
            ++pteStats->issued;
            groups[0]->tlb.startFilteredPtw(proxy->origin.req, origin.tc,
                                            proxy, origin.mode);
        }
        pteStats->blockedCycles += ptePrefetch.valid() && !ready;
        const auto input = pteInput ? std::make_optional(
            pteInput->req->getVaddr() >> PageShift) : std::nullopt;
        if (input && ptePrefetch.valid() && !fire) {
            const auto target = (((*input >> 3) + 1) << 3) &
                ptw_rtl::PtePrefetch::VpnMask;
            pteStats->overwritten += target != ptePrefetch.vpn();
        }
        const bool accepted = ptePrefetch.advance(input, ready, flushNow);
        pteStats->accepted += accepted;
        pteStats->historySuppressed += input && !accepted && !flushNow;
        if (pteInput)
            pteOrigin = std::move(pteInput);
        pteInput.reset();
    }
    if (chosen != 3)
        lastGrant = chosen;
    registered = std::move(raw);
    instructionRegistered = std::move(instructionRaw);
    if (flushNow)
        clearAt = MaxTick;

    bool active = clearAt != MaxTick || registered || !responses.empty() ||
                  !refills.empty() || !hints.empty() || !retries.empty();
    active |= instructionRequest || instructionResponse ||
              instructionRegistered;
    active |= modelService &&
        (walker.dataServicePending() || !l2Fills.empty());
    active |= ptePrefetchEnabled && ptePrefetch.valid();
    for (const auto &group : groups) {
        active |= !group->inputs.empty();
        active |= std::visit([](auto &f) {
            return std::any_of(f.inspect().begin(), f.inspect().end(),
                [](const auto &entry) { return entry.valid; });
        }, group->filter);
    }
    if (active)
        wake();
}

} // namespace gem5::RiscvISA
