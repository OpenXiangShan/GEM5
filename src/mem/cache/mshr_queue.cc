/*
 * Copyright (c) 2012-2013, 2015-2016, 2018 ARM Limited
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
 * Copyright (c) 2003-2005 The Regents of The University of Michigan
 * All rights reserved.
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

/** @file
 * Definition of MSHRQueue class functions.
 */

#include "mem/cache/mshr_queue.hh"

#include <cassert>

#include "debug/MSHR.hh"
#include "mem/cache/mshr.hh"
#include "sim/cur_tick.hh"

namespace gem5
{

MSHRQueue::MSHRQueue(const std::string &_label,
                     int num_entries, int reserve,
                     int demand_reserve, std::string cache_name,
                     unsigned demand_limit)
    : Queue<MSHR>(_label, num_entries, reserve, cache_name + ".mshr_queue"),
      demandReserve(demand_reserve), demandLimit(demand_limit),
      occupancyStartTick(curTick()),
      occupancyLastUpdate(curTick()),
      occupancyEntryTicks(0)
{}

ContextID
MSHRQueue::demandContext(const Packet *pkt) const
{
    // LL/SC and AMO requests are absent from MemCmd::isDemand().
    if (demandLimit && pkt->req->hasContextId() &&
        (pkt->isDemand() || pkt->isLLSC() || pkt->cmd == MemCmd::SwapReq)) {
        return pkt->req->contextId();
    }
    return InvalidContextID;
}

bool
MSHRQueue::demandQuotaFull(const Packet *pkt) const
{
    const auto context = demandContext(pkt);
    if (context == InvalidContextID) {
        return false;
    }
    const auto it = demandCredits.find(context);
    return it != demandCredits.end() && it->second >= demandLimit;
}

ContextID
MSHRQueue::takeDemandCredit(MSHR *mshr)
{
    const auto context = mshr->allocationContext;
    mshr->allocationContext = InvalidContextID;
    return context;
}

void
MSHRQueue::releaseDemandCredit(ContextID context)
{
    if (context != InvalidContextID) {
        auto &used = demandCredits.at(context);
        assert(used > 0);
        --used;
    }
}

void
MSHRQueue::updateOccupancyStats(Tick now)
{
    if (now > occupancyLastUpdate) {
        occupancyEntryTicks +=
            static_cast<Counter>(allocated) *
            static_cast<Counter>(now - occupancyLastUpdate);
    }
    occupancyLastUpdate = now;
}

MSHR *
MSHRQueue::allocate(Addr blk_addr, unsigned blk_size, PacketPtr pkt,
                    Tick when_ready, Counter order, bool alloc_on_fill)
{
    assert(!freeList.empty());
    MSHR *mshr = freeList.front();
    assert(mshr->getNumTargets() == 0);
    freeList.pop_front();

    DPRINTF(MSHR, "Allocating new MSHR. Number in use will be %lu/%lu\n",
            allocatedList.size() + 1, numEntries);

    updateOccupancyStats(curTick());
    mshr->allocate(blk_addr, blk_size, pkt, when_ready, order, alloc_on_fill);
    mshr->allocationContext = demandContext(pkt);
    if (mshr->allocationContext != InvalidContextID) {
        auto &used = demandCredits[mshr->allocationContext];
        assert(used < demandLimit);
        ++used;
    }
    mshr->allocIter = allocatedList.insert(allocatedList.end(), mshr);
    mshr->readyIter = addToReadyList(mshr);

    allocated += 1;
    return mshr;
}

void
MSHRQueue::deallocate(MSHR* mshr)
{

    DPRINTF(MSHR, "Deallocating all targets: %s", mshr->print());
    updateOccupancyStats(curTick());
    // A refill may already have taken the credit for delayed release.
    releaseDemandCredit(takeDemandCredit(mshr));
    Queue<MSHR>::deallocate(mshr);
    DPRINTF(MSHR, "MSHR deallocated. Number in use: %lu/%lu\n",
            allocatedList.size(), numEntries);
}

void
MSHRQueue::resetOccupancyStats(Tick now)
{
    occupancyStartTick = now;
    occupancyLastUpdate = now;
    occupancyEntryTicks = 0;
}

Counter
MSHRQueue::getOccupancyEntryTicks(Tick now) const
{
    Counter total = occupancyEntryTicks;
    if (now > occupancyLastUpdate) {
        total += static_cast<Counter>(allocated) *
            static_cast<Counter>(now - occupancyLastUpdate);
    }
    return total;
}

Tick
MSHRQueue::getOccupancyElapsedTicks(Tick now) const
{
    return now > occupancyStartTick ? now - occupancyStartTick : 0;
}


void
MSHRQueue::moveToFront(MSHR *mshr)
{
    if (!mshr->inService) {
        assert(mshr == *(mshr->readyIter));
        readyList.erase(mshr->readyIter);
        mshr->readyIter = readyList.insert(readyList.begin(), mshr);
    }
}

void
MSHRQueue::delay(MSHR *mshr, Tick delay_ticks)
{
    mshr->delay(delay_ticks);
    auto it = std::find_if(mshr->readyIter, readyList.end(),
                            [mshr] (const MSHR* _mshr) {
                                return mshr->readyTime >= _mshr->readyTime;
                            });
    readyList.splice(it, readyList, mshr->readyIter);
}

MSHR *
MSHRQueue::getNext(bool demand_first) const
{
    MSHR *oldest = Queue<MSHR>::getNext();
    if (!demand_first || !oldest || oldest->hasFromDemand() ||
        demandPasses == MaxDemandPasses) {
        return oldest;
    }
    for (auto it = readyList.begin(); it != readyList.end(); ++it) {
        MSHR *entry = *it;
        if (entry->readyTime > curTick()) {
            break;
        }
        if (!entry->hasFromDemand()) {
            continue;
        }
        bool conflicts_earlier = false;
        for (auto prev = readyList.begin(); prev != it; ++prev) {
            if (entry->conflictAddr(*prev)) {
                conflicts_earlier = true;
                break;
            }
        }
        if (!conflicts_earlier) {
            return entry;
        }
    }
    return oldest;
}

void
MSHRQueue::markInService(MSHR *mshr, bool pending_modified_resp)
{
    // Capture bypass status before removing mshr from readyList.
    if (mshr == Queue<MSHR>::getNext() || !mshr->hasFromDemand()) {
        demandPasses = 0;
    } else if (demandPasses < MaxDemandPasses) {
        ++demandPasses;
    }
    mshr->markInService(pending_modified_resp);
    readyList.erase(mshr->readyIter);
    _numInService += 1;
}

void
MSHRQueue::markPending(MSHR *mshr)
{
    assert(mshr->inService);
    mshr->inService = false;
    --_numInService;
    /**
     * @ todo might want to add rerequests to front of pending list for
     * performance.
     */
    mshr->readyIter = addToReadyList(mshr);
}

bool
MSHRQueue::forceDeallocateTarget(MSHR *mshr)
{
    bool was_full = isFull();
    assert(mshr->hasTargets());
    // Pop the prefetch off of the target list
    mshr->popTarget();
    // Delete mshr if no remaining targets
    if (!mshr->hasTargets() && !mshr->promoteDeferredTargets()) {
        deallocate(mshr);
    }

    // Notify if MSHR queue no longer full
    return was_full && !isFull();
}

} // namespace gem5
