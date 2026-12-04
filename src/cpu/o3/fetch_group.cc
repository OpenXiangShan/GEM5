// Copyright (c) 2026 Beijing Institute of Open Source Chip (BOSC)
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>

#include "arch/riscv/faults.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/fetch.hh"
#include "debug/DecoupleBP.hh"
#include "sim/system.hh"

namespace gem5::o3
{

bool
Fetch::useFetchGroups() const
{
    return enableTwoFetch && !isTraceMode();
}

void
Fetch::resolveTwoFetchIcache()
{
    fatal_if(!icachePort.isConnected(), "Two fetch requires a connected instruction port");
    twoFetchIcache = BaseCache::fromCpuSidePort(icachePort.getPeer());
    fatal_if(!twoFetchIcache || !twoFetchIcache->supportsICacheBanks(),
             "Two fetch requires a directly connected classic read-only 64B L1 ICache");
}

void
Fetch::retryIcacheTag(PacketPtr pkt)
{
    if (useFetchGroups() && pkt->icacheTagPortRejected && !icacheTagRetry->scheduled())
        cpu->schedule(*icacheTagRetry, twoFetchIcache->clockEdge(Cycles(1)));
}

void
Fetch::clearFetchGroup()
{
    if (!fetchGroup)
        return;
    if (icacheTagRetry->scheduled())
        cpu->deschedule(*icacheTagRetry);
    // Only unsent and completed packets are ours. Resetting the request table
    // makes late translations and memory-owned responses fail identity checks.
    for (auto *pkt : retryPkt)
        delete pkt;
    retryPkt.clear();
    cacheBlocked = false;
    for (auto *pkt : threads[0].cacheReq.packets)
        delete pkt;
    threads[0].cacheReq.reset();
    fetchGroup.reset();
}

void
Fetch::rejectGroupPair(two_fetch::Reject reason)
{
    ++fetchStats.twoFetchRejected[static_cast<unsigned>(reason)];
    DPRINTF(DecoupleBP, "TwoFetch pair rejected: reason=%u\n", static_cast<unsigned>(reason));
}

bool
Fetch::startFetchGroup(ThreadID tid)
{
    using two_fetch::Reject;
    assert(!fetchGroup && tid == 0);
    const auto first = dbpbtb->ftqFetchBlock(tid);
    if (two_fetch::controlAlreadyPassed(first.taken, first.controlPC, threads[tid].fetchpc->instAddr())) {
        dbpbtb->nonControlSquash(first.ftqId, *threads[tid].fetchpc, 0, tid, 0);
        threads[tid].cacheReq.reset();
        threads[tid].valid = false;
        return true;
    }
    const auto end0 =
        two_fetch::effectiveEnd(first.startPC, first.endPC, first.taken, first.controlPC, first.controlSize);
    // Cross-page windows retain the legacy single-block/exception behavior.
    if (!end0 || (first.startPC >> 12) != ((*end0 - 1) >> 12)) {
        rejectGroupPair(end0 ? Reject::CrossPage : Reject::Range);
        return false;
    }

    auto &requests = threads[tid].cacheReq;
    requests.reset();
    fetchGroup = std::make_unique<FetchGroup>();
    auto &group = *fetchGroup;
    group.generation = ++groupGeneration;
    group.blocks[0] = first;
    group.ends[0] = *end0;
    ++fetchStats.twoFetchAttempts;
    if (dbpbtb->ftqHasNext(tid)) {
        const auto second = dbpbtb->ftqFetchBlock(tid, 1);
        const auto end1 =
            two_fetch::effectiveEnd(second.startPC, second.endPC, second.taken, second.controlPC, second.controlSize);
        const auto reason = end1 ? two_fetch::canPair(first.startPC, *end0, first.taken ? first.target : first.endPC,
                                                      second.startPC, *end1, twoFetchMaxBytes)
                                 : Reject::Range;
        if (reason == Reject::None) {
            group.blocks[1] = second;
            group.ends[1] = *end1;
            group.count = 2;
        } else {
            rejectGroupPair(reason);
        }
    } else {
        rejectGroupPair(Reject::NoNext);
    }

    // Reuse each virtual line read without reducing either block's byte budget.
    for (unsigned block = 0; block < group.count; ++block) {
        for (Addr pc = group.blocks[block].startPC; pc < group.ends[block];) {
            const Addr end = std::min(group.ends[block], (pc & ~Addr(63)) + 64);
            auto it = std::find_if(requests.requests.begin(), requests.requests.end(),
                                   [pc](const auto &req) { return (req->getVaddr() >> 6) == (pc >> 6); });
            if (it == requests.requests.end()) {
                auto req = std::make_shared<Request>(pc, end - pc, Request::INST_FETCH, cpu->instRequestorId(),
                                                     first.startPC, cpu->thread[tid]->contextId());
                req->taskId(cpu->taskId());
                requests.addRequest(req);
                group.blockMasks.push_back(1U << block);
            } else {
                const Addr begin = std::min(pc, (*it)->getVaddr());
                const Addr merged_end = std::max(end, (*it)->getVaddr() + (*it)->getSize());
                (*it)->setVirt(begin, merged_end - begin, Request::INST_FETCH, cpu->instRequestorId(), first.startPC);
                (*it)->setContext(cpu->thread[tid]->contextId());
                group.blockMasks[it - requests.requests.begin()] |= 1U << block;
            }
            pc = end;
        }
    }
    assert(requests.requests.size() <= 4);
    groupLineRequestsCreated += requests.requests.size();
    requests.requestStatus.assign(requests.requests.size(), TlbWait);
    setThreadStatus(tid, WaitingCache);
    threads[tid].valid = false;
    const auto generation = group.generation;
    const auto count = requests.requests.size();
    for (unsigned i = 0; i < count; ++i) {
        if (!fetchGroup || fetchGroup->generation != generation)
            break;
        translateGroupFragment(i);
    }
    return true;
}

void
Fetch::translateGroupFragment(unsigned index)
{
    const auto request = threads[0].cacheReq.requests[index];
    threads[0].cacheReq.updateRequestStatus(index, TlbWait);
    cpu->mmu->translateTiming(request, cpu->thread[0]->getTC(), new FetchTranslation(this), BaseMMU::Execute);
}

void
Fetch::finishGroupTranslation(unsigned index, const Fault &fault)
{
    auto &requests = threads[0].cacheReq;
    requests.faults[index] = fault;
    requests.updateRequestStatus(index, fault == NoFault ? CacheReady : AccessFailed);
    if (fetchGroup->finalized && fault == NoFault) {
        const auto &req = requests.requests[index];
        if (!cpu->system->isMemAddr(req->getPaddr())) {
            requests.faults[index] =
                std::make_shared<RiscvISA::AddressFault>(req->getVaddr(), 0, RiscvISA::INST_ACCESS);
            requests.updateRequestStatus(index, AccessFailed);
        } else if (req->isUncacheable() || req->isStrictlyOrdered()) {
            const Addr start = fetchGroup->blocks[fetchGroup->current].startPC;
            clearFetchGroup();
            threads[0].valid = false;
            fetchCacheLine(start, 0, threads[0].fetchpc->instAddr());
            return;
        }
    }
    if (std::find(requests.requestStatus.begin(), requests.requestStatus.end(), TlbWait) !=
        requests.requestStatus.end())
        return;
    if (!fetchGroup->finalized)
        finalizeFetchGroup();
    else
        sendGroupPackets();
}

void
Fetch::finalizeFetchGroup()
{
    auto &group = *fetchGroup;
    auto &requests = threads[0].cacheReq;
    // Probe only once all translations succeed, before any timing send.
    for (unsigned i = 0; i < requests.requests.size(); ++i) {
        const auto &req = requests.requests[i];
        if (requests.faults[i] != NoFault || req->isUncacheable() || req->isStrictlyOrdered() ||
            !cpu->system->isMemAddr(req->getPaddr())) {
            const Addr start = group.blocks[0].startPC;
            rejectGroupPair(two_fetch::Reject::Exception);
            clearFetchGroup();
            fetchCacheLine(start, 0, threads[0].fetchpc->instAddr());
            return;
        }
    }

    if (group.count == 2) {
        std::array<std::vector<icache_banks::ReadRange>, 2> ranges;
        for (unsigned b = 0; b < 2; ++b) {
            for (unsigned i = 0; i < requests.requests.size(); ++i) {
                if (!(group.blockMasks[i] & (1U << b)))
                    continue;
                const auto &req = requests.requests[i];
                const Addr begin = std::max(group.blocks[b].startPC, req->getVaddr());
                const Addr end = std::min(group.ends[b], req->getVaddr() + req->getSize());
                ranges[b].push_back(
                    {begin, req->getPaddr() + begin - req->getVaddr(), unsigned(end - begin), req->isSecure()});
            }
        }
        if (twoFetchIcache->icacheDataConflict(ranges)) {
            rejectGroupPair(two_fetch::Reject::Bank);
            group.count = 1;
            CacheRequest retained;
            for (unsigned i = 0; i < requests.requests.size(); ++i) {
                if (!(group.blockMasks[i] & 1))
                    continue;
                const auto &req = requests.requests[i];
                const Addr begin = std::max(group.blocks[0].startPC, req->getVaddr());
                const Addr end = std::min(group.ends[0], req->getVaddr() + req->getSize());
                const Addr pa = req->getPaddr() + begin - req->getVaddr();
                const auto flags = req->getFlags();
                req->setVirt(begin, end - begin, flags, cpu->instRequestorId(), group.blocks[0].startPC);
                req->setContext(cpu->thread[0]->contextId());
                req->setPaddr(pa);
                retained.addRequest(req);
                retained.requestStatus.back() = CacheReady;
                retained.teaPsv.back() = requests.teaPsv[i];
            }
            requests = std::move(retained);
            group.blockMasks.assign(requests.requests.size(), 1);
        }
    }
    group.finalized = true;
    DPRINTF(DecoupleBP, "TwoFetch group %lu: blocks=%u FTQ=%lu/%lu ranges=[%#lx,%#lx)/[%#lx,%#lx)\n", group.generation,
            group.count, group.blocks[0].ftqId, group.blocks[1].ftqId, group.blocks[0].startPC, group.ends[0],
            group.blocks[1].startPC, group.ends[1]);
    sendGroupPackets();
}

void
Fetch::sendGroupPackets()
{
    if (!fetchGroup || !fetchGroup->finalized || cacheBlocked)
        return;
    auto &requests = threads[0].cacheReq;
    for (unsigned i = 0; i < requests.requests.size(); ++i) {
        if (requests.requestStatus[i] != CacheReady)
            continue;
        auto *pkt = createIcachePacket(requests.requests[i]);
        if (!sendIcachePacket(pkt)) {
            retryPkt.push_back(pkt);
            cacheBlocked = true;
            return;
        }
    }
    updateGroupReady();
}

void
Fetch::completeGroupPacket(PacketPtr pkt)
{
    const bool matched = threads[0].cacheReq.markCompletedAndStorePacket(pkt);
    assert(matched);
    updateGroupReady();
}

void
Fetch::updateGroupReady()
{
    const auto &status = threads[0].cacheReq.requestStatus;
    if (fetchGroup &&
        std::all_of(status.begin(), status.end(), [](auto s) { return s == AccessComplete || s == AccessFailed; })) {
        threads[0].valid = true;
        setThreadStatus(0, Running);
        cpu->wakeCPU();
        switchToActive();
    }
}

bool
Fetch::groupByte(Addr pc, uint8_t &value) const
{
    const auto &requests = threads[0].cacheReq;
    for (unsigned i = 0; i < requests.requests.size(); ++i) {
        const auto &req = requests.requests[i];
        if (requests.requestStatus[i] == AccessComplete && pc >= req->getVaddr() &&
            pc - req->getVaddr() < req->getSize()) {
            value = requests.packets[i]->getConstPtr<uint8_t>()[pc - req->getVaddr()];
            return true;
        }
    }
    return false;
}

void
Fetch::supplementGroup(Addr pc, unsigned size)
{
    auto &requests = threads[0].cacheReq;
    assert(requests.requests.size() < 8);
    auto req = std::make_shared<Request>(pc, size, Request::INST_FETCH, cpu->instRequestorId(),
                                         threads[0].fetchpc->instAddr(), cpu->thread[0]->contextId());
    req->taskId(cpu->taskId());
    requests.addRequest(req);
    fetchGroup->blockMasks.push_back(1U << fetchGroup->current);
    ++groupLineRequestsCreated;
    threads[0].valid = false;
    setThreadStatus(0, WaitingCache);
    translateGroupFragment(requests.requests.size() - 1);
}

StallReason
Fetch::supplyGroupBytes(ThreadID tid, PCStateBase &pc)
{
    if (!threads[tid].valid)
        return StallReason::IcacheStall;
    const Addr addr = pc.instAddr();
    auto &requests = threads[tid].cacheReq;
    for (unsigned i = 0; i < requests.requests.size(); ++i) {
        if (requests.requestStatus[i] == AccessFailed) {
            const auto req = requests.requests[i];
            const Fault fault = requests.faults[i];
            const auto tea = requests.takeTeaEvents(addr, 4);
            clearFetchGroup();
            threads[tid].valid = false;
            requests.addRequest(req);
            requests.updateRequestStatus(0, TlbWait);
            requests.teaPsv[0] = tea;
            handleTranslationFault(tid, req, fault);
            return StallReason::TrapStall;
        }
    }
    uint8_t bytes[4]{};
    for (unsigned i = 0; i < 2; ++i) {
        if (!groupByte(addr + i, bytes[i])) {
            supplementGroup(addr + i, 2 - i);
            return StallReason::IcacheStall;
        }
    }
    const unsigned size = (bytes[0] & 3) == 3 ? 4 : 2;
    for (unsigned i = 2; i < size; ++i) {
        if (!groupByte(addr + i, bytes[i])) {
            const unsigned missing = std::min<unsigned>(size - i, 64 - ((addr + i) & 63));
            supplementGroup(addr + i, missing);
            return StallReason::IcacheStall;
        }
    }
    if (fetchGroup->blocks[fetchGroup->current].taken && addr == fetchGroup->blocks[fetchGroup->current].controlPC &&
        size != fetchGroup->blocks[fetchGroup->current].controlSize)
        fetchGroup->noCross = true;
    memcpy(decoder[tid]->moreBytesPtr(), bytes, sizeof(bytes));
    decoder[tid]->moreBytes(pc, addr);
    return StallReason::NoStall;
}

}  // namespace gem5::o3
