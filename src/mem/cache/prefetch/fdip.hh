/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __MEM_CACHE_PREFETCH_FDIP_HH__
#define __MEM_CACHE_PREFETCH_FDIP_HH__

#include <cstdint>
#include <list>
#include <optional>
#include <unordered_map>
#include <vector>

#include "arch/generic/mmu.hh"
#include "mem/cache/prefetch/base.hh"
#include "mem/cache/prefetch/fdip_types.hh"
#include "params/FDIPPrefetcher.hh"
#include "sim/eventq.hh"

namespace gem5
{

class ThreadContext;

namespace prefetch
{

/**
 * Instruction-cache prefetcher driven by decoupled FTQ predictions (FDIP).
 *
 * Inherits directly from Base without coupling into the shared Queued
 * prefetcher. Fetch submits atomic single- or dual-target bundles (matching
 * KMHv3 RTL TwoPrefetchCase) into the pending translation queue. Same-page
 * dual-line bundles share one Execute-mode ITLB lookup at nextCycle() (S1)
 * with per-line physical access checks, then enqueue into the ready queue for
 * S2 issue with explicit packetReady wakeup to BaseCache.
 */
class FDIPPrefetcher : public Base
{
  private:
    struct PendingTranslation : public BaseMMU::Translation
    {
        FDIPPrefetcher *owner;
        FDIPPrefetchHint primaryMeta;
        std::optional<FDIPPrefetchHint> companionMeta;
        ThreadContext *tc;
        bool primaryLive = true;
        RequestPtr req;
        bool ongoing;
        bool isSquashed;

        PendingTranslation(FDIPPrefetcher *o, const FDIPPrefetchHint &primary,
                           const FDIPPrefetchHint *companion,
                           ThreadContext *thread_ctx, RequestPtr trans_req)
            : owner(o), primaryMeta(primary),
              companionMeta(companion ?
                  std::make_optional(*companion) : std::nullopt),
              tc(thread_ctx), req(std::move(trans_req)),
              ongoing(false), isSquashed(false)
        {}

        void markDelayed() override {}
        bool squashed() const override { return isSquashed; }
        void finish(const Fault &fault, const RequestPtr &, ThreadContext *,
                    BaseMMU::Mode) override;
    };

    struct ReadyEntry
    {
        Tick tick;
        Addr paddr;
        Request::FlagsType flags;
        FDIPPrefetchHint meta;
    };

    struct InflightLine
    {
        Addr paddr;
        bool secure;
        FDIPPrefetchHint meta;
    };

    struct ExternalWaiter
    {
        ExternalInstPrefetchReq req;
        uint64_t epoch;
    };

    InstPrefetchLineObserver *lineObserver = nullptr;
    std::list<InflightLine> inflightWaiters;
    std::unordered_map<uint64_t, ExternalWaiter> externalWaiters;
    std::unordered_map<ThreadID, uint64_t> externalAlgoEpoch;
    // Reserve ID 1 for inline resident hits handled by BtbPrefetchHost.
    uint64_t nextExternalId = 1;
    std::vector<BaseTLB *> subscribedTlbs;
    bool filterActiveTlb = false;
    const bool enableFtq;
    bool cancelingExternal = false;

    enum class Completion { Ready, Failed, Canceled };
    void finishExternal(uint64_t id, Completion result, Addr paddr = 0,
                        bool secure = false, bool hit = false);
    void cancelExternal(std::optional<ThreadID> tid,
                        std::optional<uint64_t> keep);
    void completeLine(Addr paddr, bool secure, bool resident,
                      bool pure, bool hit);
    bool isLive(const FDIPPrefetchHint &meta) const;
    bool attachContexts(const FDIPPrefetchHint &hint);
    size_t ordinaryReadyCount() const;

    const unsigned latency;
    const unsigned queueSize;
    const unsigned pendingTranslationQueueSize;
    const unsigned lookaheadEntries;
    const bool dropStaleRefill;

    uint64_t globalGeneration;
    std::unordered_map<ThreadID, uint64_t> generations;
    std::list<PendingTranslation> pendingTranslations;
    std::list<ReadyEntry> readyQueue;
    EventFunctionWrapper tlbReqEvent;

    bool isQueued(const FDIPPrefetchHint &hint) const;
    size_t activePendingTranslationLineCount() const;
    void advanceGlobalGeneration();
    void onTlbInvalidation();
    void enqueueTranslation(const FDIPPrefetchHint &primary,
                            const FDIPPrefetchHint *companion);
    void processPendingTranslations();
    void onTranslationFinish(PendingTranslation *entry, bool failed);
    bool enqueueTranslatedLine(FDIPPrefetchHint meta, Addr paddr,
                               const RequestPtr &attr_req);
    size_t squashEntries(std::optional<ThreadID> tid, uint64_t min_gen);

    struct FDIPStats : public statistics::Group
    {
        FDIPStats(statistics::Group *parent);
        statistics::Scalar hintsQueued;
        statistics::Scalar hintsDeduplicated;
        statistics::Scalar hintsCanceled;
        statistics::Scalar hintsDroppedStale;
        statistics::Scalar s0StalledQueueFull;
        statistics::Scalar s0StalledTranslationFull;
        statistics::Scalar pfInCache;
        statistics::Scalar staleFillsDropped;
        statistics::Scalar staleMshrsCanceled;
        statistics::Vector twoPrefetchCases;
    } stats;

  public:
    FDIPPrefetcher(const FDIPPrefetcherParams &p);
    ~FDIPPrefetcher() override = default;

    void addTLB(BaseTLB *t, bool functional) override;
    void setFilterActiveTlb(bool enabled) { filterActiveTlb = enabled; }

    bool ftqEnabled() const { return enableFtq; }
    void setLineObserver(InstPrefetchLineObserver *observer);
    CacheAccessor *cacheAccessor() const { return cache; }
    uint64_t submitExternalInstPrefetch(const ExternalInstPrefetchReq &req);
    void failExternalInstPrefetch(uint64_t id);
    void squashAfterFtqId(ThreadID tid, uint64_t keepFtqId,
                          uint64_t keepPathSeq);
    void squashExternalThread(ThreadID tid, uint64_t keepThroughFtqId);
    void notifyLineFill(Addr paddr, bool secure, bool resident, bool pure);
    void notifyPrefetchAdmitResult(PacketPtr pkt,
                                   PrefetchAdmitStatus status) override;
    void notifyStaleFillDropped(Addr paddr, bool secure) override;
    void notifyStaleMshrCanceled(Addr paddr, bool secure) override;
    void notifyPrefetchFailed(Addr paddr, bool secure) override;

    unsigned lookaheadEntriesLimit() const { return lookaheadEntries; }
    uint64_t currentGeneration(ThreadID tid) const;

    void notify(const PacketPtr &, const PrefetchInfo &) override {}
    void rxHint(BaseMMU::Translation *) override {}
    void pfHitNotify(float, PrefetchSourceType, const PacketPtr &) override {}

    Tick nextPrefetchReadyTime() const override;
    bool hasPendingPacket() override;
    PacketPtr getPacket() override;

    bool submitFDIPBundle(const std::vector<FDIPPrefetchHint> &hints);
    void squashThread(ThreadID tid);

    bool shouldDropStaleFill(const PacketPtr &pkt) const override;
    void notifyStaleFillDropped() override;
    void notifyStaleMshrCanceled() override;

    DrainState drain() override;
};

} // namespace prefetch
} // namespace gem5

#endif // __MEM_CACHE_PREFETCH_FDIP_HH__
