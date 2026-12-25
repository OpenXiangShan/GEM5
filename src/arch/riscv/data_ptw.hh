/*
 * Copyright (c) 2026 Institute of Computing Technology, CAS
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __ARCH_RISCV_DATA_PTW_HH__
#define __ARCH_RISCV_DATA_PTW_HH__

#include <array>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <variant>
#include <vector>

#include "arch/riscv/prefetch_ptw_filter.hh"
#include "arch/riscv/ptw_pte_prefetch.hh"
#include "arch/riscv/tlb.hh"
#include "sim/eventq.hh"

namespace gem5::RiscvISA
{

// Shared single-stage PTW front end. Three data Filters and an optional
// instruction Filter/repeater arbitrate the finite L2 lookup and walk service.
class DataPTW
{
    using Mode = BaseMMU::Mode;
    using Filter = ptw_rtl::PrefetchFilter;
    using InstructionFilter = ptw_rtl::PtwFilter<8, 1>;
    using Filters = std::variant<ptw_rtl::LoadFilter,
        ptw_rtl::StoreFilter, ptw_rtl::PrefetchFilter, InstructionFilter>;

    struct Waiter
    {
        unsigned group;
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
        unsigned priority;
        int heldLevel = -1;
        bool internal = false;
        int heldSlot = -1;
    };

    struct Refill
    {
        Tick ready;
        Result result;
        unsigned group;
        std::vector<Waiter> waiters;
    };

    struct Hint
    {
        Tick ready;
        uint64_t epoch;
        uint16_t mask;
    };

    struct L2Write
    {
        TLB *tlb;
        Addr vpn;
        TlbEntry entry;
        int level;
        int choose;
        unsigned pte;
    };

    struct L2Fill
    {
        Tick born;
        Tick ready;
        uint64_t epoch;
        std::vector<L2Write> writes;
    };

    class Translation : public BaseMMU::Translation
    {
      public:
        DataPTW &owner;
        Waiter origin;
        uint64_t epoch;
        std::optional<TlbEntry> refill;
        bool cacheReply = false;
        int heldLevel = -1;
        bool internal = false;
        int heldSlot = -1;

        Translation(DataPTW &owner, const Waiter &origin,
                    bool internal = false);
        void markDelayed() override {}
        bool squashed() const override;
        void finish(const Fault &fault, const RequestPtr &req,
                    ThreadContext *tc, Mode mode) override;
    };

    struct Stats : public statistics::Group
    {
        explicit Stats(statistics::Group *parent);
        statistics::Scalar requests;
        statistics::Scalar allocated;
        statistics::Scalar full;
        statistics::Scalar duplicate;
        statistics::Scalar responseBypass;
        statistics::Scalar lookupRequests;
        statistics::Scalar lookupBlocked;
        statistics::Scalar lookupOverrun;
        statistics::Scalar entryCycles;
        statistics::Scalar sentEntryCycles;
        statistics::Scalar issued;
        statistics::Scalar blocked;
        statistics::Scalar responseMatch;
        statistics::Scalar released;
        statistics::Scalar refill;
        statistics::Scalar retry;
        statistics::Scalar fastHint;
        statistics::Scalar stale;
        statistics::Scalar flushed;
    };

    struct Group
    {
        TLB &tlb;
        Filters filter;
        std::array<std::vector<Waiter>, 16> waiters;
        std::array<Tick, 4> lastLookup{{MaxTick, MaxTick, MaxTick, MaxTick}};
        std::map<Tick, std::array<std::optional<Waiter>, 4>> inputs;
        std::map<Tick, std::vector<Waiter>> inputAliases;
        Stats stats;

        Group(TLB &tlb, unsigned index);
    };

    std::vector<std::unique_ptr<Group>> groups;
    Walker &walker;
    const bool modelService;
    const bool ptePrefetchEnabled;
    const bool indexedSlots;
    const bool instructionService;
    bool instructionGroupActive = false;
    std::optional<Waiter> instructionLookup;
    std::optional<std::pair<Tick, Waiter>> instructionRequest;
    std::optional<Result> instructionResponse;
    std::optional<Result> instructionRegistered;
    ptw_rtl::PtePrefetch ptePrefetch;
    std::optional<Waiter> pteInput;
    std::optional<Waiter> pteOrigin;
    struct PteStats : public statistics::Group
    {
        explicit PteStats(statistics::Group *parent);
        statistics::Scalar inputs;
        statistics::Scalar accepted;
        statistics::Scalar issued;
        statistics::Scalar blockedCycles;
        statistics::Scalar overwritten;
        statistics::Scalar historySuppressed;
        statistics::Scalar responses;
        statistics::Scalar stale;
    };
    std::unique_ptr<PteStats> pteStats;
    unsigned outstanding = 0;
    bool l2RefillBusy = false;
    std::deque<L2Fill> l2Fills;
    uint64_t epoch = 0;
    unsigned lastGrant = 0;
    Tick lastFlush = MaxTick;
    Tick clearAt = MaxTick;
    std::deque<Result> responses;
    std::optional<Result> registered;
    std::deque<Refill> refills;
    std::deque<Hint> hints;
    std::deque<std::pair<Tick, Waiter>> retries;
    EventFunctionWrapper event;

    static Filters makeFilter(unsigned group);
    unsigned groupIndex(const TLB &tlb) const;
    unsigned port(unsigned group, const RequestPtr &req) const;
    Waiter waiter(unsigned group, const RequestPtr &req, ThreadContext *tc,
                  BaseMMU::Translation *translation, Mode mode);
    bool valid(const Waiter &waiter) const;
    void retry(Waiter waiter);
    void issueExternal(const Waiter &origin);
    void complete(Waiter waiter, const Result &result);
    void wake();
    void tick();
    Filter::Response response(const Result &result) const;
    void advance(unsigned group, const std::optional<Result> &result,
                 uint16_t asid, bool ready, bool flush);

  public:
    DataPTW(TLB &load, TLB &store, TLB &prefetch,
            bool model_service = false, bool pte_prefetch = false,
            bool indexed_slots = false, TLB *instruction_tlb = nullptr);
    bool lookupReady(const TLB &tlb, const RequestPtr &req);
    void beginInstructionGroup();
    void endInstructionGroup();
    bool recordLookup(TLB &tlb, const RequestPtr &req, ThreadContext *tc,
                      BaseMMU::Translation *translation, Mode mode);
    void enqueue(TLB &tlb, const RequestPtr &req, ThreadContext *tc,
                 BaseMMU::Translation *translation, Mode mode);
    bool owns(BaseMMU::Translation *translation) const;
    bool internal(BaseMMU::Translation *translation) const;
    bool modelsPtePrefetch() const { return ptePrefetchEnabled; }
    bool modelsIndexedSlots() const { return indexedSlots; }
    bool hasLlResponse(Addr vpn) const;
    bool cacheResponseReady(BaseMMU::Translation *translation) const;
    void observePteQuery(TLB &source, const RequestPtr &req, ThreadContext *tc,
                         Mode mode);
    bool capture(BaseMMU::Translation *translation, const TlbEntry &entry);
    void markCacheReply(BaseMMU::Translation *translation);
    bool holdWalkResponse(BaseMMU::Translation *translation, int level,
                           int slot = -1);
    void enqueueL2Fill(TLB &tlb, Addr vpn, const TlbEntry &entry,
                        int level, int choose, unsigned pte);
    void wakeService() { wake(); }
    uint64_t currentEpoch() const { return epoch; }
    void flush();
};

} // namespace gem5::RiscvISA

#endif // __ARCH_RISCV_DATA_PTW_HH__
