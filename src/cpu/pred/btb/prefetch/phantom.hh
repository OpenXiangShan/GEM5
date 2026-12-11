/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __CPU_PRED_BTB_PREFETCH_PHANTOM_HH__
#define __CPU_PRED_BTB_PREFETCH_PHANTOM_HH__

#include <algorithm>
#include <deque>
#include <functional>
#include <iterator>
#include <optional>

#include "cpu/pred/btb/prefetch/btb_prefetcher_base.hh"

#ifndef UNIT_TEST
#include "mem/port.hh"
#include "params/PhantomBtbPrefetcher.hh"

#endif

namespace gem5::branch_prediction::btb_pred
{
#ifdef UNIT_TEST
namespace test
{
#endif

/** Burcea and Moshovos, ASPLOS 2009, with an RV64 SV39 record format. */
class PhantomBtbPrefetcher final : public BaseBtbPrefetcher
{
  public:
    struct Config
    {
        unsigned groupSize = 6;
        unsigned virtualGroups = 4096;
        unsigned regionShift = 7;
        unsigned pbEntries = 64;
        unsigned mshrEntries = 16;
        unsigned l2LatencyCycles = 12;
        bool useRealL2 = true;
    };

#ifdef UNIT_TEST
    explicit PhantomBtbPrefetcher(const Config &config,
                                  unsigned width = 64);

    using L2Request = std::function<bool(ThreadID, uint32_t, uint64_t,
                                         const uint8_t *)>;
    void setTestL2(L2Request request) { testL2Request = std::move(request); }
#else
    explicit PhantomBtbPrefetcher(const PhantomBtbPrefetcherParams &p);
    ~PhantomBtbPrefetcher() override;
    Port &getPort(const std::string &if_name, PortID idx) override;
    DrainState drain() override;
#endif

  private:
#ifdef UNIT_TEST
    using ConstructionParams = BaseBtbPrefetcher::Params;
#else
    using ConstructionParams = PhantomBtbPrefetcherParams;
#endif
    PhantomBtbPrefetcher(const ConstructionParams &p, const Config &config);
    const Config cfg;
    const uint32_t initialCodeEpoch;

  public:

    uint64_t
    computeStorageBytes() const override;

    uint64_t
    computeAuxAdaptationBytes() const override;

    void
    onS3Lookup(ThreadID tid, Addr startAddr, uint8_t asidHash,
               std::vector<BTBEntry> &mbtbEntries) override;

    void
    onDemandBranchMiss(ThreadID tid, FetchTargetId, uint16_t fullAsid,
                       Addr missBranchPC) override;

    void
    onCommitBlock(ThreadID tid, FetchTargetId, Addr startPC, uint8_t asidHash,
                  const std::vector<BranchOutcome> &branches) override;

    void
    tick(ThreadID tid) override;

    void
    onPhantomL2ReadResp(ThreadID tid, uint32_t groupIdx, uint64_t reqId,
                       bool l2Hit, const uint8_t (&payload)[64]);

    void
    onSquash(ThreadID tid, FetchTargetId, Addr) override;

    void
    onInvalidateFalseBranch(ThreadID tid, uint8_t asidHash,
                            Addr falseBranchPC) override;

    void
    onCodeSyncBarrier(ThreadID tid, uint16_t, uint32_t) override;

  private:
    struct GroupKey
    {
        uint32_t index;
        uint16_t regionTag;
        uint16_t asidTag;
    };

    struct GroupPayload
    {
        uint8_t bytes[64]{};
    };

    static void packVirtualGroup(uint8_t (&out)[64], const GroupKey &key,
                                 const std::vector<BTBEntry> &entries);
    static std::vector<BTBEntry> unpackVirtualGroup(
        const uint8_t (&in)[64], const GroupKey &expected);

    struct L2EncodeResult
    {
        unsigned encodedCount;
        bool truncated;
    };

    static L2EncodeResult packL2Group(
        uint8_t (&out)[64], const GroupKey &key, ThreadID tid,
        uint32_t codeEpoch, const std::vector<BTBEntry> &entries);
    static std::vector<BTBEntry> unpackL2Group(
        const uint8_t (&in)[64], const GroupKey &key, ThreadID tid,
        uint32_t codeEpoch);

    struct MshrEntry
    {
        GroupKey key{};
        ThreadID tid = 0;
        uint16_t asid = 0;
        bool active = false;
        bool realL2 = false;
        uint64_t reqId = 0;
        uint64_t epochSnapshot = 0;
        uint64_t readyCycle = 0;
    };

    struct PbEntry
    {
        ThreadID tid;
        uint16_t asid;
        BTBEntry entry;
    };

    struct Tgg
    {
        uint16_t asid = 0;
        std::optional<Addr> triggerPC;
        std::vector<BTBEntry> entries;
    };

    struct ThreadState
    {
        Tgg tgg;
        std::optional<uint16_t> lookupAsid;
        std::optional<uint64_t> lastPromoteCycle;
        uint64_t squashEpoch = 0;
        uint32_t codeEpoch = 0;
    };

    struct FallbackLine
    {
        ThreadID tid = 0;
        GroupPayload payload;
    };

    bool
    useRealL2() const;

    ThreadState &
    threadState(ThreadID tid);

    uint64_t
    nowCycle() const;

    GroupKey
    groupKey(Addr pc, uint16_t asid) const;

    void
    flushTggGroup(ThreadID tid, const Tgg &tgg);

    void
    triggerRegionPrefetch(ThreadID tid, uint16_t asid, Addr pc);

    void
    completeRead(MshrEntry &mshr, bool hit, const uint8_t (&payload)[64]);

    bool enqueueL2(ThreadID tid, uint32_t groupIdx, uint64_t reqId,
                   const uint8_t *writePayload);
    void completeFallbackReads(std::optional<ThreadID> tid);
    Addr groupAddress(Addr base, uint32_t groupIdx) const
    { return base + Addr(groupIdx % numVirtualGroups) * 64; }

  public:
#ifdef UNIT_TEST
    Addr testGroupAddress(Addr base, uint32_t groupIdx) const
    { return groupAddress(base, groupIdx); }
#endif

  private:
    const unsigned groupSize;
    const unsigned numVirtualGroups;
    std::vector<MshrEntry> mshrs;
    std::deque<PbEntry> pb;
    std::deque<ThreadState> threads;
    std::vector<FallbackLine> fallbackVirtualTable;
    uint64_t nextReqId = 0;

#ifdef UNIT_TEST
    L2Request testL2Request;
#else
    struct PhantomL2SenderState : public Packet::SenderState
    {
        PhantomL2SenderState(uint32_t groupIdx, uint64_t reqId, ThreadID tid)
            : groupIdx(groupIdx), reqId(reqId), tid(tid)
        {}

        uint32_t groupIdx;
        uint64_t reqId;
        ThreadID tid;
    };

    class L2Port : public RequestPort
    {
      public:
        explicit L2Port(PhantomBtbPrefetcher &owner);

      private:
        bool recvTimingResp(PacketPtr pkt) override;
        void recvReqRetry() override;
        PhantomBtbPrefetcher &owner;
    };

    bool isDraining() const { return drainState() != DrainState::Running; }
    bool hasPendingWork() const;
    void checkDrain();
    void sendL2Requests();
    std::optional<Addr> findL2Base() const;
    void scheduleFallback();
    void processFallback();

    System *const system;
    const RequestorID l2RequestorId;
    L2Port l2Port;
    std::optional<Addr> l2Base;
    std::deque<PacketPtr> l2TxQueue;
    unsigned l2Outstanding = 0;
    bool l2RetryPending = false;
    EventFunctionWrapper fallbackEvent;
#endif
};

#ifdef UNIT_TEST
} // namespace test
#endif
} // namespace gem5::branch_prediction::btb_pred

#endif // __CPU_PRED_BTB_PREFETCH_PHANTOM_HH__
