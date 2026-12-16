/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __CPU_PRED_BTB_PREFETCH_HOST_HH__
#define __CPU_PRED_BTB_PREFETCH_HOST_HH__

#include <array>
#include <deque>
#include <optional>

#include "cpu/o3/limits.hh"
#include "cpu/pred/btb/prefetch/btb_host_interface.hh"
#include "cpu/pred/btb/prefetch/btb_predecoder.hh"
#include "cpu/pred/btb/prefetch/btb_prefetcher_base.hh"
#include "mem/cache/l1i_btb_observer.hh"

namespace gem5
{
class BaseCache;
namespace o3
{
class CPU;
}

namespace branch_prediction::btb_pred
{

class DecoupledBPUWithBTB;

class BtbPrefetchHost : public BtbHostInterface, public L1IBtbObserver,
                        public InstPrefetchLineObserver
{
  public:
    BtbPrefetchHost(DecoupledBPUWithBTB &bpu, BaseBtbPrefetcher &plugin);
    void init(unsigned width);
    void bind(o3::CPU *cpu);
    void switchOut();

    BaseBtbPrefetcher &plugin;

    void tick(ThreadID tid);
    void noteMbtbAccess(ThreadID tid);
    void predictionFinalized(ThreadID tid, const FullBTBPrediction &pred);
    void enqueue(ThreadID tid, FetchTargetId id, const FetchTarget &target,
                 const FullBTBPrediction &pred);
    void onCommitBlock(const CommittedFetchBlock &block,
                       const FetchTarget &target);
    void squash(ThreadID tid, FetchTargetId id, Addr redirect);
    void invalidate(ThreadID tid, uint8_t asidHash, Addr pc, bool storage);
    void codeSync(ThreadID tid);
    void demandInst(ThreadID tid, Addr pc, const BranchInfo &branch);
    bool needsFdipLineEvents() const { return plugin.needsFdipLineEvents(); }
    bool needsDemandLineEvents() const
    { return plugin.needsDemandLineEvents(); }
    bool needsDemandTagObservation() const
    { return plugin.needsDemandTagObservation(); }

    std::optional<FdipTargetContext> context(ThreadID tid,
                                              FetchTargetId id) const;
    void demandLine(const FdipTargetContext &context, Addr vaddr, Addr paddr,
                    bool secure);
    void cancelDemandLine(const FdipTargetContext &context, Addr vaddr);
    void demandAccess(ThreadID tid, const RequestPtr &req, bool cacheHit,
                      bool prefetchHit, bool wrongPath, bool continuation);

    CodeIdentity codeIdentity(ThreadID tid) const override;
    BtbPredecodeResult predecode(const BtbPredecodeRequest &req) override;
    bool insertMbtbEntry(ThreadID tid, uint8_t hash, const BTBEntry &entry,
                         bool lowPriority) override;
    void insertUbtbEntry(ThreadID tid, uint8_t hash, Addr start,
                         const BTBEntry &entry) override;
    std::vector<BTBEntry> lookupMbtbNoSideEffect(
        ThreadID tid, uint8_t hash, Addr start) override;
    std::optional<BTBEntry> lookupUbtbNoSideEffect(
        ThreadID tid, uint8_t hash, Addr start) override;
    bool queryTageDirection(ThreadID tid, uint8_t hash, Addr start,
                            const BTBEntry &entry, bool &taken) override;
    bool lookupBranchTargetForDis(ThreadID tid, uint8_t hash, Addr pc,
                                 const BranchInfo &branch,
                                 Addr &target) override;
    MbtbPortState mbtbPortState() const override;
    bool isLineInL1I(Addr paddr, bool secure) const override;
    uint64_t issueInstPrefetch(const InstPrefetchRequest &req) override;
    void cancelInstPrefetch(uint64_t id) override;
    bool translateAndCheckL1I(ThreadID tid, Addr vaddr, Addr &paddr,
                             bool &resident) const override;
    bool tryEarlyFtqRescue(ThreadID tid, FetchTargetId id,
                           const BTBEntry &entry) override;

    void onCacheFill(Addr paddr, bool secure, bool resident, bool pure,
                     PrefetchSourceType source) override;
    void onDemandFillError(const RequestPtr &req) override;
    void onCacheFillCanceled(Addr paddr, bool secure) override;
    void onCacheEvict(Addr paddr, bool secure, bool prefetched) override;
    void onDemandTagResult(const RequestPtr &req, bool cacheHit,
                           bool prefetchHit) override;
    void onReady(uint64_t id, const prefetch::ExternalInstPrefetchReq &req,
                 Addr paddr, bool secure, bool hit) override;
    void onFailed(uint64_t id,
                  const prefetch::ExternalInstPrefetchReq &req) override;
    void onCanceled(uint64_t id,
                    const prefetch::ExternalInstPrefetchReq &req) override;
    void onFdipLine(const FdipTargetContext &ctx, Addr paddr, bool secure,
                    bool hit) override;
    void onPrefetchFill(const FdipTargetContext &ctx, Addr paddr, bool secure,
                        bool pure) override;
    void onPrefetchFill(const prefetch::ExternalInstPrefetchReq &req,
                        Addr paddr, bool secure, bool pure) override;

  private:
    struct Provenance
    {
        FdipTargetContext context;
        std::vector<BranchOutcome> branches;
    };

    DecoupledBPUWithBTB &bpu;
    o3::CPU *activeCpu = nullptr;
    BaseCache *l1i = nullptr;
    BtbPredecoder predecoder;
    std::array<uint32_t, o3::MaxThreads> codeSyncEpoch{};
    std::array<std::vector<std::optional<Provenance>>, o3::MaxThreads>
        ftqProvenance;
    std::array<bool, o3::MaxThreads> ftqControlEntry{};
    std::array<Tick, o3::MaxThreads> lastDemandMbtbCycle{};
    std::array<bool, o3::MaxThreads> nativeS1Hit{};
    uint64_t nextPathSeq = 0;

    struct LineWaiter
    {
        ThreadID tid;
        Addr vaddr;
        Addr paddr;
        bool secure;
        uint16_t fullAsid;
        uint32_t epoch;
        FetchTargetId ftqId = 0;
        uint64_t requestId = 0;
        uint8_t algoTag = 0;
        RequestPtr demandReq = nullptr;
    };
    std::deque<LineWaiter> deferredLineWaiters;
    void addLineWaiter(LineWaiter waiter);
    void eraseExternalWaiter(uint64_t id);

    void invalidateStorage(ThreadID tid, uint8_t hash, Addr pc);
    bool current(ThreadID tid, uint16_t asid, uint32_t epoch) const;
    const uint8_t *residentBytes(Addr paddr, bool secure) const;
    bool translate(ThreadID tid, Addr vaddr, Addr &paddr, bool &secure) const;
    void publish(BtbLineAvailableEvent &event);
};

} // namespace branch_prediction::btb_pred
} // namespace gem5

#endif // __CPU_PRED_BTB_PREFETCH_HOST_HH__
