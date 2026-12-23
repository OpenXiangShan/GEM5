/*
 * Copyright (c) 2026 Institute of Computing Technology, CAS
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __MEM_CACHE_PREFETCH_CDP_RTL_HH__
#define __MEM_CACHE_PREFETCH_CDP_RTL_HH__

#include <array>
#include <deque>
#include <memory>
#include <optional>
#include <vector>

#include "mem/cache/prefetch/base.hh"
#include "mem/cache/prefetch/cdp_tables.hh"
#include "params/CDP.hh"

namespace gem5::prefetch
{

class CDP;

// Bounded, clocked implementation of XSCache CDP.scala. Cache probes replace
// MainPipe valid ports; coherence and page walks remain owned by gem5.
class CDPRtl
{
    using VpnTable = cdp_rtl::VpnTable;
    using VpnKey = cdp_rtl::VpnKey;
    using FilterTable = cdp_rtl::FilterTable;

    struct Context
    {
        ContextID id;
        Addr pc;
        bool secure;
    };
    struct Candidate
    {
        Addr vaddr;
        unsigned depth;
        PrefetchSourceType source;
        bool hit;
        Context context;
    };
    struct HalfLine
    {
        std::array<uint64_t, 4> words;
        Candidate trigger;
    };
    struct VpnTrain
    {
        Addr addr;
        bool hitCdp;
    };
    struct FilterTrain
    {
        Addr addr;
        bool used;
    };
    struct TrainInput
    {
        std::optional<VpnTrain> vpn;
        std::optional<FilterTrain> filter;
    };
    struct VpnTask
    {
        Tick due;
        VpnTable::Update update;
    };
    struct FilterTask
    {
        Tick due;
        Addr addr;
        bool used;
        bool write;
        FilterTable::Snapshot snapshot;
    };
    struct DetectTask
    {
        Tick due;
        HalfLine line;
        std::array<bool, 4> hit{};
        std::array<bool, 4> hot{};
    };
    struct SendEntry
    {
        bool valid = false;
        bool physical = false;
        bool retry = false;
        bool inflight = false;
        Tick retryAt = 0;
        Tick availableAt = 0;
        Candidate candidate{};
        Addr paddr = 0;
    };
    struct TlbResponse
    {
        Tick due;
        Addr vpage;
        ContextID context;
        Addr ppage;
        bool miss;
        bool fault;
    };
    struct TlbRequest
    {
        Candidate candidate;
        bool retry;
    };
    struct TlbPage
    {
        Addr vpage;
        ContextID context;
        Tick until;
    };
    struct SendTask
    {
        Tick due;
        unsigned slot;
        FilterTable::Result filter;
        Candidate candidate;
        Addr paddr;
    };
    struct Output
    {
        unsigned slot;
        Candidate candidate;
        Addr paddr;
        PrefetchSourceType observedSource;
    };

    // A delayed timing translation starts a real page walk, but the CDP sees
    // a miss immediately. Its late completion must not resurrect a dropped
    // SentUnit entry. Retain the request until the walker releases it.
    class Translation : public BaseMMU::Translation
    {
        CDPRtl &owner;
        RequestPtr request;
        bool delayed = false;

      public:
        Translation(CDPRtl &o, RequestPtr r) : owner(o), request(r) {}
        void markDelayed() override;
        void finish(const Fault &fault, const RequestPtr &req,
                    ThreadContext *tc, BaseMMU::Mode mode) override;
    };

    CDP &owner;
    const unsigned banks;
    const unsigned degree;
    const bool readOnly;
    const Tick period;
    EventFunctionWrapper event;
    VpnTable vpn;
    FilterTable filter;
    cdp_rtl::TrainArbiter trainArbiter;
    unsigned addressBits = 39;
    unsigned visits = 0;
    bool refreshPending = false;
    unsigned detectNext = 1;
    unsigned degreeNext = 1;
    cdp_rtl::SendArbiter tlbArbiter;
    cdp_rtl::SendArbiter sendArbiter;
    bool preferFilterTrain = false;
    std::vector<std::deque<HalfLine>> detectQueues;
    std::vector<std::optional<std::array<HalfLine, 2>>> detectInputs;
    std::vector<std::optional<TrainInput>> trainInputs;
    std::deque<VpnTrain> vpnQueue;
    std::deque<FilterTrain> filterQueue;
    std::optional<FilterTrain> filterStage;
    std::array<std::deque<Candidate>, 4> degreeQueues;
    std::deque<VpnTask> vpnPipe;
    std::deque<FilterTask> filterPipe;
    std::deque<DetectTask> detectPipe;
    std::deque<TlbResponse> tlbPipe;
    std::optional<TlbRequest> tlbStage;
    std::deque<TlbPage> tlbPages;
    std::deque<SendTask> sendPipe;
    std::array<SendEntry, 16> sent{};
    std::optional<Output> output;
    Tick outputTick = 0;
    std::function<bool(Addr)> outputAdmission;

    Context context(const PacketPtr &pkt) const;
    void wake();
    bool active() const;
    void cycle();
    void detect(const PacketPtr &pkt, bool hit,
                Request::XsMetadata metadata);
    void translate(const TlbRequest &entry);
    void response(const RequestPtr &req, bool miss, bool failed);
    void trainVpn();
    void input(unsigned bank, TrainInput train);
    void acceptTrain(bool vpn_full, bool filter_full);
    void acceptDetect(const std::array<unsigned, 64> &old_sizes);
    bool trainFilter();
    void stageFilterTrain();
    void issue();

  public:
    CDPRtl(CDP &o, const CDPParams &p);
    void access(const PacketPtr &pkt, bool miss);
    void fill(const PacketPtr &pkt);
    void unused(Addr paddr);
    PacketPtr getPacket();
    void setOutputAdmission(std::function<bool(Addr)> callback)
    {
        outputAdmission = std::move(callback);
    }
    Tick readyTime() const { return output ? outputTick : MaxTick; }

    struct Stats : public statistics::Group
    {
        explicit Stats(statistics::Group *parent);
        statistics::Scalar trainInput;
        statistics::Scalar trainMiss;
        statistics::Scalar trainHit;
        statistics::Scalar trainNoVA;
        statistics::Scalar trainSourceFiltered;
        statistics::Scalar trainPortDrop;
        statistics::Scalar trainArbDrop;
        statistics::Scalar vpnTrainAccept;
        statistics::Scalar vpnTrainDrop;
        statistics::Scalar vpnTrainUsed;
        statistics::Scalar vpnRefreshDrop;
        statistics::Scalar vpnRefresh;
        statistics::Scalar vpnHazard;
        statistics::Scalar filterTrainAccept;
        statistics::Scalar filterTrainDrop;
        statistics::Scalar filterTrainUsed;
        statistics::Scalar filterTrainEvict;
        statistics::Scalar filterEvictions;
        statistics::Scalar filterHit;
        statistics::Scalar filterMiss;
        statistics::Scalar filterDrop;
        statistics::Scalar filterPortBlocked;
        statistics::Scalar detectInput;
        statistics::Scalar detectProbeInput;
        statistics::Scalar detectPortDrop;
        statistics::Scalar detectHitNoVA;
        statistics::Scalar refillNoDataFiltered;
        statistics::Scalar refillInstFiltered;
        statistics::Scalar refillGetFiltered;
        statistics::Scalar detectRefill;
        statistics::Scalar detectHit;
        statistics::Scalar detectEligible;
        statistics::Scalar detectQueueDrop;
        statistics::Scalar detectPartialLost;
        statistics::Scalar words;
        statistics::Scalar validVpnHit;
        statistics::Scalar validVpnMiss;
        statistics::Scalar patterns;
        statistics::Scalar generated;
        statistics::Scalar degreeDrop;
        statistics::Scalar degreePartialLost;
        statistics::Scalar sentDuplicate;
        statistics::Scalar sentFull;
        statistics::Scalar tlbRequest;
        statistics::Scalar tlbMiss;
        statistics::Scalar tlbRetry;
        statistics::Scalar tlbPortBlocked;
        statistics::Scalar tlbMissDrop;
        statistics::Scalar tlbFaultDrop;
        statistics::Scalar backpressure;
        statistics::Scalar emitted;
        statistics::Vector trainSources;
        statistics::Vector detectSources;
        statistics::Vector emittedSources;
    } stats;
};

} // namespace gem5::prefetch

#endif // __MEM_CACHE_PREFETCH_CDP_RTL_HH__
