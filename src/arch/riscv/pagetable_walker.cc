/*
 * Copyright (c) 2012 ARM Limited
 * Copyright (c) 2020 Barkhausen Institut
 * All rights reserved.
 *
 * The license below extends only to copyright in the software and shall
 * not be construed as granting a license to any other intellectual
 * property including but not limited to intellectual property relating
 * to a hardware implementation of the functionality of the software
 * licensed hereunder.  You may use the software subject to the license
 * terms below provided that you ensure that this notice is replicated
 * unmodified and in its entirety in all distributions of the software,
 * modified or unmodified, in source code or in binary form.
 *
 * Copyright (c) 2007 The Hewlett-Packard Development Company
 * All rights reserved.
 *
 * The license below extends only to copyright in the software and shall
 * not be construed as granting a license to any other intellectual
 * property including but not limited to intellectual property relating
 * to a hardware implementation of the functionality of the software
 * licensed hereunder.  You may use the software subject to the license
 * terms below provided that you ensure that this notice is replicated
 * unmodified and in its entirety in all distributions of the software,
 * modified or unmodified, in source code or in binary form.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "arch/riscv/pagetable_walker.hh"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <numeric>

#include "arch/riscv/data_ptw.hh"
#include "arch/riscv/faults.hh"
#include "arch/riscv/page_size.hh"
#include "arch/riscv/pagetable.hh"
#include "arch/riscv/tlb.hh"
#include "base/bitfield.hh"
#include "base/logging.hh"
#include "base/trace.hh"
#include "base/trie.hh"
#include "base/types.hh"
#include "cpu/base.hh"
#include "cpu/thread_context.hh"
#include "debug/PageTableWalker.hh"
#include "debug/PageTableWalker2.hh"
#include "debug/PageTableWalker3.hh"
#include "debug/PageTableWalkerTwoStage.hh"
#include "mem/packet_access.hh"
#include "mem/request.hh"

namespace gem5
{

namespace RiscvISA {

Walker::WalkerStats::WalkerStats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(ptwMemCount, statistics::units::Count::get(),
               "Number of PTW memory requests sent"),
      ADD_STAT(ptwMemCycle, statistics::units::Cycle::get(),
               "Cycles with at least one PTW memory request in flight"),
      ADD_STAT(ptwAvgMemLatency,
               statistics::units::Rate<
                   statistics::units::Cycle,
                   statistics::units::Count>::get(),
               "Average PTW memory latency",
               ptwMemCycle / ptwMemCount),
      ADD_STAT(prefetchPtwQueued, statistics::units::Count::get(),
               "Data prefetch miss-queue enqueues, including retries"),
      ADD_STAT(prefetchPtwLevelBlocked, statistics::units::Count::get(),
               "Data prefetch walk-level reservation attempts blocked"),
      ADD_STAT(ptwLevelPeak, statistics::units::Count::get(),
               "Peak active reservations at each PTW level")
{
    ptwLevelPeak.init(4);
}

Walker::DataServiceStats::DataServiceStats(statistics::Group *parent)
    : statistics::Group(parent, "rtlService"),
      ADD_STAT(externalRequests, statistics::units::Count::get(),
               "External data-source L2 queries accepted"),
      ADD_STAT(cacheQueries, statistics::units::Count::get(),
               "Page-cache queries including MQ retries"),
      ADD_STAT(cacheHits, statistics::units::Count::get(),
               "Leaf cache responses"),
      ADD_STAT(cacheMisses, statistics::units::Count::get(),
               "Non-leaf or missing cache responses"),
      ADD_STAT(cacheFaults, statistics::units::Count::get(),
               "Fault replies entering the cache response pipeline"),
      ADD_STAT(mqEnqueued, statistics::units::Count::get(),
               "Physical miss-queue admissions"),
      ADD_STAT(mqQueries, statistics::units::Count::get(),
               "Miss-queue cache-query grants"),
      ADD_STAT(lowerQueries, statistics::units::Count::get(),
               "Upper PTW handoffs through the page-cache query port"),
      ADD_STAT(lowerBlockedCycles, statistics::units::Cycle::get(),
               "Upper PTW handoff waiting for the page-cache query port"),
      ADD_STAT(internalDropped, statistics::units::Count::get(),
               "Internal PTE misses without an available LL destination"),
      ADD_STAT(slotAllocations, statistics::units::Count::get(),
               "Indexed LL allocations by slot"),
      ADD_STAT(sourceReads, statistics::units::Count::get(),
               "Physical reads by memory source ID, with upper PTW ID six"),
      ADD_STAT(memoryArbBlockedCycles, statistics::units::Cycle::get(),
               "Ready walk reads not selected by the shared memory port"),
      ADD_STAT(sourceMaskedCycles, statistics::units::Cycle::get(),
               "Ready walk reads masked by a pending source-ID response"),
      ADD_STAT(responseHolds, statistics::units::Count::get(),
               "Walk reservations transferred to pending raw responses"),
      ADD_STAT(responseHoldCycles, statistics::units::Cycle::get(),
               "Sum of walk reservations awaiting raw-response selection"),
      ADD_STAT(maxHeldResponses, statistics::units::Count::get(),
               "Peak walk reservations held by pending raw responses"),
      ADD_STAT(mqBlockedCycles, statistics::units::Cycle::get(),
               "MQ head waiting for its target walk resource"),
      ADD_STAT(arbBlockedCycles, statistics::units::Cycle::get(),
               "External data valid without a downstream query grant"),
      ADD_STAT(pipelineBlockedCycles, statistics::units::Cycle::get(),
               "External data valid while the query pipeline is full"),
      ADD_STAT(refillBlockedCycles, statistics::units::Cycle::get(),
               "External data valid during a single-port refill"),
      ADD_STAT(fullCycles, statistics::units::Cycle::get(),
               "Cycles at the 40-request external outstanding limit"),
      ADD_STAT(outstandingCycles, statistics::units::Cycle::get(),
               "Sum of external requests awaiting a raw response"),
      ADD_STAT(refills, statistics::units::Count::get(),
               "Serialized L2 refill writes"),
      ADD_STAT(staleQueries, statistics::units::Count::get(),
               "Canceled cache or miss-queue callbacks"),
      ADD_STAT(maxQueue, statistics::units::Count::get(),
               "Peak physical miss-queue occupancy"),
      ADD_STAT(maxPipeline, statistics::units::Count::get(),
               "Peak cache-query pipeline occupancy"),
      ADD_STAT(upperPeak, statistics::units::Count::get(),
               "Peak combined upper-level PTW occupancy"),
      ADD_STAT(llPeak, statistics::units::Count::get(),
               "Peak last-level PTW occupancy")
{
    slotAllocations.init(6);
    sourceReads.init(7);
}

void
Walker::attachDataService(DataPTW &service)
{
    fatal_if(dataService || !enablePtwLevelLimit || !limitPrefetchPtw ||
                 ptwLevelLimit[0] != 6 || ptwMissQueueSize != 40,
             "L2 PTW service requires six LLPTW slots and a 40-entry MQ");
    dataService = &service;
    dataServiceStats = std::make_unique<DataServiceStats>(this);
}

void
Walker::recordDataRequest()
{
    ++dataServiceStats->externalRequests;
}

void
Walker::recordDataServiceCycle(unsigned outstanding, bool valid,
                               bool refill_busy)
{
    auto &stats = *dataServiceStats;
    const unsigned upper = ptwLevelActive[1] + ptwLevelActive[2] +
        ptwLevelActive[3];
    assert(upper <= 1 && ptwLevelActive[0] <= 6);
    stats.upperPeak = std::max<double>(stats.upperPeak.value(), upper);
    stats.llPeak = std::max<double>(stats.llPeak.value(), ptwLevelActive[0]);
    const bool mq = !ptwMissQueue.empty() &&
        ptwMissQueue.front().serviceLevel >= 0;
    stats.mqBlockedCycles += mq && !dataReplayReady();
    stats.pipelineBlockedCycles += valid && !dataQuerySpace();
    stats.refillBlockedCycles += valid && refill_busy;
    stats.lowerBlockedCycles += dataHandoffReady() &&
        (refill_busy || !dataQuerySpace());
    stats.fullCycles += outstanding == 40;
    stats.outstandingCycles += outstanding;
    stats.responseHoldCycles += heldDataResponses;
    stats.arbBlockedCycles += valid &&
        (refill_busy || !dataQuerySpace() || dataHandoffReady() ||
         dataReplayReady() ||
         outstanding == 40);
}

bool
Walker::ownsDataService(BaseMMU::Translation *translation) const
{
    return dataService && dataService->owns(translation);
}

bool
Walker::internalDataService(BaseMMU::Translation *translation) const
{
    return dataService && dataService->internal(translation);
}

bool
Walker::dataLevelReady(int level) const
{
    if (indexedDataSlots()) {
        if (level == 0)
            return freeDataSlot() >= 0;
        if (upperReleasedAt == curTick())
            return false;
    }
    if (level == 0)
        return ptwLevelActive[0] < ptwLevelLimit[0];
    // Levels 1-3 share one upper PTW, rather than one walker per level.
    return ptwLevelActive[1] + ptwLevelActive[2] + ptwLevelActive[3] == 0;
}

bool
Walker::indexedDataSlots() const
{
    return dataService && dataService->modelsIndexedSlots();
}

int
Walker::freeDataSlot() const
{
    for (unsigned i = 0; i < llSlots.size(); ++i) {
        if (!llSlots[i] && llReleasedAt[i] != curTick())
            return i;
    }
    return -1;
}

void
Walker::releaseDataSlot(int slot)
{
    if (slot < 0)
        return;
    assert(indexedDataSlots() && slot < llSlots.size() && llSlots[slot]);
    llSlots[slot] = false;
    llReleasedAt[slot] = curTick();
}

void
Walker::flushDataSlots()
{
    assert(indexedDataSlots());
    // Logical entries flush immediately; pending physical source IDs remain
    // masked until their old memory responses arrive.
    for (auto *state : currStates) {
        if (state->dataServiceWalk)
            releasePtwLevel(state);
    }
}

void
Walker::issueDataMemory()
{
    assert(indexedDataSlots() && !memoryGrant);
    std::array<WalkerState *, 7> candidates{};
    for (auto *state : currStates) {
        if (!state->dataServiceWalk || !state->read || state->inflight ||
            state->waitingForPtwLevel || state->serviceSendReady > curTick())
            continue;
        const int id = state->reservedPtwLevel > 0 ? 6 : state->serviceSlot;
        assert(id >= 0 && id < candidates.size());
        if (memorySources[id] || memoryReleasedAt[id] == curTick()) {
            ++dataServiceStats->sourceMaskedCycles;
            continue;
        }
        candidates[id] = state;
    }
    // L2TLB mem_arb gives upper PTW priority over the LL round robin.
    memoryGrant = candidates[6];
    if (!memoryGrant) {
        for (unsigned offset = 1; offset <= 6; ++offset) {
            const unsigned id = (lastLlMemoryGrant + offset) % 6;
            if (candidates[id]) {
                memoryGrant = candidates[id];
                break;
            }
        }
    }
    for (const auto *candidate : candidates)
        dataServiceStats->memoryArbBlockedCycles +=
            candidate && candidate != memoryGrant;
    if (memoryGrant) {
        memoryGrant->retrying = false;
        memoryGrant->sendPackets();
    }
    memoryGrant = nullptr;
}

void
Walker::deferDataMiss(TLB &source, ThreadContext *tc,
    BaseMMU::Translation *translation, const RequestPtr &req,
    BaseMMU::Mode mode, Addr ppn, int level, bool from_l2, bool replay)
{
    assert(ownsDataService(translation) && dataQuerySpace());
    DataPtwQuery query{};
    query.kind = DataPtwQuery::Miss;
    query.ready = clockEdge(Cycles(3));
    query.request = MissQueueEntry{&source, tc, translation, req, mode};
    query.context = source.captureTranslationContext(tc, req, mode);
    query.ppn = ppn;
    query.level = level;
    query.fromL2 = from_l2;
    query.replay = replay;
    dataQueries.push_back(std::move(query));
    ++dataServiceStats->cacheQueries;
    dataServiceStats->maxPipeline = std::max<double>(
        dataServiceStats->maxPipeline.value(), dataQueries.size());
    dataService->wakeService();
}

void
Walker::deferDataFault(TLB &source, ThreadContext *tc,
    BaseMMU::Translation *translation, const RequestPtr &req,
    BaseMMU::Mode mode, const Fault &fault, bool replay)
{
    assert(ownsDataService(translation) && dataQuerySpace());
    DataPtwQuery query{};
    query.kind = DataPtwQuery::FaultReply;
    query.ready = clockEdge(Cycles(3));
    query.request = MissQueueEntry{&source, tc, translation, req, mode};
    query.context = source.captureTranslationContext(tc, req, mode);
    query.fault = fault;
    query.replay = replay;
    dataQueries.push_back(std::move(query));
    ++dataServiceStats->cacheQueries;
    dataServiceStats->maxPipeline = std::max<double>(
        dataServiceStats->maxPipeline.value(), dataQueries.size());
    dataService->wakeService();
}

void
Walker::enqueueDataReplay(const DataPtwQuery &query)
{
    assert(ptwMissQueue.size() < ptwMissQueueSize);
    auto entry = query.request;
    entry.serviceLevel = query.level;
    // Queue admission cannot supply a same-cycle dequeue credit.
    entry.serviceReady = clockEdge(Cycles(1));
    ptwMissQueue.push_back(std::move(entry));
    ++dataServiceStats->mqEnqueued;
    dataServiceStats->maxQueue = std::max<double>(
        dataServiceStats->maxQueue.value(), ptwMissQueue.size());
    if (query.request.req->isPrefetch())
        ++stats.prefetchPtwQueued;
}

void
Walker::advanceDataService()
{
    assert(dataService);
    for (auto it = ptwMissQueue.begin(); it != ptwMissQueue.end();) {
        if (it->serviceLevel >= 0 && it->translation->squashed()) {
            ++dataServiceStats->staleQueries;
            const auto entry = *it;
            it = ptwMissQueue.erase(it);
            entry.translation->finish(NoFault, entry.req, entry.tc,
                                       entry.mode);
        } else {
            ++it;
        }
    }
    for (auto it = currStates.begin(); it != currStates.end();) {
        auto *state = *it;
        if (state->dataServiceWalk && !state->inflight &&
            state->serviceEpoch != dataService->currentEpoch()) {
            it = currStates.erase(it);
            for (auto &r : state->requestors) {
                if (r.translation)
                    r.translation->finish(NoFault, r.req, r.tc, state->mode);
            }
            releasePtwLevel(state);
            delete state->read;
            for (auto *write : state->writes)
                delete write;
            delete state;
            continue;
        }
        if (!indexedDataSlots() && state->dataServiceWalk &&
            state->serviceSendReady <= curTick() &&
            state->read && state->inflight == 0 &&
            !state->waitingForPtwLevel)
            state->sendPackets();
        ++it;
    }
    if (indexedDataSlots())
        issueDataMemory();
    if (dataQueries.empty() || dataQueries.front().ready > curTick())
        return;
    const auto &front = dataQueries.front();
    const auto &request = front.request;
    const bool valid = request.source->translationContextValid(
        front.context, request.tc, request.req, request.mode) &&
        !request.translation->squashed();
    const bool internal = internalDataService(request.translation);
    const bool duplicate = internal && indexedDataSlots() &&
        (dataService->hasLlResponse(request.req->getVaddr() >> PageShift) ||
         std::any_of(currStates.begin(), currStates.end(),
            [&](const auto *state) {
                return state->dataServiceWalk && state->serviceSlot >= 0 &&
                    state->inflight &&
                    (state->mainReq->getVaddr() >> (PageShift + 3)) ==
                        (request.req->getVaddr() >> (PageShift + 3));
            }));
    const bool dropped = internal && front.kind == DataPtwQuery::Miss &&
        (front.bypassed || front.level != 0 || !dataLevelReady(0) || duplicate);
    const bool replay = !internal && front.kind == DataPtwQuery::Miss &&
        (front.bypassed || (!front.replay && front.level > 0) ||
         !dataLevelReady(front.level));
    if (valid && replay && ptwMissQueue.size() == ptwMissQueueSize)
        return;
    if (valid && front.kind != DataPtwQuery::Miss &&
        !dataService->cacheResponseReady(request.translation))
        return;
    auto query = std::move(dataQueries.front());
    dataQueries.pop_front();
    const auto &r = query.request;
    if (valid && !internal && !query.replay &&
        (query.kind == DataPtwQuery::Miss ||
         (query.leaf && query.leaf->isPre))) {
        dataService->observePteQuery(*r.source, r.req, r.tc, r.mode);
    }
    if (!valid) {
        ++dataServiceStats->staleQueries;
        r.translation->finish(NoFault, r.req, r.tc, r.mode);
    } else if (dropped) {
        ++dataServiceStats->cacheMisses;
        ++dataServiceStats->internalDropped;
        dataService->markCacheReply(r.translation);
        r.translation->finish(NoFault, r.req, r.tc, r.mode);
    } else if (replay) {
        ++dataServiceStats->cacheMisses;
        enqueueDataReplay(query);
    } else if (query.kind == DataPtwQuery::Miss) {
        ++dataServiceStats->cacheMisses;
        const auto fault = start(*r.source, query.ppn, r.tc, r.translation,
            r.req, r.mode, false, false, query.level, query.fromL2,
            query.context.satp.asid);
        if (fault != NoFault)
            r.translation->finish(fault, r.req, r.tc, r.mode);
    } else {
        // Permission failures still return through the leaf-cache port.
        ++dataServiceStats->cacheHits;
        if (query.kind == DataPtwQuery::FaultReply)
            ++dataServiceStats->cacheFaults;
        if (query.leaf) {
            r.source->captureFilteredRefill(r.translation, *query.leaf);
            r.req->setPaddr(r.source->getEntryPaddr(&*query.leaf,
                                                   r.req->getVaddr()));
        }
        dataService->markCacheReply(r.translation);
        r.translation->finish(query.fault, r.req, r.tc, r.mode);
    }
}

void
Walker::notifyDataFill(const TlbEntry &entry)
{
    ++dataServiceStats->refills;
    const unsigned shift = PageShift + entry.level * LEVEL_BITS + 3;
    for (auto &query : dataQueries) {
        if (query.kind == DataPtwQuery::Miss && entry.level <= query.level &&
            (query.request.req->getVaddr() >> shift) ==
                (entry.vaddr >> shift))
            query.bypassed = true;
    }
}

bool
Walker::dataReplayReady() const
{
    return !ptwMissQueue.empty() &&
        ptwMissQueue.front().serviceLevel >= 0 &&
        ptwMissQueue.front().serviceReady <= curTick() &&
        dataLevelReady(ptwMissQueue.front().serviceLevel);
}

void
Walker::issueDataReplay()
{
    assert(dataQuerySpace() && dataReplayReady());
    const auto entry = ptwMissQueue.front();
    ptwMissQueue.pop_front();
    ++dataServiceStats->mqQueries;
    entry.source->retryTimingPtwMiss(entry.tc, entry.translation, entry.req,
                                    entry.mode, true);
}

bool
Walker::dataHandoffReady() const
{
    return std::any_of(currStates.begin(), currStates.end(),
        [](const auto *state) {
            return state->dataServiceWalk &&
                state->serviceHandoffReady <= curTick();
        });
}

void
Walker::issueDataHandoff()
{
    assert(dataQuerySpace() && dataHandoffReady());
    const auto it = std::find_if(currStates.begin(), currStates.end(),
        [](const auto *state) {
            return state->dataServiceWalk &&
                state->serviceHandoffReady <= curTick();
        });
    auto *state = *it;
    assert(state->inflight == 0 && !state->read && state->writes.empty());
    assert(state->level == 0 && state->requestors.size() == 1);
    const auto request = state->requestors.front();
    TLB &source = *state->source;
    const auto mode = state->mode;
    currStates.erase(it);
    releasePtwLevel(state);
    delete state;
    ++dataServiceStats->lowerQueries;
    // A PTW handoff is a first cache query, unlike an MQ requery. It can hit
    // a concurrent leaf refill or rejoin the MQ if its snapshot is bypassed.
    source.retryTimingPtwMiss(request.tc, request.translation, request.req,
                               mode, false);
}

bool
Walker::dataServicePending() const
{
    return !dataQueries.empty() || !ptwMissQueue.empty() ||
        std::any_of(currStates.begin(), currStates.end(),
            [](const auto *state) { return state->dataServiceWalk; });
}

bool
Walker::ptwLevelAvailable(WalkerState *state, int level) const
{
    if (!enablePtwLevelLimit || !state->usePtwLevelLimit())
        return true;

    panic_if(level < 0 || level >= static_cast<int>(ptwLevelLimit.size()),
             "Invalid PTW level %d\n", level);
    panic_if(ptwLevelLimit[level] == 0,
             "PTW level %d limit must be positive when enabled\n", level);
    return state->reservedPtwLevel == level ||
        (state->dataServiceWalk ?
            (level > 0 && state->reservedPtwLevel > 0) ||
                dataLevelReady(level) :
            ptwLevelActive[level] < ptwLevelLimit[level]);
}

bool
Walker::reservePtwLevel(WalkerState *state, int level)
{
    if (!enablePtwLevelLimit || !state->usePtwLevelLimit())
        return true;

    panic_if(level < 0 || level >= static_cast<int>(ptwLevelLimit.size()),
             "Invalid PTW level %d\n", level);
    panic_if(ptwLevelLimit[level] == 0,
             "PTW level %d limit must be positive when enabled\n", level);

    if (state->reservedPtwLevel == level)
        return true;

    if (state->dataServiceWalk && indexedDataSlots() &&
        level > 0 && state->reservedPtwLevel > 0) {
        // Advancing within the upper FSM does not release its single slot.
        --ptwLevelActive[state->reservedPtwLevel];
        ++ptwLevelActive[level];
        state->reservedPtwLevel = level;
        return true;
    }

    releasePtwLevel(state);
    if (state->dataServiceWalk ? !dataLevelReady(level) :
        ptwLevelActive[level] >= ptwLevelLimit[level]) {
        if (state->mainReq && state->mainReq->isPrefetch())
            ++stats.prefetchPtwLevelBlocked;
        return false;
    }

    ptwLevelActive[level]++;
    stats.ptwLevelPeak[level] = std::max<double>(
        stats.ptwLevelPeak[level].value(), ptwLevelActive[level]);
    state->reservedPtwLevel = level;
    if (state->dataServiceWalk && indexedDataSlots() && level == 0) {
        const int slot = freeDataSlot();
        assert(slot >= 0 && state->serviceSlot == -1);
        llSlots[slot] = true;
        state->serviceSlot = slot;
        ++dataServiceStats->slotAllocations[slot];
    }
    return true;
}

void
Walker::releasePtwLevel(WalkerState *state)
{
    if (!enablePtwLevelLimit || state->reservedPtwLevel < 0)
        return;

    const int level = state->reservedPtwLevel;
    panic_if(level >= static_cast<int>(ptwLevelActive.size()),
             "Invalid reserved PTW level %d\n", level);
    panic_if(ptwLevelActive[level] == 0,
             "PTW level %d active counter underflow\n", level);
    ptwLevelActive[level]--;
    if (state->dataServiceWalk && indexedDataSlots()) {
        releaseDataSlot(state->serviceSlot);
        state->serviceSlot = -1;
        if (level > 0)
            upperReleasedAt = curTick();
    }
    state->reservedPtwLevel = -1;
}

bool
Walker::holdDataResponse(WalkerState *state)
{
    if (!state->dataServiceWalk || state->reservedPtwLevel < 0)
        return false;
    assert(state->requestors.size() == 1);
    // The legacy nextline tail can outlive the demand callback. Its lifetime
    // remains separate until the RTL internal PTE prefetch path replaces it.
    if (!dataService->holdWalkResponse(
            state->requestors.front().translation, state->reservedPtwLevel,
            state->serviceSlot))
        return false;
    state->reservedPtwLevel = -1;
    state->serviceSlot = -1;
    ++heldDataResponses;
    ++dataServiceStats->responseHolds;
    dataServiceStats->maxHeldResponses = std::max<double>(
        dataServiceStats->maxHeldResponses.value(), heldDataResponses);
    return true;
}

void
Walker::releaseDataResponse(int level, int slot)
{
    assert(dataService && level >= 0 && level < 4);
    assert(heldDataResponses && ptwLevelActive[level]);
    --heldDataResponses;
    --ptwLevelActive[level];
    if (indexedDataSlots()) {
        releaseDataSlot(slot);
        if (level > 0)
            upperReleasedAt = curTick();
    }
}

void
Walker::retryPtwLevelBlockedStates()
{
    if (!enablePtwLevelLimit)
        return;

    for (auto *walker_state : currStates) {
        if (walker_state->retryBlockedPtwLevel())
            break;
    }
}

bool
Walker::usePtwLevelLimitForStart(bool from_forward_pre_req,
                                 bool from_back_pre_req,
                                 bool is_prefetch) const
{
    return enablePtwLevelLimit && !from_forward_pre_req &&
           !from_back_pre_req && (!is_prefetch || limitPrefetchPtw);
}

bool
Walker::canStartPtwLevel(int level, bool from_forward_pre_req,
                         bool from_back_pre_req, bool is_prefetch)
{
    if (!usePtwLevelLimitForStart(from_forward_pre_req, from_back_pre_req,
                                  is_prefetch))
        return true;

    panic_if(level < 0 || level >= static_cast<int>(ptwLevelLimit.size()),
             "Invalid PTW level %d\n", level);
    panic_if(ptwLevelLimit[level] == 0,
             "PTW level %d limit must be positive when enabled\n", level);
    if (ptwLevelActive[level] < ptwLevelLimit[level])
        return true;

    if (is_prefetch)
        ++stats.prefetchPtwLevelBlocked;
    return false;
}

bool
Walker::ptwMissQueueHintMatch(const MissQueueEntry &entry,
                              const TlbEntry &refill_entry,
                              uint8_t translateMode) const
{
    if (!entry.tc || !entry.req)
        return false;
    return entry.source->refillHintMaySatisfy(entry.req, entry.tc, entry.mode,
                                     refill_entry, translateMode);
}

void
Walker::notifyTlbRefillHint(const TLB &source, const TlbEntry &entry, uint8_t translateMode)
{
    if (dataService) {
        dataService->wakeService();
        return;
    }
    if (translateMode != direct && translateMode != allstage)
        return;
    if (translateMode == allstage && !entry.pte.r && !entry.pte.x)
        return;

    if (!enablePtwLevelLimit || retryingPtwMissQueue ||
        processingPtwMissQueueHint || ptwMissQueue.empty())
        return;

    if (translateMode == allstage) {
        MissQueueEntry mq_entry = ptwMissQueue.front();
        if (mq_entry.source != &source ||
            !ptwMissQueueHintMatch(mq_entry, entry, translateMode))
            return;

        ptwMissQueue.pop_front();

        processingPtwMissQueueHint = true;
        mq_entry.source->retryTimingPtwMiss(mq_entry.tc, mq_entry.translation,
                                mq_entry.req, mq_entry.mode, true);
        processingPtwMissQueueHint = false;
        return;
    }

    std::deque<MissQueueEntry> remaining;
    std::deque<MissQueueEntry> matched;
    processingPtwMissQueueHint = true;

    while (!ptwMissQueue.empty()) {
        MissQueueEntry mq_entry = ptwMissQueue.front();
        ptwMissQueue.pop_front();
        if (mq_entry.source == &source &&
            ptwMissQueueHintMatch(mq_entry, entry, translateMode)) {
            matched.push_back(mq_entry);
        } else {
            remaining.push_back(mq_entry);
        }
    }

    ptwMissQueue.swap(remaining);

    while (!matched.empty()) {
        MissQueueEntry mq_entry = matched.front();
        matched.pop_front();
        mq_entry.source->retryTimingPtwMiss(mq_entry.tc, mq_entry.translation,
                                mq_entry.req, mq_entry.mode, true);
    }

    processingPtwMissQueueHint = false;
}

bool
Walker::enqueuePtwMiss(TLB &source, ThreadContext *tc, BaseMMU::Translation *translation,
                       const RequestPtr &req, BaseMMU::Mode mode, bool front)
{
    if (!enablePtwLevelLimit)
        return false;

    if (req->isPrefetch())
        ++stats.prefetchPtwQueued;
    MissQueueEntry entry;
    entry.source = &source;
    entry.tc = tc;
    entry.translation = translation;
    entry.req = req;
    entry.mode = mode;

    if (!front && ptwMissQueue.size() >= ptwMissQueueSize) {
        ptwMissQueueWaiters.push_back(entry);
        DPRINTF(PageTableWalker,
                "PTW MissQueue full, hold vaddr %#lx waiter size %u\n",
                req->getVaddr(), ptwMissQueueWaiters.size());
        return true;
    }

    if (front) {
        ptwMissQueue.push_front(entry);
        ptwMissQueueHeadRequeued = true;
    } else {
        ptwMissQueue.push_back(entry);
    }
    DPRINTF(PageTableWalker,
            "Enqueue PTW miss vaddr %#lx queue size %u\n",
            req->getVaddr(), ptwMissQueue.size());
    return true;
}

void
Walker::retryPtwMissQueue()
{
    if (dataService && !ptwMissQueue.empty() &&
        ptwMissQueue.front().serviceLevel >= 0) {
        dataService->wakeService();
        return;
    }
    if (!enablePtwLevelLimit || retryingPtwMissQueue)
        return;

    while (!ptwMissQueueWaiters.empty() &&
           ptwMissQueue.size() < ptwMissQueueSize) {
        ptwMissQueue.push_back(ptwMissQueueWaiters.front());
        ptwMissQueueWaiters.pop_front();
    }
    if (ptwMissQueue.empty())
        return;

    retryingPtwMissQueue = true;
    while (!ptwMissQueue.empty()) {
        if (dataService && ptwMissQueue.front().serviceLevel >= 0) {
            dataService->wakeService();
            break;
        }
        const size_t size_before = ptwMissQueue.size();
        ptwMissQueueHeadRequeued = false;
        MissQueueEntry entry = ptwMissQueue.front();
        ptwMissQueue.pop_front();
        DPRINTF(PageTableWalker,
                "Dequeue PTW miss vaddr %#lx queue size %u\n",
                entry.req->getVaddr(), ptwMissQueue.size());
        entry.source->retryTimingPtwMiss(entry.tc, entry.translation, entry.req, entry.mode);
        if (ptwMissQueueHeadRequeued ||
            ptwMissQueue.size() >= size_before)
            break;
        while (!ptwMissQueueWaiters.empty() &&
               ptwMissQueue.size() < ptwMissQueueSize) {
            ptwMissQueue.push_back(ptwMissQueueWaiters.front());
            ptwMissQueueWaiters.pop_front();
        }
    }
    retryingPtwMissQueue = false;
}

void
Walker::updatePtwMemCycleStats()
{
    const Tick now = curTick();
    if (outstandingPtwMemReqs != 0 && now > lastPtwMemCycleTick) {
        stats.ptwMemCycle += ticksToCycles(now - lastPtwMemCycleTick);
    }
    lastPtwMemCycleTick = now;
}

void
Walker::preDumpStats()
{
    ClockedObject::preDumpStats();
    updatePtwMemCycleStats();
}

void
Walker::resetStats()
{
    ClockedObject::resetStats();
    lastPtwMemCycleTick = curTick();
}

std::pair<bool, Fault>
Walker::tryCoalesce(TLB &source, ThreadContext *_tc, BaseMMU::Translation *translation,
                    const RequestPtr &req, BaseMMU::Mode mode, bool from_l2tlb,
                    Addr asid, bool from_forward_pre_req, bool from_back_pre_req)
{
    assert(currStates.size());
    for (auto it: currStates) {
        auto &ws = *it;
        if (ws.source != &source)
            continue;
        auto [coalesced, fault] =
            ws.tryCoalesce(_tc, translation, req, mode, from_l2tlb, asid, from_forward_pre_req, from_back_pre_req);
        if (coalesced) {
            return std::make_pair(true, fault);
        }
    }
    DPRINTF(PageTableWalker, "Coalescing failed on Addr %#lx (pc=%#lx)\n",
            req->getVaddr(), req->getPC());
    return std::make_pair(false, NoFault);
}

Fault
Walker::start(TLB &source, Addr ppn, ThreadContext *_tc, BaseMMU::Translation *_translation,
              const RequestPtr &_req, BaseMMU::Mode _mode, bool from_forward_pre_req,
              bool from_back_pre_req, int f_level, bool from_l2tlb,
              Addr asid)
{
    // TODO: in timing mode, instead of blocking when there are other
    // outstanding requests, see if this request can be coalesced with
    // another one (i.e. either coalesce or start walk)
    DPRINTF(PageTableWalker, "Starting page table walk for %#lx\n",
            _req->getVaddr());
    DPRINTF(PageTableWalker, "from_pre_req %d f_level %d from_l2tlb %d\n", from_forward_pre_req, f_level, from_l2tlb);

    if (autoOpenNextLine) {
        auto regulate = source.autoOpenNextline();
        if (!regulate)
            autoOpenNextLine = false;
    }
    // LLPTW requests occupy separate slots even when their memory reads merge.
    if (currStates.size() && !ownsDataService(_translation)) {
        auto [coalesced, fault] =
            tryCoalesce(source, _tc, _translation, _req, _mode, from_l2tlb,
                         asid, from_forward_pre_req, from_back_pre_req);
        if (!coalesced) {
            // create state
            WalkerState *newState = new WalkerState(this, _translation, _req);
            newState->initState(source, _tc, _req, _mode, sys->isTimingMode(),
                                from_forward_pre_req, from_back_pre_req);
            newState->dataServiceWalk = ownsDataService(_translation);
            if (newState->dataServiceWalk) {
                newState->serviceSendReady = clockEdge(Cycles(2));
                newState->serviceEpoch = dataService->currentEpoch();
            }
            assert(newState->isTiming());
            // TODO: add to requestors
            DPRINTF(PageTableWalker,
                    "Walks in progress: %d, push req pc: %#lx, addr: %#lx "
                    "into currStates\n",
                    currStates.size(), _req->getPC(), _req->getVaddr());
            currStates.push_back(newState);
            Fault fault = newState->startWalk(ppn, f_level, from_l2tlb, openNextLine, autoOpenNextLine,
                                              from_forward_pre_req, from_back_pre_req);
            if (!newState->isTiming()) {
                assert(0);
            }
            return fault;
        } else {
            DPRINTF(PageTableWalker,
                    "Walks in progress: %d. Coalesce req pc: %#lx, addr: %#lx "
                    "into currStates\n",
                    currStates.size(), _req->getPC(), _req->getVaddr());
            return fault;
        }
    } else {
        WalkerState *newState = new WalkerState(this, _translation, _req);
        newState->initState(source, _tc, _req, _mode, sys->isTimingMode(), from_forward_pre_req, from_back_pre_req);
        newState->dataServiceWalk = ownsDataService(_translation);
        if (newState->dataServiceWalk) {
            newState->serviceSendReady = clockEdge(Cycles(2));
            newState->serviceEpoch = dataService->currentEpoch();
        }
        currStates.push_back(newState);
        Fault fault = newState->startWalk(ppn, f_level, from_l2tlb, openNextLine, autoOpenNextLine,
                                          from_forward_pre_req, from_back_pre_req);
        if (!newState->isTiming()) {
            currStates.pop_front();
            delete newState;
        }
        return fault;
    }
}

void
Walker::doL2TLBHitSchedule(TLB &source, const RequestPtr &req, ThreadContext *tc, BaseMMU::Translation *translation,
                           BaseMMU::Mode mode, Addr paddr, const TlbEntry &entry,
                           uint8_t translateMode, const TLB::TranslationContext &context,
                           int delaytick, bool replay)
{
    DPRINTF(PageTableWalker2, "schedule %d\n", curCycle());
    L2TlbState l2state;
    l2state.source = &source;
    const Tick ready = curTick() + cyclesToTicks(Cycles(delaytick));
    l2state.readyTick = ready;
    l2state.req = req;
    l2state.tc = tc;
    l2state.translation = translation;
    l2state.mode = mode;
    l2state.paddr = paddr;
    l2state.entry = entry;
    l2state.entry.translateMode = translateMode;
    l2state.sectorRefill = source.snapshotL2SectorRefill(
        req->getVaddr(), entry, translateMode, l2state.entry);
    l2state.context = context;
    if (ownsDataService(translation)) {
        assert(dataQuerySpace());
        DataPtwQuery query{};
        query.kind = DataPtwQuery::Hit;
        query.ready = ready;
        query.request = MissQueueEntry{&source, tc, translation, req, mode};
        query.context = context;
        query.replay = replay;
        query.leaf = l2state.entry;
        dataQueries.push_back(std::move(query));
        ++dataServiceStats->cacheQueries;
        dataServiceStats->maxPipeline = std::max<double>(
            dataServiceStats->maxPipeline.value(), dataQueries.size());
        dataService->wakeService();
        return;
    }
    // Ordered by readiness, FIFO among requests due on the same tick.
    auto pos = std::find_if(L2TLBrequestors.begin(), L2TLBrequestors.end(),
        [&](const L2TlbState &pending) {
            return pending.readyTick > l2state.readyTick;
        });
    L2TLBrequestors.insert(pos, std::move(l2state));
    const Tick next = L2TLBrequestors.front().readyTick;
    if (!doL2TLBHitEvent.scheduled()) {
        schedule(doL2TLBHitEvent, next);
    } else if (next < doL2TLBHitEvent.when()) {
        reschedule(doL2TLBHitEvent, next);
    }
    DPRINTF(PageTableWalker2, "L2 hit queued for %s vaddr %#x ready %llu\n",
            source.name(), req->getVaddr(), ready);
}

Fault
Walker::startFunctional(TLB &source, RequestPtr req, ThreadContext * _tc, Addr &addr, unsigned &logBytes,
              BaseMMU::Mode _mode)
{
    funcState.initState(source, _tc, req, _mode);
    return funcState.startFunctional(addr, logBytes, openNextLine,
                                     autoOpenNextLine, false, false);
}

bool
Walker::WalkerPort::recvTimingResp(PacketPtr pkt)
{
    return walker->recvTimingResp(pkt);
}

bool
Walker::recvTimingResp(PacketPtr pkt)
{
    WalkerSenderState * senderState =
        dynamic_cast<WalkerSenderState *>(pkt->popSenderState());
    DPRINTF(PageTableWalker,
            "Received timing response for sender state: %#lx\n", senderState);
    if (pkt->isRead()) {
        updatePtwMemCycleStats();
        assert(outstandingPtwMemReqs > 0);
        outstandingPtwMemReqs--;
        if (senderState->serviceMemoryId >= 0) {
            assert(memorySources[senderState->serviceMemoryId]);
            memorySources[senderState->serviceMemoryId] = false;
            memoryReleasedAt[senderState->serviceMemoryId] = curTick();
        }
    }

    std::vector<PacketPtr> waiterResponses;
    waiterResponses.reserve(senderState->coalescedReads.size());
    for (const auto &waiter : senderState->coalescedReads) {
        PacketPtr waiterPkt = waiter.second;
        waiterPkt->makeResponse();
        if (pkt->isError()) {
            waiterPkt->copyError(pkt);
        } else {
            assert(waiterPkt->getSize() == pkt->getSize());
            std::memcpy(waiterPkt->getPtr<uint8_t>(), pkt->getPtr<uint8_t>(),
                        pkt->getSize());
        }
        waiterPkt->headerDelay = pkt->headerDelay;
        waiterPkt->payloadDelay = pkt->payloadDelay;
        waiterResponses.push_back(waiterPkt);
    }
    l0ReadGroups.remove(senderState);

    auto finishState = [this](WalkerState *senderWalk, PacketPtr response) {
        bool walkComplete = senderWalk->recvPacket(response);
        if (!walkComplete)
            return;
        std::list<WalkerState::RequestorState> staleRequestors;
        const bool stale = senderWalk->resultStale;
        const auto retryMode = senderWalk->mode;
        TLB *const source = senderWalk->source;
        // The demand already completed if only the nextline read remains.
        if (stale && !senderWalk->nextline)
            staleRequestors.splice(staleRequestors.end(), senderWalk->requestors);
        for (auto iter = currStates.begin(); iter != currStates.end(); ++iter) {
            if (*iter == senderWalk) {
                DPRINTF(PageTableWalker,
                        "Walk complete for %#lx (pc=%#lx), erase it\n",
                        senderWalk->mainReq->getVaddr(),
                        senderWalk->mainReq->getPC());
                currStates.erase(iter);
                break;
            }
        }
        releasePtwLevel(senderWalk);
        delete senderWalk;
        for (auto &requestor : staleRequestors) {
            if (!requestor.fromForwardPreReq && !requestor.fromBackPreReq) {
                if (requestor.translation &&
                    requestor.translation->squashed()) {
                    requestor.translation->finish(
                        NoFault, requestor.req, requestor.tc, retryMode);
                    continue;
                }
                source->retryTimingPtwMiss(requestor.tc, requestor.translation,
                                           requestor.req, retryMode, true);
            }
        }
    };

    finishState(senderState->senderWalk, pkt);
    for (size_t i = 0; i < senderState->coalescedReads.size(); ++i)
        finishState(senderState->coalescedReads[i].first, waiterResponses[i]);
    delete senderState;
    retryPtwLevelBlockedStates();
    retryPtwMissQueue();
    return true;
}

void
Walker::WalkerPort::recvReqRetry()
{
    walker->recvReqRetry();
}

void
Walker::recvReqRetry()
{
    DPRINTF(PageTableWalker, "PTE port retry notification\n");
    portBlocked = false;
    for (auto *state : currStates) {
        if (portBlocked)
            break;
        if (state->isRetrying())
            state->retry();
    }
}

bool Walker::sendTiming(WalkerState* sendingState, PacketPtr pkt)
{
    const bool l0Read = pkt->isRead() && pkt->getSize() == 64 &&
        (pkt->getAddr() & 63) == 0 &&
        sendingState->currentPtwResourceLevel() == 0;

    if (l0Read) {
        for (auto *group : l0ReadGroups) {
            WalkerState *leader = group->senderWalk;
            const bool sameContext =
                group->readAddr == pkt->getAddr() &&
                group->readSize == pkt->getSize() &&
                leader->walkContext == sendingState->walkContext &&
                leader->translateMode == sendingState->translateMode &&
                leader->inGstage == sendingState->inGstage &&
                leader->isVsatp0Mode == sendingState->isVsatp0Mode;
            if (sameContext && leader != sendingState) {
                group->coalescedReads.emplace_back(sendingState, pkt);
                return true;
            }
        }
    }

    if (portBlocked)
        return false;

    WalkerSenderState* walker_state = new WalkerSenderState(sendingState);
    if (sendingState->dataServiceWalk && indexedDataSlots()) {
        assert(sendingState == memoryGrant);
        const int id = sendingState->reservedPtwLevel > 0 ?
            6 : sendingState->serviceSlot;
        assert(id >= 0 && !memorySources[id]);
        walker_state->serviceMemoryId = id;
    }
    if (l0Read) {
        walker_state->readAddr = pkt->getAddr();
        walker_state->readSize = pkt->getSize();
    }
    DPRINTF(PageTableWalker, "Sending packet %#x with sender state: %lx\n",
            pkt->getAddr(), walker_state);
    pkt->pushSenderState(walker_state);
    if (port.sendTimingReq(pkt)) {
        if (pkt->isRead()) {
            updatePtwMemCycleStats();
            outstandingPtwMemReqs++;
            stats.ptwMemCount++;
            if (walker_state->serviceMemoryId >= 0) {
                const int id = walker_state->serviceMemoryId;
                memorySources[id] = true;
                ++dataServiceStats->sourceReads[id];
                if (id < 6)
                    lastLlMemoryGrant = id;
            }
        }
        if (l0Read)
            l0ReadGroups.push_back(walker_state);
        return true;
    }
    pkt->popSenderState();
    delete walker_state;
    portBlocked = true;
    DPRINTF(PageTableWalker, "PTE port rejected packet %#x\n", pkt->getAddr());
    return false;
}

Port &
Walker::getPort(const std::string &if_name, PortID idx)
{
    if (if_name == "port")
        return port;
    else
        return ClockedObject::getPort(if_name, idx);
}

void
Walker::WalkerState::initState(TLB &origin, ThreadContext *_tc, const RequestPtr &_req,
                                BaseMMU::Mode _mode, bool _isTiming,
                                bool _from_forward_pre_req, bool _from_back_pre_req)
{
    assert(functional || _req != nullptr);
    source = &origin;
    if (_req)
        walkContext = source->captureTranslationContext(_tc, _req, _mode);
    if (_req && _req->get_two_stage_state()) {
        assert(state == Ready);
        started = false;
        assert(functional || requestors.back().tc == nullptr);
        requestors.back().tc = _tc;
        requestors.back().fromForwardPreReq = false;
        requestors.back().fromBackPreReq = false;
        if (functional) {
            mainReq = _req;
            mainFault = NoFault;
            requestors.back().req = _req;
        }
        mode = _mode;
        timing = _isTiming;
        status = _tc->readMiscReg(MISCREG_STATUS);
        vsstatus = _tc->readMiscReg(MISCREG_VSSTATUS);
        pmode = (PrivilegeMode)(RegVal)_req->get_twoStageTranslateMode();
        satp = 0;
        vsatp = _tc->readMiscReg(MISCREG_VSATP);
        fromPre = false;
        fromBackPre = false;
        translateMode = twoStageMode;
        hgatp = _tc->readMiscReg(MISCREG_HGATP);
        isHInst = _req->get_h_inst();
        isVsatp0Mode = _req->get_vsatp_0_mode();
        virt = _req->get_virt();
        GstageFault = false;
        tlbHit = false;
        DPRINTF(PageTableWalker, "WalkerState::initState for req %#x (vaddr %#x):\n", _req, _req->getVaddr());
        DPRINTFR(PageTableWalker, "\tvsatp %#x(mode: %d, asid: %#x, ppn:%#x)\n",
                 vsatp, vsatp >> 60, (vsatp >> 44) & 0xffff, vsatp & 0xfffffffffff);
        DPRINTFR(PageTableWalker, "\thgatp %#x(mode: %d, vmid: %#x, ppn:%#x)\n",
                 hgatp, hgatp >> 60, (hgatp >> 44) & 0xffff, hgatp & 0xfffffffffff);
    } else {    // 1-stage state
        assert(state == Ready);
        started = false;
        assert(functional || requestors.back().tc == nullptr);
        requestors.back().tc = _tc;
        requestors.back().fromForwardPreReq = _from_forward_pre_req;
        requestors.back().fromBackPreReq = _from_back_pre_req;
        if (functional) {
            mainReq = _req;
            mainFault = NoFault;
            requestors.back().req = _req;
        }
        mode = _mode;
        timing = _isTiming;
        // fetch these now in case they change during the walk
        status = _tc->readMiscReg(MISCREG_STATUS);
        vsstatus = _tc->readMiscReg(MISCREG_VSSTATUS);
        pmode = source->getMemPriv(_tc, mode);
        satp = _tc->readMiscReg(MISCREG_SATP);
        vsatp = 0;
        assert(satp.mode == AddrXlateMode::SV39 || satp.mode == AddrXlateMode::SV48);
        mainReq->setLevel(PTW_TOP_LEVEL(satp.mode));
        fromPre = _from_forward_pre_req;
        fromBackPre = _from_back_pre_req;
        translateMode = defaultmode;
        hgatp = _tc->readMiscReg(MISCREG_HGATP);
        isHInst = false;
        isVsatp0Mode = false;
        GstageFault = false;
        tlbHit = false;
        assert(functional || !_req->get_h_inst());
    }
}


std::pair<bool, Fault>
Walker::WalkerState::tryCoalesce(ThreadContext *_tc, BaseMMU::Translation *translation, const RequestPtr &req,
                                 BaseMMU::Mode _mode, bool from_l2tlb, Addr asid, bool from_forward_pre_req,
                                 bool from_back_pre_req)
{
    if (finishing || resultStale || requestors.empty() || mode != _mode ||
        !source->translationContextValid(walkContext, _tc, req, _mode)) {
        return std::make_pair(false, NoFault);
    }
    const bool isExistingTwoStage = (translateMode == twoStageMode); // same with "mainReq->get_two_stage_state()"
    const bool isIncomingTwoStage = req->get_two_stage_state();

    if (isExistingTwoStage != isIncomingTwoStage) {
        return std::make_pair(false, NoFault);
    }

    const bool two_stage_resume_match =
        !isExistingTwoStage ||
        ((mainReq->get_h_gstage() == req->get_h_gstage()) &&
         (mainReq->get_finish_gva() == req->get_finish_gva()));

    if (!two_stage_resume_match) {
        return std::make_pair(false, NoFault);
    }

    bool priv_match;
    if (isExistingTwoStage) {
        SATP _vsatp = _tc->readMiscReg(MISCREG_VSATP);
        HGATP _hgatp = _tc->readMiscReg(MISCREG_HGATP);

        priv_match = mode == _mode && vsatp == _vsatp && hgatp == _hgatp &&
                    pmode == static_cast<PrivilegeMode>(
                              req->get_twoStageTranslateMode()) &&
                    status == _tc->readMiscReg(MISCREG_STATUS) &&
                    vsstatus == _tc->readMiscReg(MISCREG_VSSTATUS) &&
                    isHInst == req->get_h_inst();
    } else {
        SATP _satp = _tc->readMiscReg(MISCREG_SATP);

        priv_match = mode == _mode && satp == _satp &&
                    pmode == source->getMemPriv(_tc, _mode) &&
                    status == _tc->readMiscReg(MISCREG_STATUS);
        if (from_l2tlb) {
            priv_match = priv_match && satp.asid == asid;
        }
    }

    bool addr_match;
    Addr addr_match_num;
    Addr pre_match_num;
    bool model_match;
    model_match = (mainReq->get_two_stage_state() == req->get_two_stage_state()) &&
                  (mainReq->get_virt() == req->get_virt()) &&
                  (mainReq->get_twoStageTranslateMode() == req->get_twoStageTranslateMode()) &&
                  (mainReq->get_vsatp_0_mode() == req->get_vsatp_0_mode());
    if (fromPre) {
        addr_match_num = mainReq->getForwardPreVaddr();
    } else if (fromBackPre) {
        addr_match_num = mainReq->getBackPreVaddr();
    } else {
        addr_match_num = mainReq->getVaddr();
    }


    if (from_back_pre_req) {
        pre_match_num = req->getBackPreVaddr();
    } else if (from_forward_pre_req) {
        pre_match_num = req->getForwardPreVaddr();
    } else {
        pre_match_num = req->getVaddr();
    }
    addr_match = ((pre_match_num >> PageShift) << PageShift) ==
                 ((addr_match_num >> PageShift) << PageShift);


    DPRINTF(PageTableWalker, "try to coalesce: priv_match %d addr_match %d finishDefaultTranslate %d model_match %d\n",
            priv_match, addr_match, finishDefaultTranslate, model_match);
    if (priv_match && addr_match && (!finishDefaultTranslate) && model_match) {
        // coalesce
        if (from_forward_pre_req || from_back_pre_req) {
            DPRINTF(PageTableWalker, "from_forward_pre_req be coalesced\n");
            return std::make_pair(true, NoFault);

        } else {
            if ((fromPre || fromBackPre) && (!from_forward_pre_req) && (!from_back_pre_req)) {
                DPRINTF(PageTableWalker, "from_forward_pre_req be coalesced\n");
                preHitInPtw = true;
            }
            DPRINTF(PageTableWalker, "Coalescing walk for %#lx(pc=%#lx) into %#lx(pc=%#lx)\n", req->getVaddr(),
                    req->getPC(), mainReq->getVaddr(), mainReq->getPC());
            // add to list of requestors
            requestors.emplace_back(_tc, req, translation);
            requestors.back().fromForwardPreReq = from_forward_pre_req;
            requestors.back().fromBackPreReq = from_back_pre_req;
            auto &r = requestors.back();
            Fault new_fault = NoFault;
            if (mainFault != NoFault) {
                // recreate fault for this txn, we don't have pmp yet
                // TODO: also consider pmp's addr fault
                new_fault = pageFaultOnRequestor(r, false);
            }
            if (requestors.size() == 1) {  // previous requestors are squashed
                DPRINTF(PageTableWalker,
                        "Replace %#lx(pc=%#lx) with %#lx(pc=%#lx) bc main is "
                        "squashed",
                        mainReq->getVaddr(), mainReq->getPC(),
                        r.req->getVaddr(), r.req->getPC());
                mainFault = new_fault;
                mainReq = r.req;
                panic("wrong in ptw Coalesce\n");
            }
            return std::make_pair(true, new_fault);
        }
    }
    return std::make_pair(false, NoFault);
}

void
Walker::dol2TLBHit()
{
    DPRINTF(PageTableWalker2, "dol2tlbhit %d\n", curCycle());
    auto firstFuture = std::find_if(L2TLBrequestors.begin(),
        L2TLBrequestors.end(), [](const L2TlbState &pending) {
            return pending.readyTick > curTick();
        });
    std::list<L2TlbState> due;
    due.splice(due.end(), L2TLBrequestors, L2TLBrequestors.begin(), firstFuture);
    if (!L2TLBrequestors.empty())
        schedule(doL2TLBHitEvent, L2TLBrequestors.front().readyTick);

    for (auto &dol2TLBHitrequestors : due) {
        TLB *const tlb = dol2TLBHitrequestors.source;
        assert(dol2TLBHitrequestors.readyTick <= curTick());
        DPRINTF(PageTableWalker2, "L2 hit due for %s vaddr %#x ready %llu\n",
                tlb->name(), dol2TLBHitrequestors.req->getVaddr(),
                dol2TLBHitrequestors.readyTick);

        if (dol2TLBHitrequestors.translation &&
            !tlb->translationContextValid(dol2TLBHitrequestors.context,
                                          dol2TLBHitrequestors.tc,
                                          dol2TLBHitrequestors.req,
                                          dol2TLBHitrequestors.mode)) {
            if (dol2TLBHitrequestors.translation->squashed()) {
                dol2TLBHitrequestors.translation->finish(
                    NoFault, dol2TLBHitrequestors.req,
                    dol2TLBHitrequestors.tc, dol2TLBHitrequestors.mode);
                continue;
            }
            DPRINTF(PageTableWalker2,
                    "stale delayed L2 hit for vaddr %#lx, retranslate\n",
                    dol2TLBHitrequestors.req->getVaddr());
            DPRINTF(PageTableWalker2, "Retry stale L2 hit for %s vaddr %#x\n",
                    tlb->name(), dol2TLBHitrequestors.req->getVaddr());
            tlb->retryTimingPtwMiss(dol2TLBHitrequestors.tc,
                                    dol2TLBHitrequestors.translation,
                                    dol2TLBHitrequestors.req,
                                    dol2TLBHitrequestors.mode, true);
            continue;
        }

        Fault l2tlbFault;
        PrivilegeMode pmodel2 = tlb->getMemPriv(dol2TLBHitrequestors.tc,
                                                dol2TLBHitrequestors.mode);
        dol2TLBHitrequestors.req->setPaddr(dol2TLBHitrequestors.paddr);
        pma->check(dol2TLBHitrequestors.req);
        l2tlbFault =
            pmp->pmpCheck(dol2TLBHitrequestors.req, dol2TLBHitrequestors.mode,
                          pmodel2, dol2TLBHitrequestors.tc);//pmpcheck
        if (tlb->captureFilteredRefill(dol2TLBHitrequestors.translation,
                                       dol2TLBHitrequestors.entry)) {
            // This is the raw L2 response, not the L1 refill edge. The
            // Filter consumes the captured value after its response register.
            dol2TLBHitrequestors.translation->finish(
                l2tlbFault, dol2TLBHitrequestors.req,
                dol2TLBHitrequestors.tc, dol2TLBHitrequestors.mode);
            continue;
        }
        //assert(l2tlbFault == NoFault);
        if (l2tlbFault == NoFault && enableL1L2replace) {
            // Refill L1 from the value copy taken when the event was queued.
            if (dol2TLBHitrequestors.entry.translateMode == allstage) {
                tlb->insert(dol2TLBHitrequestors.entry.vaddr,
                            dol2TLBHitrequestors.entry, false, allstage);
            } else {
                TlbEntry l1_entry;
                if (dol2TLBHitrequestors.sectorRefill) {
                    tlb->insert(dol2TLBHitrequestors.entry.vaddr,
                                dol2TLBHitrequestors.entry, false, direct);
                    tlb->recordL1CompressedEntry(dol2TLBHitrequestors.entry);
                } else if (tlb->isL1DirectCompressionEnabled() &&
                    tlb->buildSingleL1CompressedEntry(dol2TLBHitrequestors.req->getVaddr(),
                                                      dol2TLBHitrequestors.entry, direct, l1_entry)) {
                    tlb->insert(l1_entry.vaddr, l1_entry, false, direct);
                    tlb->recordL1CompressedEntry(l1_entry);
                } else if (!tlb->isL1DirectCompressionEnabled()) {
                    tlb->insert(dol2TLBHitrequestors.entry.vaddr,
                                dol2TLBHitrequestors.entry, false, direct);
                }
            }
        }

        if (dol2TLBHitrequestors.translation) {
            if (l2tlbFault != NoFault)
                warn("pmp fault in l2tlb\n");
            dol2TLBHitrequestors.translation->finish(
                l2tlbFault, dol2TLBHitrequestors.req, dol2TLBHitrequestors.tc,
                dol2TLBHitrequestors.mode);
        }

        DPRINTF(
            PageTableWalker2,
            " *********************dol2tlbhit vaddr %#x paddr %#x pc %#x\n",
            dol2TLBHitrequestors.req->getVaddr(), dol2TLBHitrequestors.paddr,
            dol2TLBHitrequestors.req->getPC());
    }
    DPRINTF(PageTableWalker2, "finish dol2tlbhit\n");
}
bool
Walker::WalkerState::anyRequestorSquashed() const
{
    bool any_squashed =
        std::accumulate(requestors.begin(), requestors.end(), false,
                        [](bool acc, const RequestorState &r) {
                            return acc || (r.translation &&
                                           r.translation->squashed());
                        });
    return any_squashed;
}

bool
Walker::WalkerState::allRequestorSquashed() const
{
    bool all_squashed =
        std::accumulate(requestors.begin(), requestors.end(), true,
                        [](bool acc, const RequestorState &r) {
                            return acc && (!r.translation ||
                                           r.translation->squashed());
                        });
    return all_squashed;
}

Fault
Walker::WalkerState::startWalk(Addr ppn, int f_level, bool from_l2tlb,
                               bool open_nextline, bool auto_open_nextline,
                               bool from_forward_req,bool from_back_req)
{
    Fault fault = NoFault;
    assert(!started);
    started = true;
    assert(!(from_forward_req && from_back_req));

    if (translateMode == twoStageMode) {
        fault = setupWalk(ppn, mainReq->getVaddr(), f_level, from_l2tlb, open_nextline, auto_open_nextline,
                          from_forward_req, from_back_req);
        if (fault != NoFault)
            return fault;

    } else {
        DPRINTF(PageTableWalker, "startWalk: ppn %#x, f_level %d\n", ppn, f_level);
        if (from_back_req) {
            setupWalk(ppn, mainReq->getBackPreVaddr(), f_level, from_l2tlb, open_nextline, auto_open_nextline,
                      from_forward_req, from_back_req);
        } else if (from_forward_req) {
            setupWalk(ppn, mainReq->getForwardPreVaddr(), f_level, from_l2tlb, open_nextline, auto_open_nextline,
                      from_forward_req, from_back_req);
        } else {
            setupWalk(ppn, mainReq->getVaddr(), f_level, from_l2tlb, open_nextline, auto_open_nextline,
                      from_forward_req, from_back_req);
        }
    }
    if (timing) {
        nextState = state;
        state = Waiting;
        mainFault = NoFault;
        const int resource_level = currentPtwResourceLevel();
        if (!walker->reservePtwLevel(this, resource_level)) {
            waitingForPtwLevel = true;
            blockedPtwLevel = resource_level;
            DPRINTF(PageTableWalker,
                    "PTW level%d busy, defer initial read for %#lx\n",
                    resource_level, mainReq->getVaddr());
            return fault;
        }
        sendPackets();
    } else {
        if (translateMode == twoStageMode)
            assert(0);
        do {
            walker->port.sendAtomic(read);
            PacketPtr write = NULL;
            assert(translateMode == twoStageMode);
            fault = stepWalk(write);
            assert(fault == NoFault || read == NULL);
            state = nextState;
            nextState = Ready;
            if (write)
                walker->port.sendAtomic(write);
        } while (read);
        state = Ready;
        nextState = Waiting;
    }
    return fault;
}

Fault
Walker::WalkerState::startFunctional(Addr &addr, unsigned &logBytes,
                                     bool open_nextline, bool auto_open_nextline,
                                     bool from_forward_pre_req,
                                     bool from_back_pre_req)
{
    Fault fault = NoFault;
    assert(!started);
    started = true;
    setupWalk(0, addr, 2, false, open_nextline, auto_open_nextline, from_forward_pre_req,
              from_back_pre_req);

    do {
        walker->port.sendFunctional(read);
        // On a functional access (page table lookup), writes should
        // not happen so this pointer is ignored after stepWalk
        PacketPtr write = NULL;
        if ((translateMode == twoStageMode) && (inGstage)) {
            fault = twoStageStepWalk(write);
        } else if ((translateMode == twoStageMode) && (!inGstage)) {
            fault = twoStageWalk(write);
        } else {
            fault = stepWalk(write);
        }
        assert(fault == NoFault || read == NULL);
        state = nextState;
        nextState = Ready;
    } while (read);
    logBytes = entry.logBytes;
    addr = entry.paddr << PageShift;

    return fault;
}

Fault
Walker::WalkerState::twoStageStepWalk(PacketPtr &write)
{
    assert(state != Ready && state != Waiting);
    Fault fault = NoFault;
    write = NULL;
    uint64_t vaddr_choose;
    PTE pte;
    bool doEndWalk = false;
    bool doLLwalk = false;
    Addr PgBase;
    PTE l2pte;
    unsigned oldSize = 64;
    Request::Flags flags = Request::PHYSICAL;

    vaddr_choose = (gPaddr >> (twoStageLevel * LEVEL_BITS + PageShift)) & VADDR_CHOOSE_MASK;
    PacketPtr oldRead = read;
    if (!tlbHit) {
        pte = read->getLE_l2tlb<uint64_t>(vaddr_choose);
        DPRINTF(PageTableWalkerTwoStage,
                "twoStageStepWalk(G): choose (vaddr_choose = %d) in returned l2tlb:\n", vaddr_choose);
        for (int _i = 0; _i < 8; _i++){
            DPRINTFR(PageTableWalkerTwoStage, "\tpte[%d]:%#x\n", _i, read->getLE_l2tlb<uint64_t>(_i));
        }
        // DPRINTF(PageTableWalkerTwoStage, "twoStageStepWalk pte %lx ppn %#x vaddr %lx gpaddr %lx\n",
        //         pte, pte.ppn, entry.vaddr, gPaddr);

        flags = oldRead->req->getFlags();

        walker->pma->check(read->req);
        oldSize = oldRead->getSize();

        // Effective privilege mode for pmp checks for page table
        // walks is S mode according to specs
        fault = walker->pmp->pmpCheck(read->req, BaseMMU::Read, RiscvISA::PrivilegeMode::PRV_S, requestors.front().tc,
                                      nextlineEntry.vaddr);
    } else {
        pte = tlbHitPte;
        flags = tlbflags;
    }

    Addr nextRead = 0;
    Addr nextcheck = 0;

    PgBase = pte.ppn << 12;

    DPRINTF(PageTableWalkerTwoStage, "twoStageStepWalk(G): got level %d twoStageLevel %d pte %#x "
            "(ppn:%#x, v:%d, r:%d, w:%d, x:%d) for vaddr %#x, gpaddr %#x\n",
            level, twoStageLevel, pte, pte.ppn, pte.v, pte.r, pte.w, pte.x, entry.vaddr, gPaddr);

    if (fault == NoFault) {
        if (pte.v && !pte.r && !pte.w && !pte.x) {
            twoStageLevel--;
            if (twoStageLevel < 0) {
                endWalk();
                warn("pagefault in Gstage ptw twostagelevel <0\n");
                return endGstageWalk();
            } else {
                auto PgIdx = getGVPNi(hgatp.mode, gPaddr, twoStageLevel);
                nextRead = PgBase + (PgIdx * PTESIZE);
                nextcheck = nextRead;
                nextRead = (nextRead >> 6) << 6; // PTESize * L2TlbLineSize (512 bits)
                nextState = Translate;
                DPRINTF(PageTableWalkerTwoStage, "twoStageStepWalk(G): need to continue PTW for "
                        "twoStagelevel %d nextRead %#x (base %#x, idx %#x).\n",
                        twoStageLevel, nextRead, PgBase, PgIdx);
                if ((!isVsatp0Mode) && (!tlbHit)) {
                    DPRINTF(PageTableWalkerTwoStage, "twoStageStepWalk(G): insert l2tlb\n");
                    int l2_level = twoStageLevel + 1;
                    inl2Entry.gpaddr = gPaddr;
                    inl2Entry.pte = pte;
                    inl2Entry.logBytes = PageShift + (l2_level * LEVEL_BITS);
                    inl2Entry.level = l2_level;
                    const int l2_type = L_L2L3 + L2L3CheckLevel - l2_level;
                    const int ptesPerEntry = l2tlbPtesPerEntry(l2_type);
                    const int firstPte = ptesPerEntry == 1 ?
                        (gPaddr >> inl2Entry.logBytes) & VADDR_CHOOSE_MASK : 0;
                    for (int l2_i = firstPte; l2_i < firstPte + ptesPerEntry; l2_i++) {
                        inl2Entry.gpaddr = (((gPaddr >> ((l2_level * LEVEL_BITS + PageShift + L2TLB_BLK_OFFSET)))
                                             << L2TLB_BLK_OFFSET) +
                                            l2_i)
                                           << ((l2_level * LEVEL_BITS + PageShift));

                        inl2Entry.vaddr = (((entry.vaddr >> ((l2_level * LEVEL_BITS + PageShift + L2TLB_BLK_OFFSET)))
                                             << L2TLB_BLK_OFFSET) +
                                            l2_i)
                                           << ((l2_level * LEVEL_BITS + PageShift));
                        l2pte = read->getLE_l2tlb<uint64_t>(l2_i);
                        inl2Entry.pte = l2pte;
                        inl2Entry.paddr = l2pte.ppn;
                        if (hgatp.mode == AddrXlateMode::SV48 && l2_level == 3) {
                            walker->l2tlb->L2TLBInsert(inl2Entry.gpaddr, inl2Entry, l2_level, L_L2L3, l2_i, false,
                                                     gstage);
                        } else if (l2_level == 2) {
                            walker->l2tlb->L2TLBInsert(inl2Entry.gpaddr, inl2Entry, l2_level, L_L2L2, l2_i, false,
                                                     gstage);
                        } else if (l2_level == 1) {
                            walker->l2tlb->L2TLBInsert(inl2Entry.gpaddr, inl2Entry, l2_level, L_L2L1, l2_i, false,
                                                     gstage);
                        }
                    }
                }
            }

        } else if (!pte.v || (!pte.r && pte.w)) {
            endWalk();
            return endGstageWalk();
        } else if (!pte.u) {
            endWalk();
            return endGstageWalk();
        } else if (((mode == BaseMMU::Execute) || isHInst) && (!pte.x)) {
            endWalk();
            return endGstageWalk();
        } else if ((mode == BaseMMU::Read) && (!pte.r && !(status.mxr && pte.x))) {
            endWalk();
            return endGstageWalk();
        } else if ((mode == BaseMMU::Write) && !(pte.r && pte.w)) {
            endWalk();
            GstageFault = true;
            fault = pageFault(true, true);
            return fault;
        } else {
            if (twoStageLevel > 0) { // leaf superpage
                const Addr pg_mask = mask(PageShift +
                                          twoStageLevel * LEVEL_BITS);
                if (((pte.ppn << 12) & pg_mask) != 0) {
                    // missaligned superpage
                    warn("missaligned superpage vaddr %lx\n",entry.vaddr);
                    return endGstageWalk();
                }
                PgBase = (PgBase & ~pg_mask) | (gPaddr & pg_mask & ~PGMASK);
            }
            // With VS Bare, this leaf translates the original access.
            if (isVsatp0Mode && TLB::pteNeedsADUpdate(pte, mode))
                return endGstageWalk();

            inGstage = false;
            doEndWalk = true;
            doLLwalk = true;
            entry.gpaddr = gPaddr;
            entry.pte = pte;
            entry.logBytes = PageShift + (twoStageLevel * LEVEL_BITS);
            entry.level = twoStageLevel;
            gLeaf = StageLeaf(pte, twoStageLevel);
            resultStale = resultStale ||
                !source->translationContextValid(walkContext,
                                                      requestors.front().tc,
                                                      mainReq, mode);

            PgBase = PgBase | (gPaddr & PGMASK);
            vaddr_choose_flag = (PgBase & 0x3f) / 8; // 0b00111000
            nextcheck = PgBase;
            nextRead = (PgBase >> 6) << 6;
            gPaddr = nextRead;
            entry.paddr = gPaddr;

            DPRINTF(PageTableWalkerTwoStage, "twoStageStepWalk(G): found the leaf pte.\n");

            if (finishGVA && (!isVsatp0Mode) && (!resultStale)) {
                int l2_level = twoStageLevel;
                inl2Entry.gpaddr = entry.gpaddr;
                inl2Entry.pte = pte;
                inl2Entry.logBytes = PageShift + (l2_level * LEVEL_BITS);
                inl2Entry.level = l2_level;
                if (!tlbHit) {
                    const int l2_type = l2_level == L2L0CheckLevel ?
                        L_L2L0 : L_L2sp3 + L2L3CheckLevel - l2_level;
                    const int ptesPerEntry = l2tlbPtesPerEntry(l2_type);
                    const int firstPte = ptesPerEntry == 1 ?
                        (entry.gpaddr >> inl2Entry.logBytes) & VADDR_CHOOSE_MASK : 0;
                    for (int l2_i = firstPte; l2_i < firstPte + ptesPerEntry; l2_i++) {
                        inl2Entry.gpaddr = ((entry.gpaddr >>
                            ((l2_level * LEVEL_BITS + PageShift + L2TLB_BLK_OFFSET)) << L2TLB_BLK_OFFSET) + l2_i)
                            << ((l2_level * LEVEL_BITS + PageShift));
                        inl2Entry.vaddr = ((entry.vaddr >> ((l2_level * LEVEL_BITS + PageShift + L2TLB_BLK_OFFSET))
                                                                 << L2TLB_BLK_OFFSET) +
                                            l2_i)
                                           << ((l2_level * LEVEL_BITS + PageShift));
                        l2pte = read->getLE_l2tlb<uint64_t>(l2_i);
                        DPRINTF(PageTableWalker3, "final insert vaddr %#x ppn %#x pte %#x pre %d\n", inl2Entry.vaddr,
                                l2pte.ppn, l2pte, entry.fromForwardPreReq);
                        DPRINTF(PageTableWalker3, "level %d l2_level %d\n", level, l2_level);
                        inl2Entry.paddr = l2pte.ppn;
                        inl2Entry.pte = l2pte;
                        if (l2_level == 0) {
                            walker->l2tlb->L2TLBInsert(inl2Entry.gpaddr, inl2Entry, l2_level, L_L2L0, l2_i, false,
                                                     gstage);
                        }

                        else if (l2_level == 1) {
                            walker->l2tlb->L2TLBInsert(inl2Entry.gpaddr, inl2Entry, l2_level, L_L2sp1, l2_i, false,
                                                     gstage);
                        }  // hit level =1

                        else if (l2_level == 2) {
                            walker->l2tlb->L2TLBInsert(inl2Entry.gpaddr, inl2Entry, l2_level, L_L2sp2, l2_i, false,
                                                     gstage);
                        }

                        else if (hgatp.mode == AddrXlateMode::SV48 && l2_level == 3) {
                            walker->l2tlb->L2TLBInsert(inl2Entry.gpaddr, inl2Entry, l2_level, L_L2sp3, l2_i, false,
                                                     gstage);
                        }
                    }
                }
            }

            if ((gPaddr & ~H_VADDR_MASK(hgatp.mode)) != 0) {
                // this is a excep
                panic("address fault\n");
            }
            DPRINTF(PageTableWalkerTwoStage, "twoStageStepWalk gpaddr %lx vaddr %lx\n", gPaddr, entry.vaddr);
            gpaddrMode =1;
            mainReq->setgPaddr(gPaddr);
        }

        /// finish PTW or continue PTW.
        DPRINTF(PageTableWalkerTwoStage,
                "twoStageStepWalk(G): finishGVA %d, doLLwalk %d, doEndWalk %d isVsatpOMode %d.\n",
                finishGVA, doLLwalk, doEndWalk, isVsatp0Mode);

        if (doLLwalk && finishGVA) {
            DPRINTF(PageTableWalkerTwoStage, "twoStageStepWalk(G): finish PTW.\n");
            panic_if(!vsLeaf.valid || !gLeaf.valid,
                     "two-stage completion without both stage leaves: "
                     "vaddr %#x\n", entry.vaddr);
            Addr gpa = stageTranslate(entry.vaddr, vsLeaf);
            Addr hpa = stageTranslate(gpa, gLeaf);
            TlbEntry final_entry =
                TLB::buildAllStageEntry(entry.vaddr, gpa, hpa, vsLeaf, gLeaf,
                                        vsatp.asid, hgatp.vmid);
            // Completion consumes this value directly for addressing and refill.
            entry = final_entry;
            endWalk();
            return NoFault;
        } else if ((!doEndWalk) || (doLLwalk)) {
            if (isVsatp0Mode && doLLwalk) {
                DPRINTF(PageTableWalkerTwoStage, "twoStageStepWalk(G): finish PTW.\n");
                Addr hpa = stageTranslate(entry.vaddr, gLeaf);
                entry.pte = pte;
                entry.paddr = (hpa & ~mask(entry.logBytes)) >> PageShift;
                entry.gpaddr = entry.vaddr & ~mask(entry.logBytes);
                endWalk();
                return NoFault;
            }

            DPRINTF(PageTableWalkerTwoStage, "twoStageStepWalk(G): continue PTW.\n");
            if (nextRead == 0)
                panic("nextread can't be 0\n");

            if (walker->l2tlb == nullptr)
                panic("walker->l2tlb is none\n");
            
            if (deferPtwLevelRead(twoStageLevel, nextRead, oldSize, flags, oldRead)) {
                read = nullptr;
                walker->retryPtwLevelBlockedStates();
                return fault;
            }
            delete oldRead;
            oldRead = nullptr;
            RequestPtr request = std::make_shared<Request>(nextRead, oldSize, flags, walker->requestorId);
            DPRINTF(PageTableWalkerTwoStage,
                    "twoStageStepWalk nextRead %lx vaddr %lx gpaddr %lx level %d twolevel %d\n", nextRead,
                    entry.vaddr, gPaddr, level, twoStageLevel);
            DPRINTF(PageTableWalker, "oldread size %d\n", oldSize);

            read = new Packet(request, MemCmd::ReadReq);
            read->allocate();
            DPRINTF(PageTableWalker, "Loading level%d PTE from %#x vaddr %#x\n", level, nextRead, entry.vaddr);
        } else {
            panic("wrong in G ptw\n");
        }
    } else {
        panic("wrong in G ptw\n");
    }

    return fault;
}

Fault
Walker::WalkerState::twoStageWalk(PacketPtr &write)
{
    Fault fault;
    bool doEndWalk = false;
    PTE pte;

    PacketPtr oldRead = read;
    Request::Flags flags;

    PTE l2pte;
    unsigned oldSize = 64;

    if (!tlbHit) {
        pte = read->getLE_l2tlb<uint64_t>(vaddr_choose_flag);
        DPRINTF(PageTableWalkerTwoStage,
                "twoStageWalk(VS): choose (vaddr_choose_flag = %d) in returned l2tlb:\n", vaddr_choose_flag);
        for (int _i = 0; _i < 8; _i++){
            DPRINTFR(PageTableWalkerTwoStage, "\tpte[%d]:%#x\n", _i, read->getLE_l2tlb<uint64_t>(_i));
        }
        flags = oldRead->req->getFlags();
        walker->pma->check(read->req);
        oldSize = oldRead->getSize();
        fault = walker->pmp->pmpCheck(read->req, BaseMMU::Read, RiscvISA::PrivilegeMode::PRV_S, requestors.front().tc,
                                      gPaddr);

    } else {
        pte = tlbHitPte;
        flags = tlbflags;
    }
    TlbEntry *e[L_L2SUM] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    int hit_level = PTW_TOP_LEVEL(vsatp.mode);
    bool tlb_hit = false;
    Addr shift = 0;
    Addr idx_f = 0;
    Addr idx = 0;
    Addr nextcheck = 0;

    DPRINTF(PageTableWalkerTwoStage, "twoStageWalk(VS): got level %d twoStageLevel %d pte %#x "
            "(ppn:%#x, v:%d, r:%d, w:%d, x:%d) for vaddr %#x \n",
            level, twoStageLevel, pte, pte.ppn, pte.v, pte.r, pte.w, pte.x, entry.vaddr);

    if (fault == NoFault) {
        if (!pte.v || (!pte.r && pte.w)) {
            doEndWalk = true;
            DPRINTF(PageTableWalker3, "PTE invalid, raising PF\n");
            GstageFault = false;
            fault = pageFault(pte.v, false);
            endWalk();
        } else {
            if (pte.r || pte.x) {
                doEndWalk = true;
                if (virt) {
                    fault = source->checkPermissions(vsstatus, pmode, entry.vaddr, mode, pte, 0, false);
                } else {
                    fault = source->checkPermissions(status, pmode, entry.vaddr, mode, pte, 0, false);
                }

                if (fault == NoFault) {
                    if ((!pte.a) || ((!pte.d) && (mode == BaseMMU::Write))) {
                        GstageFault = false;
                        fault = pageFault(true,false);
                        endWalk();
                    } else {
                        finishGVA = true;
                        entry.gpaddr = gPaddr;
                        entry.pte = pte;
                        entry.pteVS = pte;
                        entry.logBytes = PageShift + (level * LEVEL_BITS);
                        entry.level = level;
                        vsLeaf = StageLeaf(pte, level);

                        gPaddr = pte.ppn << 12;
                        if (level > 0) {
                            Addr pg_mask = (1ULL << (12 + 9 * level)) - 1;
                            if ((pg_mask & (pte.ppn << 12)) != 0) {
                                fault = pageFault(true, false);
                                endWalk();
                                return fault;
                            }
                            gPaddr = ((pte.ppn << 12) & ~pg_mask) | (entry.vaddr & pg_mask & ~PGMASK);
                        }
                        gPaddr = gPaddr | (entry.vaddr & PGMASK);

                        entry.paddr = (gPaddr >> 12) << 12;
                        if (!tlbHit) {
                            int l2_level = level;
                            inl2Entry.gpaddr = gPaddr;
                            inl2Entry.pte = pte;
                            inl2Entry.logBytes = PageShift + (l2_level * LEVEL_BITS);
                            inl2Entry.level = l2_level;

                            const int l2_type = l2_level == L2L0CheckLevel ?
                                L_L2L0 : L_L2sp3 + L2L3CheckLevel - l2_level;
                            const int ptesPerEntry = l2tlbPtesPerEntry(l2_type);
                            const int firstPte = ptesPerEntry == 1 ?
                                (entry.vaddr >> inl2Entry.logBytes) & VADDR_CHOOSE_MASK : 0;
                            for (int l2_i = firstPte; l2_i < firstPte + ptesPerEntry; l2_i++) {
                                inl2Entry.vaddr =
                                    (((entry.vaddr >> ((l2_level * LEVEL_BITS + PageShift + L2TLB_BLK_OFFSET)))
                                      << L2TLB_BLK_OFFSET) +
                                     l2_i)
                                    << ((l2_level * LEVEL_BITS + PageShift));
                                l2pte = read->getLE_l2tlb<uint64_t>(l2_i);
                                inl2Entry.pte = l2pte;
                                inl2Entry.paddr = l2pte.ppn;
                                DPRINTF(PageTableWalkerTwoStage, "twoStageWalk(VS) insert leaf pte in l2tlb: "
                                        "pte %#x, ppn %#x, level %d\n",
                                        l2pte, l2pte.ppn, level);
                                if (l2_level == 0) {
                                    walker->l2tlb->L2TLBInsert(inl2Entry.vaddr, inl2Entry, l2_level,
                                                                L_L2L0, l2_i, false, vsstage);
                                } else if (l2_level == 1) {
                                    walker->l2tlb->L2TLBInsert(inl2Entry.vaddr, inl2Entry, l2_level, L_L2sp1, l2_i,
                                                             false, vsstage);
                                } else if (l2_level == 2) {
                                    walker->l2tlb->L2TLBInsert(inl2Entry.vaddr, inl2Entry, l2_level, L_L2sp2, l2_i,
                                                             false, vsstage);
                                } else if (vsatp.mode == AddrXlateMode::SV48 && l2_level == 3) {
                                    walker->l2tlb->L2TLBInsert(inl2Entry.vaddr, inl2Entry, l2_level, L_L2sp3, l2_i,
                                                             false, vsstage);
                                }
                            }
                        }
                        mainReq->setgPaddr(gPaddr);
                        if ((gPaddr & ~H_VADDR_MASK(hgatp.mode)) != 0) {
                            GstageFault = true;
                            fault = pageFault(true, true);
                            endWalk();
                            return fault;
                        }
                        DPRINTF(PageTableWalkerTwoStage, "twoStageStepWalk gpaddr %lx vaddr %lx\n", gPaddr,
                                entry.vaddr);
                        gpaddrMode =3;
                        nextState = Translate;
                        inGstage = true;
                        twoStageLevel = PTW_TOP_LEVEL(hgatp.mode);
                        tlbHit = false;
                        nextcheck = 0;
                        shift = PageShift + LEVEL_BITS * twoStageLevel;
                        idx = ((gPaddr >> shift) & TWO_STAGE_L2_LEVEL_MASK);
                        nextcheck = gPaddr;

                        
                        if (!tlbHit) {
                            delete oldRead;
                            oldRead = nullptr;
                            read = nullptr;
                            fault = startTwoStageWalk(gPaddr, entry.vaddr);
                            if (fault != NoFault) {
                                endWalk();
                                return fault;
                            }
                        }
                    }
                } else {
                    endWalk();
                }

            } else {
                level--;
                if (level < 0) {
                    doEndWalk = true;
                    GstageFault = false;
                    fault = pageFault(true, false);
                    endWalk();
                } else {
                    entry.pte = pte;
                    entry.logBytes = PageShift + (level * LEVEL_BITS);
                    entry.level = level;

                    shift = (PageShift + LEVEL_BITS * level);
                    idx_f = (entry.vaddr >> shift) & LEVEL_MASK;
                    idx = (idx_f >> L2TLB_BLK_OFFSET) << L2TLB_BLK_OFFSET;
                    gPaddr = (pte.ppn << PageShift) + (idx_f * l2tlbLineSize);
                    entry.paddr = gPaddr;

                    DPRINTF(PageTableWalkerTwoStage,
                            "twoStageWalk(VS) continue PTW for: gPddr %#x, level: %d (idx_f %d)\n",
                            gPaddr, level, idx_f);
                    if (!tlbHit) {
                        int l2_level = level + 1;
                        inl2Entry.gpaddr = gPaddr;
                        inl2Entry.pte = pte;
                        inl2Entry.logBytes = PageShift + (l2_level * LEVEL_BITS);
                        inl2Entry.level = l2_level;

                        const int l2_type = L_L2L3 + L2L3CheckLevel - l2_level;
                        const int ptesPerEntry = l2tlbPtesPerEntry(l2_type);
                        const int firstPte = ptesPerEntry == 1 ?
                            (entry.vaddr >> inl2Entry.logBytes) & VADDR_CHOOSE_MASK : 0;
                        for (int l2_i = firstPte; l2_i < firstPte + ptesPerEntry; l2_i++) {
                            inl2Entry.vaddr =
                                (((entry.vaddr >> ((l2_level * LEVEL_BITS + PageShift + L2TLB_BLK_OFFSET)))
                                  << L2TLB_BLK_OFFSET) +
                                 l2_i)
                                << ((l2_level * LEVEL_BITS + PageShift));
                            l2pte = read->getLE_l2tlb<uint64_t>(l2_i);
                            inl2Entry.pte = l2pte;
                            inl2Entry.paddr = l2pte.ppn;
                            DPRINTF(PageTableWalkerTwoStage, "twoStageWalk(VS) insert middle pte in l2tlb: "
                                    "pte %#x, ppn %#x, level %d\n",
                                    l2pte, l2pte.ppn, l2_level);
                            if (vsatp.mode == AddrXlateMode::SV48 && l2_level == 3) {
                                walker->l2tlb->L2TLBInsert(inl2Entry.vaddr, inl2Entry, l2_level, L_L2L3, l2_i, false,
                                                         vsstage);
                            } else if (l2_level == 2) {
                                walker->l2tlb->L2TLBInsert(inl2Entry.vaddr, inl2Entry, l2_level, L_L2L2, l2_i, false,
                                                         vsstage);
                            } else if (l2_level == 1) {
                                walker->l2tlb->L2TLBInsert(inl2Entry.vaddr, inl2Entry, l2_level, L_L2L1, l2_i, false,
                                                         vsstage);
                            }
                        }
                    }

                    mainReq->setgPaddr(gPaddr);
                    if ((gPaddr & ~H_VADDR_MASK(hgatp.mode)) != 0) {
                        GstageFault = true;
                        fault = pageFault(true, true);
                        endWalk();
                        return fault;
                    }
                    DPRINTF(PageTableWalkerTwoStage, "twoStageStepWalk gpaddr %lx vaddr %lx\n", gPaddr, entry.vaddr);
                    gpaddrMode =2;
                    nextState = Translate;
                    inGstage = true;
                    twoStageLevel = PTW_TOP_LEVEL(hgatp.mode);
                    tlbHit = false;


                    shift = PageShift + LEVEL_BITS * twoStageLevel;
                    idx = ((gPaddr >> shift) & TWO_STAGE_L2_LEVEL_MASK);
                    nextcheck = gPaddr;
                    if (!tlbHit) {
                        delete oldRead;
                        oldRead = nullptr;
                        read = nullptr;
                        fault = startTwoStageWalk(gPaddr, entry.vaddr);
                        if (fault != NoFault) {
                            endWalk();
                            return fault;
                        }
                    }
                }
            }
        }
    } else {
        panic("wrong in G ptw\n");
    }

    return fault;
}


bool
Walker::WalkerState::deferFilteredRefill(const TlbEntry &refill)
{
    if (requestors.empty() ||
        !source->ownsFilteredPtw(requestors.front().translation))
        return false;
    deferredFilteredRefill = refill;
    deferredFilteredRefill->trieHandle = nullptr;
    for (auto &requestor : requestors) {
        const bool captured = source->captureFilteredRefill(
            requestor.translation, *deferredFilteredRefill);
        assert(captured);
    }
    return true;
}

Fault
Walker::WalkerState::stepWalk(PacketPtr &write)
{
    assert(state != Ready && state != Waiting);
    Fault fault = NoFault;
    write = NULL;
    uint64_t vaddr_choose;

    PTE pte ;

    vaddr_choose = (entry.vaddr >> (level * LEVEL_BITS + PageShift)) & VADDR_CHOOSE_MASK;
    pte = read->getLE_l2tlb<uint64_t>(vaddr_choose);

    DPRINTF(PageTableWalker, "%s: get pte from walker cache.\n", __func__);
    for (int i = 0; i < l2tlbLineSize; i++) {
        DPRINTFR(PageTableWalker, "\tpte[%d]: %#x\n", i, read->getLE_l2tlb<uint64_t>(i));
    }

    Addr nextRead = 0;
    bool doWrite = false;
    bool doTLBInsert = false;
    bool doEndWalk = false;
    int l2_i =0;
    PTE l2pte;
    int l2_level;

    DPRINTF(PageTableWalker3,
            "Got level%d PTE: %#x PPN: %#x choose %d vaddr %#x next_line %d "
            "next_vaddr %#x pre %d\n",
            level, pte, pte.ppn, vaddr_choose, entry.vaddr, nextline,
            nextlineEntry.vaddr, entry.fromForwardPreReq);
    // step 2:
    // Performing PMA/PMP checks on physical address of PTE

    if (!nextline){
        walker->pma->check(read->req);
        // Effective privilege mode for pmp checks for page table
        // walks is S mode according to specs
        fault = walker->pmp->pmpCheck(read->req, BaseMMU::Read,
                                      RiscvISA::PrivilegeMode::PRV_S,
                                      requestors.front().tc, entry.vaddr);
    } else {
        walker->pma->check(read->req);
        // Effective privilege mode for pmp checks for page table
        // walks is S mode according to specs
        fault = walker->pmp->pmpCheck(
            read->req, BaseMMU::Read, RiscvISA::PrivilegeMode::PRV_S,
            requestors.front().tc, nextlineEntry.vaddr);
    }

    if (fault != NoFault) {
        DPRINTF(PageTableWalker3, " may pmp fault vaddr %#x\n", entry.vaddr);
    }
    //
    if ((fault == NoFault) && (!nextline)) {
        // step 3
        if (!pte.v || (!pte.r && pte.w)) {
            doEndWalk = true;
            DPRINTF(PageTableWalker3, "PTE invalid, raising PF\n");
            fault = pageFault(pte.v, false);
        }
        else {
            // step 4:
            if (pte.r || pte.x) {
                // step 5: leaf PTE
                doEndWalk = true;
                // The data Filter broadcasts the physical PTE response even
                // when the originating access mode lacks permission. Keep
                // that value for independent load/store permission checks.
                if (source->ownsDataPtw(requestors.front().translation)) {
                    TlbEntry leaf = entry;
                    leaf.logBytes = PageShift + level * LEVEL_BITS;
                    leaf.vaddr &= ~mask(leaf.logBytes);
                    leaf.paddr = pte.ppn;
                    leaf.pte = pte;
                    leaf.level = level;
                    std::array<PTE, l2tlbLineSize> ptes;
                    for (unsigned i = 0; i < ptes.size(); ++i)
                        ptes[i] = read->getLE_l2tlb<uint64_t>(i);
                    TlbEntry compressed;
                    if (source->buildL1CompressedEntry(entry.vaddr, leaf,
                            ptes, direct, level, compressed))
                        leaf = compressed;
                    for (auto &requestor : requestors)
                        source->captureFilteredRefill(requestor.translation,
                                                       leaf);
                }
                fault = source->checkPermissions(status, pmode, entry.vaddr, mode, pte, 0, false);
                // step 6
                if (fault == NoFault) {
                    if (level >= 1 && pte.ppn0 != 0) {
                        DPRINTF(PageTableWalker3,
                                "PTE has misaligned PPN, raising PF\n");
                        fault = pageFault(true,false);
                    } else if (level >= 2 && pte.ppn1 != 0) {
                        DPRINTF(PageTableWalker3,
                                "PTE has misaligned PPN, raising PF\n");
                        fault = pageFault(true,false);
                    } else if (level >= 3 && pte.ppn2 != 0) {
                        DPRINTF(PageTableWalker3,
                                "PTE has misaligned PPN, raising PF\n");
                        fault = pageFault(true,false);
                    }
                } else {
                    DPRINTF(PageTableWalker3, "checkpremission fault\n");
                }

                if (fault == NoFault) {
                    // step 7
                    if (!pte.a) {
                        DPRINTF(PageTableWalker3,
                                "PTE needs to write pte.a,raising PF\n");
                        fault = pageFault(true,false);
                    }
                    if (!pte.d && mode == BaseMMU::Write) {
                        DPRINTF(PageTableWalker3,
                                "PTE needs to write pte.d,raising PF\n");
                        fault = pageFault(true,false);
                    }
                    // Performing PMA/PMP checks

                    if (doWrite) {

                        // this read will eventually become write
                        // if doWrite is True
                        DPRINTF(PageTableWalker3, "do write\n");

                        walker->pma->check(read->req);

                        fault = walker->pmp->pmpCheck(read->req,
                                            BaseMMU::Write, pmode, requestors.back().tc, entry.vaddr);
                    }
                    // perform step 8 only if pmp checks pass
                    if (fault == NoFault) {
                        // step 8
                        entry.logBytes = PageShift + (level * LEVEL_BITS);
                        entry.paddr = pte.ppn;
                        entry.vaddr &= ~((1 << entry.logBytes) - 1);
                        entry.pte = pte;
                        entry.level = level;
                        // put it non-writable into the TLB to detect
                        // writes and redo the page table walk in order
                        // to update the dirty flag.
                        doTLBInsert = true;
                        DPRINTF(PageTableWalker3,
                                "tlb read paddr %#x vaddr %#x pte %#x level "
                                "%d pre %d\n",
                                entry.paddr, entry.vaddr, entry.pte, level,
                                entry.fromForwardPreReq);
                    }
                }
            } else {
                level--;
                if (level < 0) {
                    DPRINTF(PageTableWalker3,
                            "No leaf PTE found,"
                            "raising PF\n");
                    doEndWalk = true;
                    fault = pageFault(true,false);
                } else {
                    inl2Entry.logBytes =
                        PageShift + ((level + 1) * LEVEL_BITS);

                    l2_level = level + 1;
                    inl2Entry.level = l2_level;

                    bool has_valid_pte = false;
                    const int l2_type = L_L2L3 + L2L3CheckLevel - l2_level;
                    const int ptesPerEntry = l2tlbPtesPerEntry(l2_type);
                    const int firstPte = ptesPerEntry == 1 ?
                        (entry.vaddr >> inl2Entry.logBytes) & VADDR_CHOOSE_MASK : 0;
                    for (l2_i = firstPte; l2_i < firstPte + ptesPerEntry; l2_i++) {
                        inl2Entry.vaddr = (((entry.vaddr >> ((l2_level * LEVEL_BITS + PageShift + L2TLB_BLK_OFFSET)))
                                            << L2TLB_BLK_OFFSET) +
                                           l2_i)
                                          << ((l2_level * LEVEL_BITS + PageShift));
                        DPRINTF(PageTableWalker3, "inl2Entry.vaddr %#x entry.vaddr %#x pre %d\n", inl2Entry.vaddr,
                                entry.vaddr, entry.fromForwardPreReq);

                        DPRINTF(PageTableWalker3, "no final insert vaddr %#x ppn %#x pte %#x\n", inl2Entry.vaddr,
                                l2pte.ppn, l2pte);
                        DPRINTF(PageTableWalker3, "level %d l2_level %d\n", level, l2_level);

                        l2pte = read->getLE_l2tlb<uint64_t>(l2_i);
                        inl2Entry.paddr = l2pte.ppn;
                        inl2Entry.pte = l2pte;
                        if (l2pte.v) has_valid_pte = true;

                        if (satp.mode == AddrXlateMode::SV48 && l2_level == 3) {
                            walker->l2tlb->refillL2TLB(inl2Entry.vaddr, inl2Entry, l2_level, L_L2L3, l2_i, false,
                                                     direct);
                        } else if (l2_level == 2) {
                            walker->l2tlb->refillL2TLB(inl2Entry.vaddr, inl2Entry, l2_level, L_L2L2, l2_i, false,
                                                     direct);
                        }
                        if (l2_level == 1) {
                            walker->l2tlb->refillL2TLB(inl2Entry.vaddr, inl2Entry, l2_level, L_L2L1, l2_i, false,
                                                     direct);
                        }

                        if (l2_level == 0) {
                            panic("l2_level is 0,may be wrong\n");
                        }
                    }
                    if (!has_valid_pte)
                        panic("stepWalk: entries inserted into l2tlb should have valid one.\n");

                    Addr shift = (PageShift + LEVEL_BITS * level);
                    Addr idx_f = (entry.vaddr >> shift) & LEVEL_MASK;
                    Addr idx = (idx_f >> L2TLB_BLK_OFFSET) << L2TLB_BLK_OFFSET;

                    nextlineLevelMask = LEVEL_MASK;
                    nextlineShift = shift;

                    tlbVaddr = entry.vaddr;
                    tlbppn = pte.ppn;
                    tlbSizePte = sizeof(pte);

                    nextRead = (pte.ppn << PageShift) + (idx * l2tlbLineSize);
                    nextState = Translate;
                    nextlineRead = nextRead;
                    nextlineLevel = level;
                    DPRINTF(PageTableWalker,
                            "next read of pte pte.ppx %#x,idx %#x,sizeof(pte) "
                            "%#x,nextread %#x\n",
                            pte.ppn, idx, sizeof(pte), nextRead);
                    DPRINTF(PageTableWalker, "tlb_ppn %#x vaddr %#x\n", tlbppn, entry.vaddr);
                }
            }
        }
    } else if (nextline) {
        nextlineEntry.logBytes = PageShift + (nextlineLevel * LEVEL_BITS);
        nextlineEntry.vaddr &= ~((1 << nextlineEntry.logBytes) - 1);
        nextlineEntry.level = nextlineLevel;
    } else {
        doEndWalk = true;
    }
    PacketPtr oldRead = read;
    Request::Flags flags = oldRead->req->getFlags();

    if ((doEndWalk)&&(!nextline)) {
        // If we need to write, adjust the read packet to write the modified
        // value back to memory.
        if (!functional && doWrite) {
            DPRINTF(PageTableWalker, "Writing level%d PTE to %#x: %#x\n",
                level, oldRead->getAddr(), pte);
            write = oldRead;
            write->setLE<uint64_t>(pte);
            write->cmd = MemCmd::WriteReq;
            read = NULL;
            panic("wrong in ptw , now don't need do write\n");
        } else {
            write = NULL;
        }

        if (doTLBInsert) {  //write back L1
            if (!functional) {
                if (((!entry.fromForwardPreReq) && (!entry.fromBackPreReq)) || (preHitInPtw)) {
                    if (source->isL1DirectCompressionEnabled()) {
                        std::array<PTE, l2tlbLineSize> l1_compress_ptes;
                        for (int compress_i = 0; compress_i < l2tlbLineSize; compress_i++) {
                            l1_compress_ptes[compress_i] = read->getLE_l2tlb<uint64_t>(compress_i);
                        }
                        source->recordL1CompressionPotential(entry.vaddr, entry.pte, l1_compress_ptes, direct,
                                                                    level);
                        TlbEntry compressed_entry;
                        if (source->buildL1CompressedEntry(entry.vaddr, entry, l1_compress_ptes, direct, level,
                                                                 compressed_entry)) {
                            if (!deferFilteredRefill(compressed_entry)) {
                                source->insert(compressed_entry.vaddr, compressed_entry, false, direct);
                                TlbEntry *l1_entry = source->lookup(entry.vaddr, entry.asid, BaseMMU::Read, true,
                                                                         false, direct);
                                if (l1_entry && l1_entry->isCompressed)
                                    source->recordL1CompressedEntry(compressed_entry);
                            }
                        } else if (source->buildSingleL1CompressedEntry(entry.vaddr, entry, direct,
                                                                              compressed_entry)) {
                            if (!deferFilteredRefill(compressed_entry)) {
                                source->insert(compressed_entry.vaddr, compressed_entry, false, direct);
                                source->recordL1CompressedEntry(compressed_entry);
                            }
                        }
                    } else {
                        if (!deferFilteredRefill(entry))
                            source->insert(entry.vaddr, entry, false, direct);
                    }
                }
                finishDefaultTranslate = true;

                DPRINTF(PageTableWalker, "l1tlb vaddr %#x \n", entry.vaddr);
                inl2Entry.logBytes = PageShift + (level * LEVEL_BITS);
                l2_level = level;
                inl2Entry.level = level;
                DPRINTF(PageTableWalker3, "final l1tlb vaddr %#x pre %d\n", entry.vaddr, entry.fromForwardPreReq);

                const int l2_type = l2_level == L2L0CheckLevel ?
                    L_L2L0 : L_L2sp3 + L2L3CheckLevel - l2_level;
                const int ptesPerEntry = l2tlbPtesPerEntry(l2_type);
                const int firstPte = ptesPerEntry == 1 ?
                    (entry.vaddr >> inl2Entry.logBytes) & VADDR_CHOOSE_MASK : 0;
                for (l2_i = firstPte; l2_i < firstPte + ptesPerEntry; l2_i++) {
                    inl2Entry.vaddr = ((entry.vaddr >> ((l2_level * LEVEL_BITS + PageShift + L2TLB_BLK_OFFSET))
                                                           << L2TLB_BLK_OFFSET) +
                                       l2_i)
                                      << ((l2_level * LEVEL_BITS + PageShift));
                    l2pte = read->getLE_l2tlb<uint64_t>(l2_i);
                    DPRINTF(PageTableWalker3, "final insert vaddr %#x ppn %#x pte %#x pre %d\n", inl2Entry.vaddr,
                            l2pte.ppn, l2pte, entry.fromForwardPreReq);
                    DPRINTF(PageTableWalker3, "level %d l2_level %d\n", level, l2_level);
                    inl2Entry.paddr = l2pte.ppn;
                    inl2Entry.pte = l2pte;
                    if (l2_level == 0) {
                        walker->l2tlb->refillL2TLB(inl2Entry.vaddr, inl2Entry, l2_level, L_L2L0, l2_i, false, direct);
                    }

                    else if (l2_level == 1)  {
                        walker->l2tlb->refillL2TLB(inl2Entry.vaddr, inl2Entry, l2_level, L_L2sp1, l2_i, false, direct);
                    }// hit level =1

                    else if (l2_level == 2)  {
                        walker->l2tlb->refillL2TLB(inl2Entry.vaddr, inl2Entry, l2_level, L_L2sp2, l2_i, false, direct);
                    }

                    else if (satp.mode == AddrXlateMode::SV48 && l2_level == 3)  {
                        walker->l2tlb->refillL2TLB(inl2Entry.vaddr, inl2Entry, l2_level, L_L2sp3, l2_i, false, direct);
                    }
                }
                if (!doWrite) {
                    nextlineVaddr = entry.vaddr + (l2tlbLineSize << (nextlineLevel * LEVEL_BITS + PageShift));
                    Addr read_num_pre = (nextlineVaddr >> ((nextlineLevel + 1) * LEVEL_BITS + PageShift));
                    Addr read_num = (entry.vaddr >> ((nextlineLevel + 1) * LEVEL_BITS + PageShift));
                    Addr nextline_idx;
                    Addr nextline_idx_f;
                    nextline_idx_f = (nextlineVaddr >> nextlineShift) & nextlineLevelMask;
                    nextline_idx = (nextline_idx_f >> L2TLB_BLK_OFFSET) << L2TLB_BLK_OFFSET;

                    nextRead = (tlbppn << PageShift) + (nextline_idx * l2tlbLineSize);

                    DPRINTF(PageTableWalker3,
                            "nextline basis is vaddr %#x pre vaddr is %#x "
                            "read_num is %#x pre %d\n",
                            entry.vaddr, nextlineVaddr, read_num, entry.fromForwardPreReq);
                    DPRINTF(PageTableWalker3, "nextline tlb_vaddr %#x entry.vaddr is %#x \n", tlbVaddr, entry.vaddr);
                    DPRINTF(PageTableWalker3,
                            "nextline nextread %#x tlb_ppn %#x "
                            "read_num_pre%#x read_num %#x\n",
                            nextRead, tlbppn, read_num_pre, read_num);

                    const bool can_prefetch =
                        read_num_pre == read_num && nextlineLevel == 0 &&
                        timing && openNextline && autoNextlineSign &&
                        !(dataServiceWalk &&
                          walker->dataService->modelsPtePrefetch()) &&
                        !entry.fromForwardPreReq && !entry.fromBackPreReq &&
                        (!deferredFilteredRefill || source->ownsDataPtw(
                            requestors.front().translation));
                    const Addr nextline_base =
                        nextlineVaddr & ~mask(PageShift + L2TLB_BLK_OFFSET);

                    // A resident L0 PTE line needs no additional read.
                    if (can_prefetch &&
                        !walker->l2tlb->lookupL2TLB(
                            nextline_base, satp.asid, BaseMMU::Read,
                            /*hidden=*/true, L_L2L0, /*sign_used=*/false,
                            direct)) {
                        nextline = true;
                        nextState = Translate;
                        nextlineEntry.vaddr = nextlineVaddr;

                        RequestPtr request = std::make_shared<Request>(
                            nextRead, oldRead->getSize(), flags,
                            walker->requestorId);
                        if (nextRead == 0)
                            panic("wrong in nextline pre, nextRead can't be 0\n");
                        delete oldRead;
                        oldRead = nullptr;
                        read = new Packet(request, MemCmd::ReadReq);
                        read->allocate();

                        DPRINTF(PageTableWalker,
                                "nextline nextline_vaddr %#x "
                                "nextlineEntry.vaddr is %#x\n",
                                nextlineVaddr, nextlineEntry.vaddr);
                        DPRINTF(PageTableWalker,
                                "nextline level %d pte from %#x vaddr %#x "
                                "nextline_vaddr %#x\n",
                                nextlineLevel, nextRead, entry.vaddr, nextlineVaddr);
                        return fault;
                    } else {
                        DPRINTF(PageTableWalker,"no pre\n");
                    }
                }
            } else {
                DPRINTF(PageTableWalker, "Translated %#x -> %#x\n",
                        entry.vaddr, entry.paddr << PageShift |
                        (entry.vaddr & mask(entry.logBytes)));
            }
        }
        endWalk();
    } else if (nextline) {
        if (fault == NoFault) {
            Addr nextline_basic_vaddr = nextlineEntry.vaddr;
            for (int n_l2_i = 0; n_l2_i < l2tlbLineSize; n_l2_i++) {
                nextlineEntry.vaddr =
                    ((nextline_basic_vaddr >> ((nextlineEntry.level * LEVEL_BITS + PageShift + L2TLB_BLK_OFFSET))
                                                  << L2TLB_BLK_OFFSET) +
                     n_l2_i)
                    << ((nextlineEntry.level * LEVEL_BITS + PageShift));
                l2pte = read->getLE_l2tlb<uint64_t>(n_l2_i);
                nextlineEntry.paddr = l2pte.ppn;
                nextlineEntry.pte = l2pte;
                if (nextlineEntry.level == 0) {
                    walker->l2tlb->refillL2TLB(nextlineEntry.vaddr, nextlineEntry,
                                                nextlineLevel, L_L2L0, n_l2_i, false, direct);
                } else if (nextlineEntry.level == 1) {
                    panic("nextline level can't be 1\n");
                } else if (nextlineEntry.level == 2) {
                    panic("nextline level can't be 2\n");
                } else if (nextlineEntry.level == 3) {
                    panic("nextline level can't be 3\n");
                }

                DPRINTF(PageTableWalker, "nextline vaddr %#x paddr %#x pte %#x\n", nextlineEntry.vaddr,
                        nextlineEntry.paddr, nextlineEntry.pte);
            }
        } else {
            endWalk();
            return NoFault;
        }
        endWalk();
    } else {
        //If we didn't return, we're setting up another read.
        if (dataServiceWalk && level == 0) {
            // Keep the upper resource until its high-priority cache request
            // is accepted. LLPTW allocation belongs to that query's response.
            serviceHandoffReady = walker->clockEdge(Cycles(1));
            delete oldRead;
            read = nullptr;
            walker->dataService->wakeService();
            return fault;
        }
        if (!walker->reservePtwLevel(this, level)) {
            if (waitForPtwLevel(level, nextRead, oldRead->getSize(), flags)) {
                delete oldRead;
                oldRead = nullptr;
                read = nullptr;
                walker->retryPtwLevelBlockedStates();
                return fault;
            }
        }
        walker->retryPtwLevelBlockedStates();
        walker->retryPtwMissQueue();
        RequestPtr request = std::make_shared<Request>(
            nextRead, oldRead->getSize(), flags, walker->requestorId);
        if (nextRead == 0)
            panic("nextread can't be 0\n");
        DPRINTF(PageTableWalker, "oldread size %d\n", oldRead->getSize());

        delete oldRead;
        oldRead = nullptr;

        read = new Packet(request, MemCmd::ReadReq);
        read->allocate();

        DPRINTF(PageTableWalker, "Loading level%d PTE from %#x vaddr %#x\n",
                level, nextRead, entry.vaddr);
    }

    return fault;
}

void
Walker::WalkerState::endWalk()
{
    nextState = Ready;
    delete read;
    read = NULL;
    if (!walker->holdDataResponse(this))
        walker->releasePtwLevel(this);
}

bool
Walker::WalkerState::usePtwLevelLimit() const
{
    return timing && (translateMode == defaultmode ||
                      translateMode == twoStageMode) &&
           !fromPre && !fromBackPre &&
           mainReq && (!mainReq->isPrefetch() || walker->limitPrefetchPtw);
}

int
Walker::WalkerState::currentPtwResourceLevel() const
{
    if (translateMode == twoStageMode && inGstage)
        return twoStageLevel;
    return level;
}

bool
Walker::WalkerState::waitForPtwLevel(int target_level, Addr next_read,
                                     unsigned read_size,
                                     Request::Flags flags)
{
    if (!usePtwLevelLimit())
        return false;

    waitingForPtwLevel = true;
    blockedPtwLevel = target_level;
    blockedPtwRead = next_read;
    blockedPtwReadSize = read_size;
    blockedPtwFlags = flags;
    state = Waiting;
    nextState = Translate;
    DPRINTF(PageTableWalker,
            "PTW level%d busy, defer read %#lx for vaddr %#lx\n",
            target_level, next_read, mainReq->getVaddr());
    return true;
}

bool
Walker::WalkerState::deferPtwLevelRead(int target_level, Addr next_read,
                                       unsigned read_size,
                                       Request::Flags flags,
                                       PacketPtr old_read)
{
    if (walker->reservePtwLevel(this, target_level))
        return false;

    if (!waitForPtwLevel(target_level, next_read, read_size, flags))
        return false;

    PacketPtr pending_read = old_read;
    if (!pending_read && read && read->isResponse())
        pending_read = read;
    if (pending_read) {
        if (read == pending_read)
            read = nullptr;
        delete pending_read;
    }
    return true;
}

bool
Walker::WalkerState::retryBlockedPtwLevel()
{
    if (!waitingForPtwLevel)
        return false;

    if (!walker->ptwLevelAvailable(this, blockedPtwLevel))
        return false;
    if (!walker->reservePtwLevel(this, blockedPtwLevel))
        return false;

    panic_if(inflight != 0,
             "Blocked PTW state has in-flight packet when retried\n");
    if (!read) {
        panic_if(blockedPtwRead == 0,
                 "Blocked PTW read address should not be zero\n");
        RequestPtr request = std::make_shared<Request>(
            blockedPtwRead, blockedPtwReadSize, blockedPtwFlags,
            walker->requestorId);
        read = new Packet(request, MemCmd::ReadReq);
        read->allocate();
    }

    DPRINTF(PageTableWalker,
            "Resume blocked PTW level%d read %#lx for vaddr %#lx\n",
            blockedPtwLevel, read->getAddr(), mainReq->getVaddr());

    waitingForPtwLevel = false;
    blockedPtwLevel = -1;
    blockedPtwRead = 0;
    blockedPtwReadSize = 0;
    blockedPtwFlags = Request::PHYSICAL;
    sendPackets();
    return true;
}
Fault
Walker::WalkerState::endGstageWalk()
{
    endWalk();
    GstageFault = true;
    return pageFault(true, true);
}
Fault
Walker::WalkerState::startTwoStageWalkFromTLBNotInG(Addr ppn, Addr vaddr)
{
    Addr PgBase = ppn << 12;
    Addr pg_mask = 0;
    Fault fault = NoFault;
    Addr nextRead = 0;
    inGstage = false;

    if (twoStageLevel > 0) {
        pg_mask = ((1ULL << (12 + 9 * twoStageLevel)) - 1);
        if (((ppn << 12) & pg_mask) != 0) {
            // missaligned superpage
            warn("missaligned superpage vaddr %lx\n", entry.vaddr);
            fault = pageFault(true, false);
            endWalk();
            panic("address check wrong in from tlb ptw\n");
            return fault;
        }
        PgBase = (PgBase & ~pg_mask) | (gPaddr & pg_mask & ~PGMASK);
    }
    PgBase = PgBase | (gPaddr & PGMASK);
    vaddr_choose_flag = (PgBase & 0x3f) / 8;
    nextRead = (PgBase >> 6) << 6;
    gPaddr = nextRead;
    if ((gPaddr & ~H_VADDR_MASK(vsatp.mode)) != 0) {
        // this is a excep
        panic("address check wrong in from tlb ptw\n");
    }
    DPRINTF(PageTableWalkerTwoStage, "twoStageStepWalk gpaddr %lx vaddr %lx\n", gPaddr, entry.vaddr);
    gpaddrMode = 1;
    mainReq->setgPaddr(gPaddr);

    if (nextRead == 0)
        panic("nextread can't be 0\n");
    Request::Flags flags = Request::PHYSICAL;
    if (deferPtwLevelRead(level, nextRead, 64, flags, nullptr))
        return NoFault;

    RequestPtr request = std::make_shared<Request>(nextRead, 64, flags, walker->requestorId);
    DPRINTF(PageTableWalkerTwoStage, "twoStageStepWalk nextRead %lx vaddr %lx gpaddr %lx level %d twolevel %d\n",
            nextRead, entry.vaddr, gPaddr, level, twoStageLevel);
    read = new Packet(request, MemCmd::ReadReq);
    read->allocate();
    DPRINTF(PageTableWalker, "Loading level%d PTE from %#x vaddr %#x\n", level, nextRead, entry.vaddr);
    return NoFault;
}
Fault
Walker::WalkerState::startTwoStageWalkFromTLBInG(Addr ppn, Addr vaddr)
{
    // vaddr_choose = (gPaddr >> (twoStageLevel * LEVEL_BITS + PageShift)) & VADDR_CHOOSE_MASK;
    Addr nextRead = (ppn << PageShift) + (getGVPNi(hgatp.mode, gPaddr, twoStageLevel) * PTESIZE);
    Request::Flags flags = Request::PHYSICAL;
    nextRead = (nextRead >> 6) << 6;
    if (nextRead == 0)
        panic("nextread can't be 0\n");
    if (deferPtwLevelRead(twoStageLevel, nextRead, 64, flags, nullptr))
        return NoFault;

    RequestPtr request = std::make_shared<Request>(nextRead, 64, flags, walker->requestorId);
    read = new Packet(request, MemCmd::ReadReq);
    read->allocate();
    return NoFault;
}

Fault
Walker::WalkerState::startTwoStageWalk(Addr ppn, Addr vaddr)
{
    Addr shift = PageShift + LEVEL_BITS * twoStageLevel;
    Addr idx;
    inGstage = true;

    idx = (((gPaddr >> shift) & TWO_STAGE_L2_LEVEL_MASK) >> 3) << 3;
    if (hgatp.mode == AddrXlateMode::SV39 || hgatp.mode == AddrXlateMode::SV48) {
        Addr TwoLevelTopAddr = 0;
        if ((ppn & ~H_VADDR_MASK(hgatp.mode)) != 0) {
            // this is a excep
            panic("address check wrong in start ptw\n");
        }
        TwoLevelTopAddr = (hgatp.ppn << PageShift) + (idx * sizeof(PTE));

        Request::Flags flags = Request::PHYSICAL;
        RequestPtr request = std::make_shared<Request>(TwoLevelTopAddr, 64, flags, walker->requestorId);
        DPRINTF(PageTableWalkerTwoStage, "startTwoStageWalk: request_addr %#x, vaddr %#x, gpaddr %lx\n",
                TwoLevelTopAddr, vaddr, gPaddr);
        // DPRINTF(PageTableWalkerTwoStage, "twoStageStepWalk pte %lx vaddr %lx gpaddr %lx level %d twolevel %d\n",
        //         TwoLevelTopAddr, entry.vaddr, gPaddr, level, twoStageLevel);
        if (TwoLevelTopAddr == 0)
            panic("topAddr can't be 0\n");
        // DPRINTF(PageTableWalker, " sv39 size is %d\n", sizeof(PTE));

        if (deferPtwLevelRead(twoStageLevel, TwoLevelTopAddr, 64, flags, nullptr))
            return NoFault;

        read = new Packet(request, MemCmd::ReadReq);
        read->allocate();

    } else {
        panic("hgatp.mode != 8 or 9\n");
    }
    return NoFault;
}

Fault
Walker::WalkerState::setupWalk(Addr ppn, Addr vaddr, int f_level, bool from_l2tlb, bool open_nextline,
                               bool auto_open_nextline, bool from_forward_pre_req, bool from_back_pre_req)
{
    Addr topAddr;
    int top_level;
    if (translateMode == twoStageMode) {
        // A Bare VS stage is valid for the explicit G-only route below.
        panic_if(vsatp.mode == AddrXlateMode::BARE && !isVsatp0Mode,
                 "Bare VS stage without the G-only walk flag");
        top_level = PTW_TOP_LEVEL(vsatp.mode);
    } else {
        top_level = satp.mode == AddrXlateMode::SV48 ? 3: 2;
    }

    if (from_l2tlb){
        level = f_level;
    }
    else {
        level = top_level;
        if (mainReq && mainReq->get_level() != top_level)
            level = mainReq->get_level();
        if (isVsatp0Mode)
            level = 0;
    }

    Addr shift = PageShift + LEVEL_BITS * level;
    Addr idx_f = (vaddr >> shift) & LEVEL_MASK;
    Addr idx = (idx_f >> 3) << 3;
    Fault fault = NoFault;
    if (translateMode == twoStageMode) {
        nextline = false;
        autoNextlineSign = false;
        preHitInPtw = false;
        nextline = false;
        topAddr = (vsatp.ppn << PageShift) + (idx * sizeof(PTE));
        gPaddr = (vsatp.ppn << PageShift) + (idx_f * sizeof(PTE));
        if (mainReq->get_finish_gva() || mainReq->get_level() != top_level) {
            gPaddr = mainReq->getgPaddr();
        }
        if (isVsatp0Mode) {
            gPaddr = vaddr;
        }

        // DPRINTF(PageTableWalkerTwoStage, "twoStageStepWalk gpaddr %lx vaddr %lx level %d\n", gPaddr, vaddr, level);
        mainReq->setgPaddr(gPaddr);
        gpaddrMode = 0;
        nextlineLevelMask = LEVEL_MASK;
        nextlineShift = shift;
        tlbVaddr = vaddr;
        tlbppn = ppn;
        nextlineRead = 0;
        nextlineLevel = level;

        state = Translate;
        nextState = Ready;
        entry.vaddr = vaddr;
        entry.asid = vsatp.asid;
        entry.isSquashed = false;
        entry.used = false;
        entry.isPre = false;
        entry.fromForwardPreReq = false;
        entry.fromBackPreReq = false;
        entry.preSign = false;
        entry.vmid = hgatp.vmid;

        inl2Entry.vaddr = vaddr;
        inl2Entry.asid = vsatp.asid;
        inl2Entry.isSquashed = false;
        inl2Entry.used = false;
        inl2Entry.isPre = false;
        inl2Entry.fromForwardPreReq = false;
        inl2Entry.fromBackPreReq = false;
        inl2Entry.preSign = false;
        inl2Entry.vmid = hgatp.vmid;
        inl2Entry.paddr = 0;

        finishGVA = mainReq->get_finish_gva();
        level = mainReq->get_level();
        twoStageLevel = mainReq->get_two_stage_level();
        inGstage = mainReq->get_h_gstage();

        DPRINTF(PageTableWalker, "setupWalk for vaddr %#x: "
                "inGstage %d, level %d, twoStageLevel %d, finishGVA %d, gPaddr %#x\n",
                vaddr, inGstage, level, twoStageLevel, finishGVA, gPaddr);

        if (finishGVA){
            entry.pteVS = mainReq->get_pte();
            inl2Entry.pteVS = mainReq->get_pte();
            vsLeaf = StageLeaf(PTE(mainReq->get_pte()), mainReq->get_level());
        }
        if ((!isVsatp0Mode) && inGstage &&
            (twoStageLevel != PTW_TOP_LEVEL(hgatp.mode))) {
            fault = startTwoStageWalkFromTLBInG(mainReq->get_ppn(), vaddr);
        } else if ((!isVsatp0Mode) && (!inGstage) && (level != top_level)) {
            fault = startTwoStageWalkFromTLBNotInG(mainReq->get_ppn(), vaddr);
        } else if ((level == top_level) || (isVsatp0Mode)) {
            fault = startTwoStageWalk(gPaddr, vaddr);
        } else {
            fault = startTwoStageWalk(gPaddr, vaddr);
        }
        if (fault != NoFault) {
            endWalk();
            return fault;
        }
    } else {
        DPRINTF(PageTableWalker, "setupWalk: ppn %#x, vaddr %#x, level %d\n", ppn, vaddr, level);

        vaddr = VADDR_SEXT(satp.mode, vaddr);
        twoStageLevel = 0;

        nextline = false;
        openNextline = open_nextline;
        autoNextlineSign = auto_open_nextline;
        preHitInPtw = false;

        if (from_l2tlb) {
            topAddr = (ppn << PageShift) + (idx * sizeof(PTE));
            nextlineLevelMask = LEVEL_MASK;
            nextlineShift = shift;
            tlbVaddr = vaddr;
            tlbppn = ppn;
            nextlineRead = topAddr;
            nextlineLevel = level;
        } else {
            topAddr = (satp.ppn << PageShift) + (idx * sizeof(PTE));
            nextlineLevelMask = LEVEL_MASK;
            nextlineShift = shift;
            tlbVaddr = vaddr;
            tlbppn = satp.ppn;
            nextlineRead = topAddr;
            nextlineLevel = level;
        }

        DPRINTF(PageTableWalker,
                "Performing table walk for address %#x shift %d idx_f %#x ppn %#x "
                "satp.ppn %#x\n",
                vaddr, shift, idx_f, ppn, satp.ppn);
        DPRINTF(PageTableWalker, "Loading level%d PTE from %#x idx %#x idx_shift %#x vaddr %#x\n", level, topAddr, idx,
                idx << shift, vaddr);

        state = Translate;
        nextState = Ready;
        entry.vaddr = vaddr;
        entry.asid = satp.asid;
        entry.isSquashed = false;
        entry.used = false;
        entry.isPre = false;
        entry.fromForwardPreReq = from_forward_pre_req;
        entry.fromBackPreReq = from_back_pre_req;
        entry.preSign = false;


        nextlineEntry.vaddr = vaddr;
        nextlineEntry.asid = satp.asid;
        nextlineEntry.isSquashed = false;
        nextlineEntry.used = false;
        nextlineEntry.isPre = true;
        nextlineEntry.fromBackPreReq = from_back_pre_req;
        nextlineEntry.preSign = false;

        inl2Entry.asid = satp.asid;
        inl2Entry.isSquashed = false;
        inl2Entry.used = false;
        inl2Entry.isPre = false;
        inl2Entry.fromBackPreReq = from_back_pre_req;
        inl2Entry.preSign = false;
        finishDefaultTranslate = false;
        if (walker->internalDataService(requestors.front().translation)) {
            entry.isPre = true;
            inl2Entry.isPre = true;
        }
        Request::Flags flags = Request::PHYSICAL;
        RequestPtr request = std::make_shared<Request>(topAddr, 64, flags, walker->requestorId);
        if (topAddr == 0)
            panic("topAddr can't be 0\n");
        DPRINTF(PageTableWalker, " pte size is %d\n", sizeof(PTE));

        read = new Packet(request, MemCmd::ReadReq);
        read->allocate();
    }
    return NoFault;
}

bool
Walker::WalkerState::recvPacket(PacketPtr pkt)
{
    assert(pkt->isResponse());
    assert(inflight);
    assert(state == Waiting);
    inflight--;

    Addr l2vpn_0 = 0;
    int squashed_num = 0;
    int request_num = 0;

    if (requestors.size() == 0) {
        // if were were squashed, return true once inflight is zero and
        // this WalkerState will be freed there.
        DPRINTF(PageTableWalker,
                "%#lx (pc=%#lx) has been previously squashed, inflight=%u\n",
                mainReq->getVaddr(), mainReq->getPC(), inflight);
        return (inflight == 0);
    }
    if (resultStale || (dataServiceWalk && serviceEpoch !=
            walker->dataService->currentEpoch()) ||
        !source->translationContextValid(
            walkContext, requestors.front().tc, mainReq, mode)) {
        DPRINTF(PageTableWalker2, "Discard stale walk for %s vaddr %#x\n",
                source->name(), mainReq->getVaddr());
        resultStale = true;
        delete pkt;
        delete read;
        read = nullptr;
        for (auto *write : writes)
            delete write;
        writes.clear();
        waitingForPtwLevel = false;
        return inflight == 0;
    }
    if (pkt->isRead()) {
        // should not have a pending read it we also had one outstanding
        assert(!read);

        // @todo someone should pay for this
        pkt->headerDelay = pkt->payloadDelay = 0;

        state = nextState;
        nextState = Ready;
        PacketPtr write = NULL;
        read = pkt;
        if ((translateMode == twoStageMode) && (inGstage)) {
            DPRINTF(PageTableWalker, "recvPacket in twoStageMode: Gstage.\n");
            mainFault = twoStageStepWalk(write);
        } else if ((translateMode == twoStageMode) && (!inGstage)) {
            DPRINTF(PageTableWalker, "recvPacket in twoStageMode: VSstage.\n");
            mainFault = twoStageWalk(write);
        } else {
            DPRINTF(PageTableWalker, "recvPacket in defaultMode.\n");
            mainFault = stepWalk(write);
        }
        state = Waiting;
        assert(mainFault == NoFault || read == NULL);
        if (write) {
            writes.push_back(write);
        }
        if (dataServiceWalk && read)
            serviceSendReady = walker->clockEdge(Cycles(2));
        sendPackets();
    } else {
        if (pkt->isError() && mainFault == NoFault)
        {
            if (pkt->req->hasVaddr()) {
                mainFault = walker->pmp->createAddrfault(
                    pkt->req->getVaddr(), mode);
            } else {
                mainFault = walker->pmp->createAddrfault(entry.vaddr, mode);
            }
        }
        DPRINTF(PageTableWalker, "pkt->isError && NOfault\n");

        delete pkt;

        sendPackets();
    }
    if (waitingForPtwLevel || serviceHandoffReady != MaxTick)
        return false;

    if ((inflight == 0 && read == NULL && writes.size() == 0) && (translateMode == twoStageMode)) {
        state = Ready;
        nextState = Waiting;
        if (resultStale)
            return true;
        for (const auto &r : requestors) {
            if (!source->translationContextValid(
                    walkContext, r.tc, r.req, mode)) {
                resultStale = true;
                return true;
            }
        }
        finishing = true;
        bool refilled = false;
        for (auto &r : requestors) {
            if (mainFault == NoFault) {
                Addr vaddr = r.req->getVaddr();
                Addr paddr = entry.paddr << PageShift | (vaddr & mask(entry.logBytes));
                r.req->setPaddr(paddr);
                walker->pma->check(r.req);
                Fault requestFault = walker->pmp->pmpCheck(r.req, mode, pmode, r.tc);
                if (requestFault != NoFault) {
                    r.translation->finish(requestFault, r.req, r.tc, mode);
                    continue;
                }
                if (!refilled && !functional) {
                    source->insert(entry.vaddr, entry, false,
                                        isVsatp0Mode ? gstage : allstage);
                    refilled = true;
                }
                r.translation->finish(mainFault, r.req, r.tc, mode);
            }
            else{
                r.fault = pageFaultOnRequestor(r, GstageFault);
                r.translation->finish(r.fault, r.req, r.tc, mode);
                DPRINTF(PageTableWalkerTwoStage, "translate fault vaddr %lx\n", mainReq->getVaddr());
            }
        }
        return true;
    }
    if ((inflight == 0 && read == NULL && writes.size() == 0) &&
        (!nextline)) {
        state = Ready;
        nextState = Waiting;
        //int flag_squashed =0;
        DPRINTF(PageTableWalker3,
                " !next_line All ops finished for table walk of %#lx "
                "(pc=%#lx), requestor "
                "size: %lu\n",
                mainReq->getVaddr(), mainReq->getPC(), requestors.size());
        DPRINTF(PageTableWalker3,
                "!nextline finished ptw for %#x finished Dec is %d\n",
                (mainReq->getVaddr() >> 12) << 12,
                (mainReq->getVaddr() >> 12) << 12);
        for (auto &r : requestors) {
            if ((!r.fromForwardPreReq) && (!r.fromBackPreReq)) {
                if (mainFault == NoFault) {
                    /*
                     * Finish the translation. Now that we know the right entry
                     * is in the TLB, this should work with no memory accesses.
                     * There could be new faults unrelated to the table walk
                     * like permissions violations, so we'll need the return
                     * value as well.
                     */
                    Addr vaddr = r.req->getVaddr();
                    vaddr = VADDR_SEXT(satp.mode, vaddr);

                    if (r.translation->squashed()) {
                        squashed_num++;
                    }
                    request_num++;
                    Addr paddr = deferredFilteredRefill ?
                        source->getEntryPaddr(&*deferredFilteredRefill, vaddr) :
                        source->translateWithTLB(vaddr, satp.asid, mode, direct);
                    r.req->setPaddr(paddr);
                    walker->pma->check(r.req);

                    // Check PMP per requestor so a single fault cannot taint
                    // sibling requestors or leak the completed walker state.
                    Fault requestFault =
                        walker->pmp->pmpCheck(r.req, mode, pmode, r.tc);
                    if (requestFault != NoFault) {
                        if (entry.fromForwardPreReq || entry.fromBackPreReq) {
                            warn("tlb-req paddr overflow "
                                "vaddr: %lx paddr: %lx\n", vaddr, paddr);
                        } else {
                            warn("paddr overflow "
                                "vaddr: %lx paddr: %lx\n", vaddr, paddr);
                        }
                        if (r.translation != nullptr) {
                            r.translation->finish(
                                requestFault, r.req, r.tc, mode);
                        }
                        continue;
                    }
                    // Let the CPU continue.
                    DPRINTF(PageTableWalker,
                            "Finished walk for %#lx (pc=%#lx) Paddr %#x\n",
                            r.req->getVaddr(), r.req->getPC(), paddr);
                    if (r.translation != nullptr) {
                        r.translation->finish(NoFault, r.req, r.tc, mode);
                    }
                } else {
                    // There was a fault during the walk. Let the CPU know.
                    DPRINTF(PageTableWalker,
                            "Finished fault walk for %#lx (pc=%#lx)\n",
                            r.req->getVaddr(), r.req->getPC());
                    // recreate the fault to ensure that the faulting address matches
                    r.fault = pageFaultOnRequestor(r, false);
                    r.translation->finish(r.fault, r.req, r.tc, mode);
                }

            } else {
                DPRINTF(PageTableWalker,
                        "the req from pre Finished walk for %#lx (pc=%#lx)\n",
                        r.req->getVaddr(), r.req->getPC());
            }
        }
        DPRINTF(PageTableWalker, "finish all walk return true\n");
        return true;
    }
    if (nextline) {
        if ((inflight == 0 && read == NULL && writes.size() == 0)) {
            DPRINTF(PageTableWalker,
                    "next_line All ops finished for table walk of %#lx (pc=%#lx), requestor size: %lu\n",
                    mainReq->getVaddr(), mainReq->getPC(), requestors.size());
            DPRINTF(PageTableWalker, "finished ptw for %#x finished Dec is %d\n", (mainReq->getVaddr() >> 12) << 12,
                    (mainReq->getVaddr() >> 12) << 12);
            state = Ready;
            nextState = Waiting;
            return true;
        } else {
            if (deferredFilteredRefill)
                finishing = true;
            for (auto &r : requestors) {
                if (!r.translation)
                    continue;
                if (r.fromForwardPreReq != r.req->get_forward_pre_tlb()) {
                    panic( "wrong pref vaddr %lx prevaddr %lx\n", r.req->getVaddr(),r.req->getForwardPreVaddr());
                }
                if (mainFault == NoFault) {
                    /*
                     * Finish the translation. Now that we know the right entry
                     * is in the TLB, this should work with no memory accesses.
                     * There could be new faults unrelated to the table walk
                     * like permissions violations, so we'll need the return
                     * value as well.
                     */
                    Addr vaddr = r.req->getVaddr();
                    vaddr = VADDR_SEXT(satp.mode, vaddr);
                    if (r.translation->squashed()) {
                        squashed_num++;
                    }
                    request_num++;
                    Addr paddr = deferredFilteredRefill ?
                        source->getEntryPaddr(&*deferredFilteredRefill, vaddr) :
                        source->translateWithTLB(vaddr, satp.asid, mode, direct);
                    r.req->setPaddr(paddr);
                    walker->pma->check(r.req);

                    // Check PMP per requestor and propagate faults cleanly
                    // even when nextline pre-read is active (e.g. wrong-path
                    // FDIP prefetch to a PMP-denied physical range).
                    Fault requestFault =
                        walker->pmp->pmpCheck(r.req, mode, pmode, r.tc);

                    // Let the CPU continue.
                    DPRINTF(PageTableWalker,
                            "Finished walk for %#lx (pc=%#lx), requestors size: %lu, ws: %p\n",
                            r.req->getVaddr(), r.req->getPC(), requestors.size(), this);

                    if (r.translation != nullptr) {
                        auto *translation = r.translation;
                        if (deferredFilteredRefill)
                            r.translation = nullptr;
                        translation->finish(requestFault, r.req, r.tc, mode);
                    }
                } else {
                    // There was a fault during the walk. Let the CPU know.
                    DPRINTF(PageTableWalker,
                            "Finished fault walk for %#lx (pc=%#lx), requestors size: %lu\n",
                            r.req->getVaddr(), r.req->getPC(), requestors.size());

                    // recreate the fault to ensure that the faulting address matches
                    r.fault = pageFaultOnRequestor(r, false);
                    auto *translation = r.translation;
                    if (deferredFilteredRefill)
                        r.translation = nullptr;
                    translation->finish(r.fault, r.req, r.tc, mode);
                }
            }
        }
    }
    return false;
}

void
Walker::WalkerState::sendPackets()
{
    if (dataServiceWalk && walker->indexedDataSlots() &&
        walker->memoryGrant != this)
        return;
    if (dataServiceWalk && serviceSendReady > curTick())
        return;
    if (waitingForPtwLevel)
        return;

    //If we're already waiting for the port to become available, just return.
    if (retrying)
        return;

    //Reads always have priority
    if (read) {
        PacketPtr pkt = read;
        read = NULL;
        inflight++;
        if (!walker->sendTiming(this, pkt)) {
            retrying = true;
            read = pkt;
            DPRINTF(PageTableWalker, "Port busy, defer read %#lx\n", read->getAddr());
            inflight--;
            return;
        } else {
            DPRINTF(PageTableWalker, "Send read %#lx\n", pkt->getAddr());
        }
    }

    //Send off as many of the writes as we can.
    while (writes.size()) {
        PacketPtr write = writes.back();
        writes.pop_back();
        inflight++;
        if (!walker->sendTiming(this, write)) {
            retrying = true;
            writes.push_back(write);
            DPRINTF(PageTableWalker, "Port busy, defer write %#lx\n", write->getAddr());
            inflight--;
            return;
        } else {
            DPRINTF(PageTableWalker, "Send write %#lx\n", write->getAddr());
        }
    }
}

unsigned
Walker::WalkerState::numInflight() const
{
    return inflight;
}

bool
Walker::WalkerState::isRetrying()
{
    return retrying;
}

bool
Walker::WalkerState::isTiming()
{
    return timing;
}

bool
Walker::WalkerState::wasStarted()
{
    return started;
}

void
Walker::WalkerState::retry()
{
    retrying = false;
    DPRINTF(PageTableWalker, "Start retry\n");
    sendPackets();
}

Fault
Walker::WalkerState::pageFaultOnRequestor(RequestorState &r, bool G)
{
    Addr gpaddr = mainReq->getgPaddr();
    Addr page_start = (entry.vaddr >> PageShift) << PageShift;
    const bool target_gpa_fault = G && (finishGVA || isVsatp0Mode);
    if (target_gpa_fault) {
        Addr vaddr = r.req->getVaddr();
        if (r.req->isInstFetch()) {
            const Addr pc = r.req->getPC();
            vaddr = pc < page_start ? page_start : pc;
        }
        const Addr page_offset_mask = mask(PageShift);
        gpaddr = (gpaddr & ~page_offset_mask) |
                 (vaddr & page_offset_mask);
    }
    if (r.req->isInstFetch()) {
        if (r.req->getPC() < page_start) {
            // expected: instruction crosses the page boundary
            if (!r.req->getPC() + 4 >= entry.vaddr) {
                warn("Unexepected fetch page fault: PC: %#x, Page: %#x\n", r.req->getPC(), entry.vaddr);
            }
            return source->createPagefault(page_start, gpaddr, mode, G);
        } else {
            return source->createPagefault(r.req->getPC(), gpaddr, mode, G);
        }
    } else {
        return source->createPagefault(r.req->getVaddr(), gpaddr, mode, G);
    }
}

Addr
Walker::WalkerState::getGVPNi(Addr vaddr, int level)
{
    warn("use new getGVPNi, this function is only used for sv39.");
    if (level == 2)
        return vaddr >> VpniShift(level) & TWO_STAGE_L2_LEVEL_MASK;
    else
        return vaddr >> VpniShift(level) & VPN_MASK;
}

Addr
Walker::WalkerState::getGVPNi(uint8_t addrXlateMode, Addr vaddr, int level)
{
    if ((addrXlateMode == AddrXlateMode::SV48 && level == 3) ||
        (addrXlateMode == AddrXlateMode::SV39 && level == 2))
        return vaddr >> VpniShift(level) & TWO_STAGE_L2_LEVEL_MASK;
    else
        return vaddr >> VpniShift(level) & VPN_MASK;
}


Addr
Walker::WalkerState::VpniShift(int level)
{
    return PGSHFT + LEVEL_BITS * level;
}

Fault
Walker::WalkerState::pageFault(bool present,bool G)
{
    bool found_main = false;
    for (auto &r: requestors) {
        DPRINTF(PageTableWalker, "Mark page fault for req %#lx (pc=%#lx).\n",
                r.req->getVaddr(), r.req->getPC());
        auto _fault = pageFaultOnRequestor(r, G);
        if (r.req->getVaddr() == mainReq->getVaddr()) {
            mainFault = _fault;
            found_main = true;
        } else {
            DPRINTF(PageTableWalker, "req addr: %#lx main addr: %#lx\n",
                    r.req->getVaddr(), mainReq->getVaddr());
        }
    }
    assert(found_main);
    return mainFault;
}

} // namespace RiscvISA
} // namespace gem5
