/*
 * Copyright (c) 2001-2005 The Regents of The University of Michigan
 * Copyright (c) 2007 MIPS Technologies, Inc.
 * Copyright (c) 2020 Barkhausen Institut
 * Copyright (c) 2021 Huawei International
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef __ARCH_RISCV_TLB_HH__
#define __ARCH_RISCV_TLB_HH__

#include <array>
#include <cstdint>
#include <list>
#include <optional>
#include <vector>

#include "arch/generic/tlb.hh"
#include "arch/riscv/isa.hh"
#include "arch/riscv/pagetable.hh"
#include "arch/riscv/pma_checker.hh"
#include "arch/riscv/regs/misc.hh"
#include "arch/riscv/utility.hh"
#include "base/statistics.hh"
#include "mem/cache/replacement_policies/replaceable_entry.hh"
#include "mem/request.hh"
#include "params/RiscvTLB.hh"
#include "sim/sim_object.hh"

namespace gem5
{

class ThreadContext;

namespace replacement_policy
{
class Base;
}

/* To maintain compatibility with other architectures, we'll
   simply create an ITLB and DTLB that will point to the real TLB */
namespace RiscvISA {

class TlbReplacementPolicy;
class Walker;

class TLB : public BaseTLB
{
    typedef std::list<TlbEntry *> EntryList;

  protected:
    bool is_dtlb;
    bool is_L1tlb;
    bool isStage2;
    bool isTheSharedL2;
    bool enableL1DirectCompression;
    unsigned gMidLookupCycles;
    Tick nextMidGLookupTick = 0;
    size_t size;
    size_t sizeBack;
    size_t l2TlbL3Size;
    size_t l2TlbL2Size;
    size_t l2TlbL1Size;
    size_t l2TlbL0Size;
    size_t l2TlbSpSize;
    const unsigned l2RequestCycles;
    const unsigned l2LookupCycles;
    const unsigned l2TwoStageLookupCycles;
    const unsigned l2RefillCycles;

    uint64_t regulationNum;
    std::vector<TlbEntry> tlb;  // our TLB
    TlbEntryTrie trie;          // for quick access
    // lruSeq: Orders hits and fills within this TLB, even in the same tick.
    // The configured replacement policy decides how to use this order.
    uint64_t lruSeq;
    bool  hitInSp;
    uint64_t hitPreEntry;
    uint64_t hitPreNum;
    uint64_t RemovePreUnused;
    uint64_t AllPre;
    bool isOpenAutoNextLine;
    uint64_t forwardPreSize;
    bool openForwardPre;
    bool openBackPre;
    bool backPrePrecision;
    bool forwardPrePrecision;
    uint64_t controlNum;
    uint64_t allForwardPre;
    uint64_t removeNoUseForwardPre;
    uint64_t removeNoUseBackPre;
    uint64_t usedBackPre;
    uint64_t test_num;
    uint64_t allUsed;
    uint64_t forwardUsedPre;
    uint64_t lastVaddr;
    uint64_t lastPc;
    uint64_t traceFlag;

    struct OldPrivState
    {
        bool valid = false;
        PrivilegeMode ldst = PrivilegeMode::PRV_M;
    };

    std::vector<OldPrivState> oldPrivByThread;

    Walker *walker;

    uint64_t translationGen = 0;

    struct TlbStats : public statistics::Group
    {
        TlbStats(statistics::Group *parent);

        statistics::Scalar readHits;
        statistics::Scalar readMisses;
        statistics::Scalar readAccesses;
        statistics::Scalar writeHits;
        statistics::Scalar writeMisses;
        statistics::Scalar writeAccesses;
        /** Prefetch translations are tracked separately from demand accesses. */
        statistics::Scalar readprefetchHits;
        statistics::Scalar writeprefetchHits;
        statistics::Scalar readprefetchAccesses;
        statistics::Scalar writeprefetchAccesses;
        statistics::Scalar readprefetchMisses;
        statistics::Scalar writeprefetchMisses;
        statistics::Scalar writeHitsSquashed;
        statistics::Scalar readHitsSquashed;
        statistics::Scalar squashedInsert;
        statistics::Scalar ALLInsert;
        statistics::Scalar backHits;
        statistics::Scalar usedBackPre;
        statistics::Scalar removeNoUseBackPre;
        statistics::Scalar usedForwardPre;
        statistics::Scalar removeNoUseForwardPre;


        statistics::Scalar writeL2l0TlbMisses;
        statistics::Scalar ReadL2l0TlbMisses;
        statistics::Scalar writeL2Tlbl0Hits;
        statistics::Scalar ReadL2Tlbl0Hits;
        statistics::Vector l2TlbReadHits;
        statistics::Vector l2TlbReadMisses;
        statistics::Vector l2TlbReadAccesses;
        statistics::Vector l2TlbWriteHits;
        statistics::Vector l2TlbWriteMisses;
        statistics::Vector l2TlbWriteAccesses;
        statistics::Vector l2TlbEvictions;
        statistics::Scalar squashedInsertL2;
        statistics::Scalar ALLInsertL2;
        statistics::Scalar writeL2l0TlbSquashedHits;
        statistics::Scalar ReadL2l0TlbSquashedHits;

        statistics::Scalar l1tlbRemove;
        statistics::Scalar l1tlbEvictions;
        statistics::Scalar l1tlbUsedRemove;
        statistics::Scalar l1tlbUnusedRemove;
        statistics::Scalar l1CompressPotentialAttempts;
        statistics::Scalar l1CompressPotentialBlocks;
        statistics::Scalar l1CompressPotentialPages;
        statistics::Scalar l1CompressPotentialSavedEntries;
        statistics::Vector l1CompressPotentialPagesPerBlock;
        statistics::Scalar l1CompressedBlocks;
        statistics::Scalar l1CompressedPages;
        statistics::Scalar l1CompressedSavedEntries;
        statistics::Scalar l1CompressedLookupHits;
        statistics::Scalar l1CompressedLookupMisses;
        statistics::Scalar l1CompressedLookupFallbackHits;
        statistics::Scalar l1CompressedLookupFallbackMisses;
        statistics::Scalar l1CompressedNarrowInserts;
        statistics::Scalar l1InitialLookupHits;
        statistics::Scalar l1InitialLookupMisses;
        statistics::Scalar l1InitialCompressedHits;

        statistics::Vector l2tlbRemove;
        statistics::Vector l2tlbUsedRemove;
        statistics::Vector l2tlbUnusedRemove;


        statistics::Scalar hitPreEntry;
        statistics::Scalar hitPreNum;
        statistics::Scalar RemovePreUnused;
        statistics::Scalar AllPre;

        statistics::Formula hits;
        statistics::Formula misses;
        statistics::Formula accesses;
    } stats;

  public:
    PMAChecker *pma;
    PMP *pmp;
    ArchDBer *archDBer;

    struct TranslationContext
    {
        /** Generation of the hart-shared L2 TLB at capture time. */
        uint64_t gen = 0;
        bool twoStage = false;
        /** Page-table root and ASID/VMID the translation started under. */
        SATP satp;     // direct translations
        SATP vsatp;    // two-stage: VS root and guest ASID
        HGATP hgatp;   // two-stage: G root and VMID
        STATUS status;
        VSSTATUS vsstatus;
        PrivilegeMode pmode = PrivilegeMode::PRV_M;
        int virt = 0;

        TranslationContext()
            : satp(0), vsatp(0), hgatp(0), status(0), vsstatus(0)
        {}

        bool operator==(const TranslationContext &o) const;
        bool operator!=(const TranslationContext &o) const
        {
            return !(*this == o);
        }
    };

    /** Snapshot of the context `req` is currently translated under. */
    TranslationContext captureTranslationContext(ThreadContext *tc,
                                                 const RequestPtr &req,
                                                 BaseMMU::Mode mode);
    /** True while `ctx` still describes the live translation state. */
    bool translationContextValid(const TranslationContext &ctx,
                                 ThreadContext *tc, const RequestPtr &req,
                                 BaseMMU::Mode mode);

    void effectiveTwoStagePriv(ThreadContext *tc, const RequestPtr &req,
                               BaseMMU::Mode mode, int &virt,
                               PrivilegeMode &pmode);

    static TlbEntry buildAllStageEntry(Addr vaddr, Addr gpaddr, Addr hpa,
                                       const StageLeaf &vs_leaf,
                                       const StageLeaf &g_leaf,
                                       uint16_t asid, uint16_t vmid);

    /** Current value of the hart-shared invalidation generation. */
    uint64_t getTranslationGen() const { return translationGen; }
    /** Invalidate every translation result captured before this call. */
    void advanceTranslationGen() { translationGen++; }

  public:
    typedef RiscvTLBParams Params;
    TLB(const Params &p);

    Walker *getWalker();

    void takeOverFrom(BaseTLB *old) override {}

    TlbEntry *insert(Addr vpn, const TlbEntry &entry, bool suqashed_update, uint8_t translateMode);
    TlbEntry *insertForwardPre(Addr vpn, const TlbEntry &entry);
    TlbEntry *insertBackPre(Addr vpn, const TlbEntry &entry);
    TlbEntry *L2TLBInsert(Addr vpn, const TlbEntry &entry, int level,
                          int choose, unsigned pte_index,
                          bool squashed_update, uint8_t translateMode);

    enum class FenceKind : uint8_t
    {
        SfenceHS = 0,
        SfenceVS = 1,
        HfenceVVMA = 2,
        HfenceGVMA = 3,
    };

    void flushAll() override;
    void demapPage(Addr vaddr, uint64_t asn) override;
    void demapLocal(Addr vaddr, uint64_t asid);
    void flushLocal();
    void demapPageL2(Addr vaddr,uint64_t asn);
    void demapFenceLocal(FenceKind kind, Addr addr, uint16_t id,
                         uint16_t cur_vmid, bool all_addr, bool all_id);
    void demapFenceL2(FenceKind kind, Addr addr, uint16_t id,
                      uint16_t cur_vmid, bool all_addr, bool all_id);

    Fault checkPermissions(STATUS status, PrivilegeMode pmode, Addr vaddr, BaseMMU::Mode mode, PTE pte,
                           Addr gpaddr, bool G);
    Fault checkGuestPermissions(STATUS status, PrivilegeMode pmode, Addr vaddr,
                      BaseMMU::Mode mode, PTESv39 pte);
    std::pair<bool, Fault> checkGPermissions(STATUS status, Addr vaddr, Addr gpaddr, BaseMMU::Mode mode, PTE pte,
                                             bool h_inst);
    static bool checkGTableReadPerm(STATUS status, const PTE &pte);
    static bool pteNeedsADUpdate(const PTE &pte, BaseMMU::Mode mode);
    TlbEntry *lookupGStageL2(Addr gpa, uint16_t vmid, uint8_t hgatp_mode);
    Tick reserveGStageLookupTick(Tick now, Tick period);
    Fault createPagefault(Addr vaddr, Addr gPaddr,BaseMMU::Mode mode,bool G);

    PrivilegeMode getMemPriv(ThreadContext *tc, BaseMMU::Mode mode);
    PrivilegeMode currentMemPriv(ThreadContext *tc, BaseMMU::Mode mode);

    // Checkpointing
    void serialize(CheckpointOut &cp) const override;
    void unserialize(CheckpointIn &cp) override;

    /**
     * Get the table walker port. This is used for
     * migrating port connections during a CPU takeOverFrom()
     * call. For architectures that do not have a table walker,
     * NULL is returned, hence the use of a pointer rather than a
     * reference. For RISC-V this method will always return a valid
     * port pointer.
     *
     * @return A pointer to the walker port
     */
    Port *getTableWalkerPort() override;

    Addr getEntryPaddr(const TlbEntry *entry, Addr vaddr) const;
    bool refillHintMaySatisfy(const RequestPtr &req, ThreadContext *tc,
                              BaseMMU::Mode mode, const TlbEntry &entry,
                              uint8_t translateMode) const;
    TlbEntry *lookupL1CompressedFallback(Addr vaddr, uint16_t asid,
                                         uint8_t translateMode,
                                         const TlbEntry *missed_entry);
    TlbEntry *prepareL1CompressedInsert(const TlbEntry &entry,
                                        uint8_t translateMode);
    bool buildL1CompressedEntry(Addr vaddr, const TlbEntry &base_entry,
                                const std::array<PTE, l2tlbLineSize> &ptes,
                                uint8_t translateMode, int level,
                                TlbEntry &compressed_entry) const;
    bool buildSingleL1CompressedEntry(Addr vaddr, const TlbEntry &base_entry,
                                      uint8_t translateMode,
                                      TlbEntry &compressed_entry) const;
    bool isL1DirectCompressionEnabled() const { return enableL1DirectCompression; }
    bool isDataTlb() const { return is_dtlb; }
    unsigned getL2LookupCycles() const { return l2LookupCycles; }
    unsigned getL2RefillCycles() const { return l2RefillCycles; }
    Addr translateWithTLB(Addr vaddr, uint16_t asid, BaseMMU::Mode mode, uint8_t translateMode);
    void recordL1CompressionPotential(Addr vaddr, PTE base_pte,
                                      const std::array<PTE, l2tlbLineSize> &ptes,
                                      uint8_t translateMode, int level);
    void recordL1CompressedEntry(const TlbEntry &entry);

    Fault L2TLBPagefault(Addr vaddr, BaseMMU::Mode mode, const RequestPtr &req, bool is_pre, bool is_back_pre);

    Fault L2TLBCheck(PTE pte, int level, STATUS status, PrivilegeMode pmode, Addr vaddr, BaseMMU::Mode mode,
                     const RequestPtr &req, bool is_pre, bool is_back_pre);
    bool checkPrePrecision(uint64_t &removeNoUsePre, uint64_t &usedPre);
    void sendPreHitOnHitRequest(TlbEntry *e_pre_1, TlbEntry *e_pre_2, const RequestPtr &req, Addr pre_block,
                                uint16_t asid, bool forward, int check_level, STATUS status, PrivilegeMode pmode,
                                BaseMMU::Mode mode, ThreadContext *tc, BaseMMU::Translation *translation);
    std::pair<bool, Fault> L2TLBSendRequest(Fault fault, TlbEntry *e_l2tlb, const RequestPtr &req,
                                            ThreadContext *tc, BaseMMU::Translation *translation,
                                            BaseMMU::Mode mode, Addr vaddr, bool &delayed, int level,
                                            bool from_miss_queue = false);
    bool retryTimingPtwMiss(ThreadContext *tc, BaseMMU::Translation *translation,
                            const RequestPtr &req, BaseMMU::Mode mode,
                            bool from_miss_queue = true);

    Fault translateAtomic(const RequestPtr &req,
                          ThreadContext *tc, BaseMMU::Mode mode) override;
    void translateTiming(const RequestPtr &req, ThreadContext *tc,
                         BaseMMU::Translation *translation,
                         BaseMMU::Mode mode) override;
    void configVmodeInTLB(const RequestPtr &req, ThreadContext *tc,
                      BaseMMU::Mode mode);
    void configFunctional(const RequestPtr &req, ThreadContext *tc,
                       BaseMMU::Mode mode);
    Fault translateFunctional(const RequestPtr &req, ThreadContext *tc,
                              BaseMMU::Mode mode) override;
    void  translateFunctional(const RequestPtr &req, ThreadContext *tc,
                              BaseMMU::Translation *translation, BaseMMU::Mode mode) override;
    Fault finalizePhysical(const RequestPtr &req, ThreadContext *tc,
                           BaseMMU::Mode mode) const override;
    Fault checkPhysicalAccess(const RequestPtr &req, ThreadContext *tc,
                              BaseMMU::Mode mode) override;
    TlbEntry *lookup(Addr vpn, uint16_t asid, BaseMMU::Mode mode, bool hidden,
                     bool sign_used, uint8_t translateMode,
                     bool is_prefetch = false);
    TlbEntry *lookupForwardPre(Addr vpn, uint64_t asid, bool hidden);
    TlbEntry *lookupBackPre(Addr vpn, uint64_t asid, bool hidden);
    bool autoOpenNextline();
    TlbEntry *lookupL2TLB(Addr vpn, uint16_t asid, BaseMMU::Mode mode, bool hidden, int f_level, bool sign_used,
                          uint8_t translateMode);

    void setOldPriv(ThreadContext *tc);
    void useNewPriv(ThreadContext *tc);


    std::vector<TlbEntry> tlbL2L3;  // our TLB
    TlbEntryTrie trieL2L3;          // for next line

    std::vector<TlbEntry> tlbL2L2;  // our TLB
    TlbEntryTrie trieL2L2;          // for next line

    std::vector<TlbEntry> tlbL2L1;  // our TLB
    TlbEntryTrie trieL2L1;          // for next line

    std::vector<TlbEntry> tlbL2L0;  // our TLB
    TlbEntryTrie trieL2L0;          // for next line

    std::vector<TlbEntry> tlbL2Sp;  // our TLB
    TlbEntryTrie trieL2sp;          // for next line


    std::vector<TlbEntry> forwardPre;
    TlbEntryTrie trieForwardPre;
    EntryList freeListForwardPre;

    std::vector<TlbEntry> backPre;
    TlbEntryTrie trieBackPre;
    EntryList freeListBackPre;

    // The three superpage levels share one storage bank and trie.
    const std::array<TlbEntry *, L_L2SUM - 1> l2Tlb = {
        tlbL2L3.data(), tlbL2L2.data(), tlbL2L1.data(), tlbL2L0.data(),
        tlbL2Sp.data(), tlbL2Sp.data(), tlbL2Sp.data()
    };
    const std::array<size_t, L_L2SUM - 1> l2TlbSize = {
        l2TlbL3Size, l2TlbL2Size, l2TlbL1Size, l2TlbL0Size,
        l2TlbSpSize, l2TlbSpSize, l2TlbSpSize
    };
    const std::array<TlbEntryTrie *, L_L2SUM - 1> l2Trie = {
        &trieL2L3, &trieL2L2, &trieL2L1, &trieL2L0,
        &trieL2sp, &trieL2sp, &trieL2sp
    };

  private:
    // Replacement data belongs to a physical slot or PTE line, independent
    // of the translation currently stored there.
    struct ReplacementTable
    {
        ReplacementTable(replacement_policy::Base *policy, size_t units,
                         size_t ways, const char *table_name);

        void reset(size_t unit, uint64_t sequence);
        void touch(size_t unit, uint64_t sequence);
        void invalidate(size_t unit);
        size_t getVictim(size_t first, size_t ways);

        replacement_policy::Base *const policy;
        const TlbReplacementPolicy *const tlbPolicy;
        std::vector<ReplaceableEntry> entries;
    };

    ReplacementTable l1Replacement;
    std::array<std::optional<ReplacementTable>, L_L2sp3> l2Replacement;

    size_t l2Ways(int level) const;
    void initL2Replacement(int level, replacement_policy::Base *policy,
                           const char *bank_name);
    ReplacementTable &l2ReplacementFor(int level);
    size_t l2ReplacementUnit(const TlbEntry *entry, int level) const;
    size_t l1RefillWay();
    void touchL1(TlbEntry &entry);

    uint64_t nextSeq() { return ++lruSeq; }
    /** The L2 TLB this TLB's walkers share (ourselves when isStage2). */
    TLB *sharedL2() { return (isStage2 || isTheSharedL2) ?
            this : static_cast<TLB *>(nextLevel()); }
    void evictForwardPre();
    void evictBackPre();

    size_t l2RefillLine(int level, Addr vpn);
    TlbEntry *L2TLBInsertIn(Addr vpn, const TlbEntry &entry, int choose,
                            unsigned pte_index, bool squashed_update,
                            uint8_t translateMode);

    void remove(size_t idx);
    void removeForwardPre(size_t idx);
    void removeBackPre(size_t idx);
    void l2TLBRemove(size_t idx, int choose);
    bool hasTwoStageTranslation(ThreadContext *tc, const RequestPtr &req, BaseMMU::Mode mode);
    bool useTwoStageRoute(ThreadContext *tc, const RequestPtr &req,
                          BaseMMU::Mode mode);
    MMUMode isaMMUCheck(ThreadContext *tc, Addr vaddr, BaseMMU::Mode mode);

    bool scheduleL2Lookup(const RequestPtr &req, ThreadContext *tc,
                          BaseMMU::Translation *translation,
                          BaseMMU::Mode mode);
    Fault translate(const RequestPtr &req, ThreadContext *tc,
                    BaseMMU::Translation *translation, BaseMMU::Mode mode,
                    bool &delayed, bool from_miss_queue = false,
                    bool resume_l2_lookup = false);
    Fault doTwoStageTranslate(const RequestPtr &req, ThreadContext *tc,
                      BaseMMU::Translation *translation, BaseMMU::Mode mode,
                      bool &delayed, bool from_miss_queue,
                      bool resume_l2_lookup,
                      const std::optional<TlbEntry> *vs_result = nullptr);
    std::pair<int, Fault> checkHL1Tlb(const RequestPtr &req, ThreadContext *tc,
                                      BaseMMU::Mode mode);
    std::pair<bool, Fault> prepareTwoStageL2(
        const RequestPtr &req, ThreadContext *tc,
        BaseMMU::Translation *translation, BaseMMU::Mode mode,
        bool from_miss_queue, const std::optional<TlbEntry> *vs_result);
    void scheduleMissQueueGStageLookup(
        const RequestPtr &req, ThreadContext *tc,
        BaseMMU::Translation *translation, BaseMMU::Mode mode,
        const TlbEntry *vs_entry);
    Fault doTranslate(const RequestPtr &req, ThreadContext *tc,
                      BaseMMU::Translation *translation, BaseMMU::Mode mode,
                      bool &delayed, bool from_miss_queue,
                      bool resume_l2_lookup);

};

} // namespace RiscvISA
} // namespace gem5

#endif // __RISCV_MEMORY_HH__
