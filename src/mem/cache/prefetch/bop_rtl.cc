/*
 * Copyright (c) 2026 Institute of Computing Technology, CAS
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "mem/cache/prefetch/bop_rtl.hh"

#include "base/logging.hh"
#include "mem/cache/prefetch/l2_composite_with_worker.hh"

namespace gem5::prefetch
{

BOPRtl::BOPRtl(L2CompositeWithWorkerPrefetcher &o)
    : owner(o), period(o.clockPeriod()),
      event([this] { cycle(); }, o.name() + ".bopCycle", false,
            Event::Default_Pri - 1), stats(&o)
{
}

void
BOPRtl::wake()
{
    if (!event.scheduled())
        owner.schedule(event, owner.nextCycle());
}

void
BOPRtl::insert(const PacketPtr &trigger, Addr vaddr)
{
    if (!trigger->req->hasVaddr() || !trigger->req->hasContextId())
        return;
    if (input) {
        ++stats.inputPortDrop;
        return;
    }
    Request r;
    const Addr trigger_va = trigger->req->getVaddr() &
                            ((Addr(1) << 50) - 1);
    r.vaddr = vaddr & ((Addr(1) << 50) - 64);
    r.needT = trigger->needsWritable();
    r.source = trigger->req->requestorId();
    r.context = trigger->req->contextId();
    r.pc = trigger->req->hasPC() ? trigger->req->getPC() : 0;
    r.secure = trigger->isSecure();
    r.physical = (r.vaddr >> 12) == (trigger_va >> 12);
    if (r.physical)
        r.paddr = (trigger->getAddr() & ~Addr(4095)) | (r.vaddr & 4095);
    input = r;
    wake();
}

void
BOPRtl::cycle()
{
    // Inputs and handshakes collected during the preceding cycle update
    // registers here. The new combinational request is visible this cycle.
    if (buffer.output() && !fired)
        ++stats.backpressure;
    const auto e = buffer.advance(input, response, fired);
    stats.input += e.input;
    stats.conflictDrop += e.conflict;
    stats.matchDrop += e.input && !e.conflict && e.duplicate;
    stats.fullDrop += e.input && !e.conflict && !e.duplicate && e.full;
    stats.allocated += e.allocated;
    stats.firstMiss += e.firstMiss;
    stats.missDrop += e.missDrop;
    stats.faultDrop += e.faultDrop;
    input.reset();
    response.reset();
    fired = false;
    while (!replies.empty() && replies.front().due <= curTick()) {
        panic_if(response, "More than one BOP TLB response in a cycle");
        response = replies.front().response;
        replies.pop_front();
        stats.tlbMiss += response->miss;
    }
    if (const auto &q = buffer.tlbRequest(); q)
        translate(*q);
    const auto out = buffer.output();
    if (out)
        outputTick = curTick();
    if (out && owner.packetReady)
        owner.packetReady(curTick());
    if (buffer.active() || input || response || !replies.empty())
        wake();
}

void
BOPRtl::Translation::markDelayed()
{
    delayed = true;
    owner.respond(request, true, false);
}

void
BOPRtl::Translation::finish(const Fault &fault, const RequestPtr &req,
                          ThreadContext *tc, BaseMMU::Mode mode)
{
    if (!delayed)
        owner.respond(req, false, fault != NoFault);
    delete this;
}

void
BOPRtl::respond(const RequestPtr &request, bool miss, bool failed)
{
    Response r{miss, failed, 0};
    if (!miss && !failed) {
        r.paddr = request->getPaddr();
        r.fault = !owner.system->isMemAddr(r.paddr);
    }
    // The requestor sees a fixed s2 response; the buffer itself registers it
    // for the s3 permission/update stage, including a miss response.
    replies.push_back({curTick() + period, r});
    wake();
}

void
BOPRtl::translate(const bop_rtl::RequestBuffer::TlbRequest &request)
{
    panic_if(!owner.grantQueuedTranslation(),
             "RTL virtual BOP lost its highest-priority TLB port");
    const auto &r = request.request;
    auto req = std::make_shared<gem5::Request>();
    req->setVirt(r.vaddr, 8, gem5::Request::PREFETCH, owner.requestorId, r.pc);
    req->setContext(r.context);
    req->setPFSource(PrefetchSourceType::HWP_BOP);
    req->setPFDepth(0);
    req->setXsMetadata(gem5::Request::XsMetadata(
        PrefetchSourceType::HWP_BOP, 0));
    if (r.secure)
        req->setFlags(gem5::Request::SECURE);
    ++stats.tlbRequest;
    stats.tlbRetry += request.retry;
    fatal_if(!owner.prefetchTlb, "RTL virtual BOP requires the prefetch TLB");
    owner.prefetchTlb->translateTiming(req, owner.system->threads[r.context],
                                     new Translation(*this, req),
                                     BaseMMU::Read);
}

Tick
BOPRtl::readyTime() const
{
    return !fired && buffer.output() ? outputTick : MaxTick;
}

PacketPtr
BOPRtl::getPacket()
{
    if (fired)
        return nullptr;
    const auto out = buffer.output();
    if (!out || (owner.bankAdmission && !owner.bankAdmission(out->paddr)))
        return nullptr;
    auto req = std::make_shared<gem5::Request>();
    req->setVirt(out->vaddr, 64, gem5::Request::PREFETCH,
                 owner.requestorId, out->pc);
    req->setContext(out->context);
    req->setPaddr(out->paddr);
    req->setPFSource(PrefetchSourceType::HWP_BOP);
    req->setPFDepth(0);
    req->setXsMetadata(gem5::Request::XsMetadata(
        PrefetchSourceType::HWP_BOP, 0));
    if (out->secure)
        req->setFlags(gem5::Request::SECURE);
    req->taskId(context_switch_task_id::Prefetcher);
    auto pkt = new Packet(req, MemCmd::HardPFReq);
    pkt->allocate();
    if (owner.issueStatsAreAtForwarder())
        owner.recordPrefetchDequeued(pkt);
    else
        owner.recordIssuedPrefetch(pkt);
    fired = true;
    ++stats.emitted;
    return pkt;
}

BOPRtl::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent, "rtlBop"),
      ADD_STAT(input, statistics::units::Count::get(), "BOP buffer inputs"),
      ADD_STAT(inputPortDrop, statistics::units::Count::get(),
               "Extra same-cycle virtual BOP candidates"),
      ADD_STAT(conflictDrop, statistics::units::Count::get(),
               "BOP consecutive input line conflicts"),
      ADD_STAT(matchDrop, statistics::units::Count::get(),
               "BOP live request duplicates"),
      ADD_STAT(fullDrop, statistics::units::Count::get(), "BOP buffer full"),
      ADD_STAT(allocated, statistics::units::Count::get(), "BOP allocations"),
      ADD_STAT(tlbRequest, statistics::units::Count::get(), "BOP TLB requests"),
      ADD_STAT(tlbMiss, statistics::units::Count::get(), "BOP TLB misses"),
      ADD_STAT(tlbRetry, statistics::units::Count::get(), "BOP TLB retries"),
      ADD_STAT(firstMiss, statistics::units::Count::get(),
               "BOP entries enabling their first retry"),
      ADD_STAT(missDrop, statistics::units::Count::get(),
               "BOP entries dropped on their second miss"),
      ADD_STAT(faultDrop, statistics::units::Count::get(),
               "BOP entries dropped on translation/protection faults"),
      ADD_STAT(emitted, statistics::units::Count::get(), "BOP output handshakes"),
      ADD_STAT(backpressure, statistics::units::Count::get(),
               "BOP output cycles without a handshake")
{
}

} // namespace gem5::prefetch
