/*
 * Copyright (c) 2026 Institute of Computing Technology, CAS
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __MEM_CACHE_PREFETCH_BOP_RTL_HH__
#define __MEM_CACHE_PREFETCH_BOP_RTL_HH__

#include <deque>
#include <optional>

#include "mem/cache/prefetch/base.hh"
#include "mem/cache/prefetch/bop_req_buffer.hh"

namespace gem5::prefetch
{

class L2CompositeWithWorkerPrefetcher;

class BOPRtl
{
    using Request = bop_rtl::Request;
    using Response = bop_rtl::Response;
    L2CompositeWithWorkerPrefetcher &owner;
    const Tick period;
    EventFunctionWrapper event;
    bop_rtl::RequestBuffer buffer;
    std::optional<Request> input;
    std::optional<Response> response;
    bool fired = false;
    Tick outputTick = 0;
    struct Reply
    {
        Tick due;
        Response response;
    };
    std::deque<Reply> replies;

    // A walk owns this proxy even after its buffer entry is retired/reused.
    // Its eventual completion releases the proxy without reviving that entry.
    class Translation : public BaseMMU::Translation
    {
        BOPRtl &owner;
        RequestPtr request;
        bool delayed = false;

      public:
        Translation(BOPRtl &o, RequestPtr r) : owner(o), request(r) {}
        void markDelayed() override;
        void finish(const Fault &fault, const RequestPtr &req,
                    ThreadContext *tc, BaseMMU::Mode mode) override;
    };

    void wake();
    void cycle();
    void translate(const bop_rtl::RequestBuffer::TlbRequest &request);
    void respond(const RequestPtr &request, bool miss, bool failed);

  public:
    explicit BOPRtl(L2CompositeWithWorkerPrefetcher &owner);
    void insert(const PacketPtr &trigger, Addr vaddr);
    PacketPtr getPacket();
    Tick readyTime() const;
    bool wantsTranslation() const { return bool(buffer.tlbRequest()); }

    struct Stats : public statistics::Group
    {
        explicit Stats(statistics::Group *parent);
        statistics::Scalar input;
        statistics::Scalar inputPortDrop;
        statistics::Scalar conflictDrop;
        statistics::Scalar matchDrop;
        statistics::Scalar fullDrop;
        statistics::Scalar allocated;
        statistics::Scalar tlbRequest;
        statistics::Scalar tlbMiss;
        statistics::Scalar tlbRetry;
        statistics::Scalar firstMiss;
        statistics::Scalar missDrop;
        statistics::Scalar faultDrop;
        statistics::Scalar emitted;
        statistics::Scalar backpressure;
    } stats;
};

} // namespace gem5::prefetch

#endif // __MEM_CACHE_PREFETCH_BOP_RTL_HH__
