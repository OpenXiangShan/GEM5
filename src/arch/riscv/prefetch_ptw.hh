/*
 * Copyright (c) 2026 Institute of Computing Technology, CAS
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __ARCH_RISCV_PREFETCH_PTW_HH__
#define __ARCH_RISCV_PREFETCH_PTW_HH__

#include <array>
#include <deque>
#include <map>
#include <optional>
#include <vector>

#include "arch/riscv/prefetch_ptw_filter.hh"
#include "arch/riscv/tlb.hh"
#include "sim/eventq.hh"

namespace gem5::RiscvISA
{

// Timing adapter for the single-stage, three-port prefetch PTWFilter. The
// walker still supplies the shared L2 service and its walk resources. This
// adapter supplies the L1 request register, Filter state, response register
// and final L1 refill register. It does not model the load/store RR arbiter.
class PrefetchPTW
{
    using Filter = ptw_rtl::PrefetchFilter;
    using Mode = BaseMMU::Mode;

    struct Waiter
    {
        RequestPtr req;
        ThreadContext *tc;
        BaseMMU::Translation *translation;
        Mode mode;
        TLB::TranslationContext context;
    };

    struct Result
    {
        Tick ready;
        uint64_t epoch;
        Waiter origin;
        Fault fault;
        std::optional<TlbEntry> refill;
    };

    struct Refill
    {
        Tick ready;
        Result result;
        bool install;
        std::vector<Waiter> waiters;
    };

    // This proxy belongs to an issued operation, never to a reusable Filter
    // slot. A broadcast or flush may retire the slot before this walk ends.
    class Translation : public BaseMMU::Translation
    {
      public:
        PrefetchPTW &owner;
        Waiter origin;
        uint64_t epoch;
        std::optional<TlbEntry> refill;

        Translation(PrefetchPTW &owner, const Waiter &origin);
        void markDelayed() override {}
        bool squashed() const override;
        void finish(const Fault &fault, const RequestPtr &req,
                    ThreadContext *tc, Mode mode) override;
    };

    TLB &tlb;
    Filter filter;
    uint64_t epoch = 0;
    std::array<Tick, Filter::Width> lastLookup{{MaxTick, MaxTick, MaxTick}};
    std::map<Tick, std::array<std::optional<Waiter>, Filter::Width>> inputs;
    std::array<std::vector<Waiter>, Filter::Size> waiters;
    // These retain host callback/value ownership, not additional request
    // credits. Only Filter.issue() can start a new shared-L2 operation.
    std::deque<Result> responses;
    std::deque<Refill> refills;
    std::deque<std::pair<Tick, Waiter>> rejected;
    EventFunctionWrapper event;

    struct Stats : public statistics::Group
    {
        explicit Stats(statistics::Group *parent);
        statistics::Scalar requests;
        statistics::Scalar allocated;
        statistics::Scalar full;
        statistics::Scalar duplicate;
        statistics::Scalar responseBypass;
        statistics::Scalar portConflict;
        statistics::Scalar lookupRequests;
        statistics::Scalar lookupOverrun;
        statistics::Scalar lookupBlocked;
        statistics::Scalar entryCycles;
        statistics::Scalar sentEntryCycles;
        statistics::Scalar issued;
        statistics::Scalar blocked;
        statistics::Scalar responseMatch;
        statistics::Scalar released;
        statistics::Scalar refill;
        statistics::Scalar stale;
        statistics::Scalar flushed;
    } stats;

    void wake();
    void tick();
    void complete(Waiter waiter, const Result *result = nullptr);
    bool valid(const Waiter &waiter) const;
    Filter::Response response(const Result &result) const;

  public:
    explicit PrefetchPTW(TLB &tlb);
    static std::optional<unsigned> port(const RequestPtr &req);
    bool lookupReady(const RequestPtr &req);
    void recordLookup(const RequestPtr &req);
    void enqueue(const RequestPtr &req, ThreadContext *tc,
                 BaseMMU::Translation *translation, Mode mode);
    bool owns(BaseMMU::Translation *translation) const;
    bool capture(BaseMMU::Translation *translation, const TlbEntry &entry);
    void flush();
};

} // namespace gem5::RiscvISA

#endif // __ARCH_RISCV_PREFETCH_PTW_HH__
