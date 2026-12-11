/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __CPU_PRED_BTB_PREFETCH_HOST_INTERFACE_HH__
#define __CPU_PRED_BTB_PREFETCH_HOST_INTERFACE_HH__

#include <optional>

#include "cpu/pred/btb/prefetch/btb_prefetch_types.hh"

namespace gem5::branch_prediction::btb_pred
{
#ifdef UNIT_TEST
namespace test
{
#endif

class BtbHostInterface
{
  public:
    virtual ~BtbHostInterface() = default;

    struct CodeIdentity
    {
        uint16_t fullAsid;
        uint32_t epoch;
    };
    struct MbtbPortState
    {
        bool busy;
        int source;
    };

    virtual CodeIdentity codeIdentity(ThreadID tid) const = 0;
    uint16_t getThreadFullAsid(ThreadID tid) const
    { return codeIdentity(tid).fullAsid; }
    uint32_t getThreadCodeEpoch(ThreadID tid) const
    { return codeIdentity(tid).epoch; }
    virtual BtbPredecodeResult predecode(const BtbPredecodeRequest &req) = 0;
    virtual bool insertMbtbEntry(ThreadID tid, uint8_t asidHash,
                                 const BTBEntry &entry, bool lowPriority) = 0;
    virtual void insertUbtbEntry(ThreadID tid, uint8_t asidHash, Addr start,
                                 const BTBEntry &entry) = 0;
    virtual std::vector<BTBEntry> lookupMbtbNoSideEffect(
        ThreadID tid, uint8_t asidHash, Addr start) = 0;
    virtual std::optional<BTBEntry> lookupUbtbNoSideEffect(
        ThreadID tid, uint8_t asidHash, Addr start) = 0;
    virtual bool queryTageDirection(ThreadID tid, uint8_t asidHash,
                                    Addr start, const BTBEntry &entry,
                                    bool &taken) = 0;
    virtual bool lookupBranchTargetForDis(ThreadID tid, uint8_t asidHash,
                                         Addr pc, const BranchInfo &branch,
                                         Addr &target) = 0;
    virtual MbtbPortState mbtbPortState() const = 0;
    bool wasMbtbBusyThisCycle() const { return mbtbPortState().busy; }
    bool isMbtbSource(int source) const
    { return source >= 0 && mbtbPortState().source == source; }
    virtual uint64_t issueInstPrefetch(const InstPrefetchRequest &req) = 0;
    virtual void cancelInstPrefetch(uint64_t) {}
    virtual bool isLineInL1I(Addr paddr, bool secure) const = 0;
    virtual bool translateAndCheckL1I(ThreadID tid, Addr vaddr, Addr &paddr,
                                     bool &resident) const = 0;
    virtual bool tryEarlyFtqRescue(ThreadID tid, FetchTargetId id,
                                   const BTBEntry &entry) = 0;
};

#ifdef UNIT_TEST
} // namespace test
#endif
} // namespace gem5::branch_prediction::btb_pred

#endif // __CPU_PRED_BTB_PREFETCH_HOST_INTERFACE_HH__
