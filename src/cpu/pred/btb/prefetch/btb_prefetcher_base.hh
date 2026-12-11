/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __CPU_PRED_BTB_PREFETCHER_BASE_HH__
#define __CPU_PRED_BTB_PREFETCHER_BASE_HH__

#include <string>

#include "cpu/pred/btb/prefetch/btb_host_interface.hh"

#ifndef UNIT_TEST
#include "params/BaseBtbPrefetcher.hh"
#include "params/BaseSpatialBtbPrefetcher.hh"
#include "sim/clocked_object.hh"

#endif

namespace gem5::branch_prediction::btb_pred
{
#ifdef UNIT_TEST
namespace test
{
#endif

class BaseBtbPrefetcher
#ifndef UNIT_TEST
    : public ClockedObject
#endif
{
  public:
#ifdef UNIT_TEST
    struct Params
    {
        unsigned predictWidth = 64;
    };

    explicit BaseBtbPrefetcher(unsigned width = 64) : predictWidth(width) {}
    explicit BaseBtbPrefetcher(const Params &p)
        : BaseBtbPrefetcher(p.predictWidth)
    {}
    const BtbPrefetchStats &getStats() const { return stats; }
    Tick curTick() const { return testTick; }
    Cycles curCycle() const { return Cycles(testTick / testClockPeriod); }
    Tick clockEdge(Cycles cycles = Cycles(0)) const
    {
        const auto edge = (testTick + testClockPeriod - 1) / testClockPeriod;
        return (edge + static_cast<uint64_t>(cycles)) * testClockPeriod;
    }
    void setTestClock(Tick tick, Tick period = 1)
    {
        assert(period);
        testTick = tick;
        testClockPeriod = period;
    }
#else
    using Params = BaseBtbPrefetcherParams;
    explicit BaseBtbPrefetcher(const Params &p);
    Tick curTick() const { return gem5::curTick(); }
#endif
    virtual ~BaseBtbPrefetcher() = default;

    void setHost(BtbHostInterface *adapter) { host = adapter; }
    void setPredictWidth(unsigned width) { predictWidth = width; }

    void refreshStorageStats()
    {
        stats.setConfiguredStorageBytes(
            computeStorageBytes(), computeAuxAdaptationBytes());
    }
    void countDroppedDemandWaiter() { ++stats.demandWaitersDropped; }
    virtual uint64_t computeStorageBytes() const { return 0; }
    virtual uint64_t computeAuxAdaptationBytes() const { return 0; }
    virtual bool needsFdipLineEvents() const { return false; }
    virtual bool needsDemandLineEvents() const { return false; }
    virtual bool needsDemandTagObservation() const { return false; }
    virtual bool needsActiveInstPrefetch() const { return false; }
    virtual bool isBlockingBpuForProbe(ThreadID) const { return false; }
    virtual bool retryPredictionAfterProbe(ThreadID tid) const
    { return isBlockingBpuForProbe(tid); }
    virtual bool shouldSuppressMbtbAlloc() const { return false; }
    virtual bool shouldBypassEarlyFastTrain() const { return false; }
    virtual bool usesRvcPredecodeSync() const { return false; }

    virtual void tick(ThreadID) {}
    virtual void onS1Lookup(ThreadID, Addr, uint8_t, bool,
                            std::vector<BTBEntry> &, bool &supplied)
    { supplied = false; }
    virtual void onS3Lookup(ThreadID, Addr, uint8_t, std::vector<BTBEntry> &)
    {}
    virtual void onS3PredictionFinalized(
        ThreadID, Addr, uint8_t, const FullBTBPrediction &, bool, bool = true) {}
    virtual void onFtqEnqueue(ThreadID, FetchTargetId, Addr, uint16_t,
                             const FullBTBPrediction &, bool, bool) {}
    virtual void onDemandBranchMiss(ThreadID, FetchTargetId, uint16_t, Addr) {}
    virtual void onLineAvailable(const BtbLineAvailableEvent &) {}
    virtual void onAlgoPrefetchFailed(ThreadID, Addr, uint8_t, uint64_t) {}
    virtual void onAlgoPrefetchCanceled(ThreadID tid, Addr line, uint8_t tag,
                                        uint64_t requestId)
    { onAlgoPrefetchFailed(tid, line, tag, requestId); }
    virtual void onDemandLineCanceled(ThreadID, uint16_t, uint32_t, Addr) {}
    virtual void onL1IDemandAccess(ThreadID, Addr, Addr, bool, bool, bool,
                                   bool, bool) {}
    virtual void onL1IFill(ThreadID, Addr, Addr, bool, bool) {}
    virtual void onL1IEvict(Addr, bool, bool) {}
    virtual void onDemandInstructionFetched(ThreadID, Addr,
                                            const BranchInfo &) {}
    virtual void onCommitBlock(ThreadID, FetchTargetId, Addr, uint8_t,
                               const std::vector<BranchOutcome> &) {}
    virtual void onSquash(ThreadID, FetchTargetId, Addr) {}
    virtual void onInvalidateFalseBranch(ThreadID, uint8_t, Addr) {}
    virtual void onCodeSyncBarrier(ThreadID, uint16_t, uint32_t) {}
    virtual void onCpuSwitchedOut(bool out) { cpuSwitchedOut = out; }

  protected:
    static bool containsValidBranchPC(
        const std::vector<BTBEntry> &entries, Addr pc);
    size_t finalizeS3SideSupply(
        std::vector<BTBEntry> &mbtbEntries, size_t initialSize);
    static void rejectInvalidConfig(bool invalid, const char *message);

    Addr windowEnd(Addr start) const
    { return predictionBlockEnd(start, predictWidth); }

    BtbHostInterface *host = nullptr;
    BtbPrefetchStats stats;
    unsigned predictWidth;
#ifdef UNIT_TEST
    bool cpuSwitchedOut = false;
    Tick testTick = 0;
    Tick testClockPeriod = 1;
#else
    bool cpuSwitchedOut = true;
#endif
};

class BaseSpatialBtbPrefetcher : public BaseBtbPrefetcher
{
  public:
#ifdef UNIT_TEST
    struct Params : BaseBtbPrefetcher::Params
    {
        bool predecode_rvc_sync = true;
    };

    explicit BaseSpatialBtbPrefetcher(const Params &p)
        : BaseBtbPrefetcher(p), rvcSync(p.predecode_rvc_sync)
    {}
#else
    using Params = BaseSpatialBtbPrefetcherParams;
    explicit BaseSpatialBtbPrefetcher(const Params &p);
#endif

    uint64_t computeAuxAdaptationBytes() const override;
    bool needsFdipLineEvents() const override { return true; }
    bool usesRvcPredecodeSync() const override { return rvcSync; }
    const std::string &traceMode() const { return tracePredecodeMode; }
    uint64_t tracePrescanLimit() const { return tracePrescanMaxInsts; }

  protected:
    bool rvcSync = true;
    std::string tracePredecodeMode = "static_prescan";
    uint64_t tracePrescanMaxInsts = 120000000;
};

#ifdef UNIT_TEST
} // namespace test
#endif
} // namespace gem5::branch_prediction::btb_pred

#endif // __CPU_PRED_BTB_PREFETCHER_BASE_HH__
