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

#include "arch/riscv/tlb.hh"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "arch/riscv/faults.hh"
#include "arch/riscv/mmu.hh"
#include "arch/riscv/page_size.hh"
#include "arch/riscv/pagetable.hh"
#include "arch/riscv/pagetable_walker.hh"
#include "arch/riscv/pma_checker.hh"
#include "arch/riscv/pmp.hh"
#include "arch/riscv/pra_constants.hh"
#include "arch/riscv/tlb_replacement_policies/base.hh"
#include "arch/riscv/tlb_replacement_policies/tree_plru_rp.hh"
#include "arch/riscv/utility.hh"
#include "base/cprintf.hh"
#include "base/inifile.hh"
#include "base/intmath.hh"
#include "base/str.hh"
#include "base/trace.hh"
#include "base/types.hh"
#include "cpu/thread_context.hh"
#include "debug/TLB.hh"
#include "debug/TLBGPre.hh"
#include "debug/TLBVerbose.hh"
#include "debug/TLBVerbose3.hh"
#include "debug/TLBVerbosel2.hh"
#include "debug/TLBtrace.hh"
#include "debug/autoNextline.hh"
#include "mem/page_table.hh"
#include "mem/request.hh"
#include "params/RiscvTLB.hh"
#include "regs/misc.hh"
#include "sim/eventq.hh"
#include "sim/full_system.hh"
#include "sim/process.hh"
#include "sim/system.hh"

namespace gem5
{

using namespace RiscvISA;

static constexpr size_t L2L1Ways = 2;
static constexpr size_t L2L0Ways = 4;

///////////////////////////////////////////////////////////////////////
//
//  RISC-V TLB
//

static Addr
buildKey(Addr vpn, uint16_t asid, uint8_t translateMode)
{
    return (static_cast<Addr>(asid) << 48) | (static_cast<Addr>(translateMode & 0x3) << 46) |
           ((vpn >> PGSHFT) & (((uint64_t)1 << 46) - 1));
}

static Addr
tlbKeyComparableVaddr(Addr vaddr)
{
    return ((vaddr >> PGSHFT) & ((static_cast<Addr>(1) << 46) - 1))
           << PGSHFT;
}

static Addr
tlbKeyComparablePageBase(Addr vaddr, unsigned log_bytes)
{
    const Addr normalized_vaddr = tlbKeyComparableVaddr(vaddr);
    return (normalized_vaddr >> log_bytes) << log_bytes;
}

static Addr
l1CompressedBlockBase(Addr vaddr)
{
    return tlbKeyComparablePageBase(vaddr, PGSHFT + L2TLB_BLK_OFFSET);
}

static bool
isCompressibleLeafPte(PTE pte)
{
    return pte.v && !(!pte.r && pte.w) && (pte.r || pte.x);
}

static bool
hasSameCompressionAttrs(PTE lhs, PTE rhs)
{
    return lhs.r == rhs.r && lhs.w == rhs.w && lhs.x == rhs.x &&
           lhs.u == rhs.u && lhs.g == rhs.g && lhs.a == rhs.a &&
           lhs.d == rhs.d;
}

static int
firstValidIdx(uint8_t valid_idx)
{
    for (int i = 0; i < l2tlbLineSize; i++) {
        if (valid_idx & (1 << i))
            return i;
    }
    return -1;
}

TLB::ReplacementTable::ReplacementTable(replacement_policy::Base *policy,
                                        size_t units, size_t ways,
                                        const char *table_name)
    : policy(policy),
      tlbPolicy(dynamic_cast<TlbReplacementPolicy *>(policy)),
      entries(units)
{
    if (units == 0)
        return;

    fatal_if(!policy, "%s requires a replacement policy", table_name);
    const auto *tree = dynamic_cast<const TlbTreePLRU *>(tlbPolicy);
    fatal_if(tree && tree->getNumLeaves() != ways,
             "%s (%s): Tree-PLRU num_leaves=%u, expected %u ways",
             policy->name(), table_name, tree->getNumLeaves(), ways);

    for (auto &entry : entries)
        entry.replacementData = policy->instantiateEntry();
}

void
TLB::ReplacementTable::reset(size_t unit, uint64_t sequence)
{
    const auto &data = entries[unit].replacementData;
    // Cache policies use the packet-free overload.
    if (tlbPolicy)
        tlbPolicy->resetOnFill(data, {sequence});
    else
        policy->reset(data);
}

void
TLB::ReplacementTable::touch(size_t unit, uint64_t sequence)
{
    const auto &data = entries[unit].replacementData;
    if (tlbPolicy)
        tlbPolicy->touchOnHit(data, {sequence});
    else
        policy->touch(data);
}

void
TLB::ReplacementTable::invalidate(size_t unit)
{
    policy->invalidate(entries[unit].replacementData);
}

size_t
TLB::ReplacementTable::getVictim(size_t first, size_t ways)
{
    ReplacementCandidates candidates;
    candidates.reserve(ways);
    for (size_t unit = first; unit < first + ways; ++unit)
        candidates.push_back(&entries[unit]);
    return policy->getVictim(candidates) - entries.data();
}

size_t
TLB::l2Ways(int level) const
{
    if (level == L_L2L1)
        return L2L1Ways;
    if (level == L_L2L0)
        return L2L0Ways;
    return l2TlbSize[level - 1];
}

void
TLB::initL2Replacement(int level, replacement_policy::Base *policy,
                       const char *bank_name)
{
    const int bank = level - 1;
    const size_t lines = l2TlbSize[bank];
    const size_t ways = l2Ways(level);
    if (level == L_L2L1 || level == L_L2L0) {
        fatal_if(lines < ways || lines % ways || !isPowerOf2(lines / ways),
                 "L2 TLB bank %d needs %d ways and a power-of-two set count",
                 level, ways);
    }
    // Instantiation follows set and way order, just like victim candidates.
    l2Replacement[bank].emplace(policy, lines, ways, bank_name);
}

TLB::ReplacementTable &
TLB::l2ReplacementFor(int level)
{
    // All superpage sizes share the same storage and replacement state.
    return *l2Replacement[std::min(level, static_cast<int>(L_L2sp3)) - 1];
}

size_t
TLB::l2ReplacementUnit(const TlbEntry *entry, int level) const
{
    return (entry - l2Tlb[level - 1]) / l2tlbPtesPerEntry(level);
}

size_t
TLB::l1RefillWay()
{
    // L1 is fully associative: array indices are the ways of set 0.
    // As in TLBStorage, the policy selects a way even during cold fills.
    const size_t way = l1Replacement.getVictim(0, tlb.size());
    if (tlb[way].trieHandle) {
        stats.l1tlbEvictions++;
        remove(way);
    }
    return way;
}

void
TLB::touchL1(TlbEntry &entry)
{
    // Compressed lookup independently uses this order to select a match.
    entry.lruSeq = nextSeq();
    l1Replacement.touch(&entry - tlb.data(), entry.lruSeq);
}

TLB::TLB(const Params &p) :
    BaseTLB(p), is_dtlb(p.is_dtlb),is_L1tlb(p.is_L1tlb),isStage2(p.is_stage2),
    isTheSharedL2(p.is_the_sharedL2),
    enableL1DirectCompression(p.enable_l1_direct_compression),
    gMidLookupCycles(p.g_mid_lookup_cycles),
    size(p.size),sizeBack(32),
    l2TlbL3Size(p.l2tlb_l3_size),
    l2TlbL2Size(p.l2tlb_l2_size),l2TlbL1Size(p.l2tlb_l1_size),
    l2TlbL0Size(p.l2tlb_l0_size),l2TlbSpSize(p.l2tlb_sp_size),
    l2RequestCycles(p.is_dtlb ? p.dtlb_l2_request_cycles :
                               p.itlb_l2_request_cycles),
    l2LookupCycles(p.l2_lookup_cycles),
    l2TwoStageLookupCycles(p.l2_two_stage_lookup_cycles),
    l2RefillCycles(p.is_dtlb ? p.dtlb_l2_refill_cycles :
                              p.itlb_l2_refill_cycles),
    regulationNum(p.regulation_num),
    tlb(size),lruSeq(0),hitInSp(false),
    hitPreEntry(0),hitPreNum(0),
    RemovePreUnused(0),AllPre(0),
    isOpenAutoNextLine(p.is_open_nextline),
    forwardPreSize(p.forward_pre_size),openForwardPre(p.open_forward_pre),
    openBackPre(p.open_back_pre),
    backPrePrecision(p.initial_back_pre_precision_value),
    forwardPrePrecision(p.initial_forward_pre_precision_value),
    controlNum(0),
    allForwardPre(0),removeNoUseForwardPre(0),removeNoUseBackPre(0),
    usedBackPre(0),test_num(0),allUsed(0),forwardUsedPre(0),
    lastVaddr(0),lastPc(0), traceFlag(false),
    stats(this), pma(p.pma_checker),
    pmp(p.pmp),
    archDBer(p.arch_db),
    tlbL2L3(l2TlbL3Size),tlbL2L2(l2TlbL2Size),
    tlbL2L1(l2TlbL1Size *l2tlbLineSize),tlbL2L0(l2TlbL0Size *l2tlbLineSize),
    tlbL2Sp(l2TlbSpSize),
    forwardPre(forwardPreSize),backPre(32),
    l1Replacement(p.replacement_policy, is_L1tlb ? size : 0, size, "L1 TLB")
{
    if (is_L1tlb) {
        DPRINTF(TLBVerbose, "tlb11\n");
        walker = p.walker;
        TLB *l2tlb;
        if (isStage2) {
            l2tlb = this;
        } else {
            l2tlb = static_cast<TLB *>(nextLevel());
        }
        walker->setL2TLB(l2tlb);
        DPRINTF(TLBVerbose, "tlb11 tlb_size %d size() %d\n", size, tlb.size());

    }
    if (isStage2 || isTheSharedL2) {
        DPRINTF(TLBVerbose, "tlbL2\n");

        initL2Replacement(L_L2L3, p.l2_l3_replacement_policy, "L2 TLB L3");
        initL2Replacement(L_L2L2, p.l2_l2_replacement_policy, "L2 TLB L2");
        initL2Replacement(L_L2L1, p.l2_l1_replacement_policy, "L2 TLB L1");
        initL2Replacement(L_L2L0, p.l2_l0_replacement_policy, "L2 TLB L0");
        initL2Replacement(L_L2sp3, p.l2_sp_replacement_policy, "L2 TLB superpage");

        for (size_t x_g = 0; x_g < forwardPreSize; x_g++) {
            forwardPre[x_g].trieHandle = nullptr;
            freeListForwardPre.push_back(&forwardPre[x_g]);
        }
        for (size_t x_f = 0; x_f < 32; x_f++) {
            backPre[x_f].trieHandle = nullptr;
            freeListBackPre.push_back(&backPre[x_f]);
        }
        DPRINTF(TLBVerbose, "l2l3.size() %d l2l2.size() %d l2l1.size() %d l2l0.size() %d l2sp.size() %d\n",
                tlbL2L3.size(), tlbL2L2.size(), tlbL2L1.size(), tlbL2L0.size(), tlbL2Sp.size());
        DPRINTF(TLBVerbose,
                "tlbl2 size l2tlb_l3_size %d l2tlb_l2_size %d l2tlb_l1_size "
                "%d l2tlb_l0_size %d l2tlb_sp_size %d\n",
                l2TlbL3Size, l2TlbL2Size, l2TlbL1Size, l2TlbL0Size, l2TlbSpSize);
    }
}

Walker *
TLB::getWalker()
{
    return walker;
}

void
TLB::evictForwardPre()
{
    size_t lru = 0;
    for (size_t i = 1; i < forwardPreSize; i++) {
        if (forwardPre[i].lruSeq < forwardPre[lru].lruSeq) {
            lru = i;
        }
    }
    removeForwardPre(lru);
}

void
TLB::evictBackPre()
{
    size_t lru = 0;
    for (size_t i = 1; i < sizeBack; i++) {
        if (backPre[i].lruSeq < backPre[lru].lruSeq) {
            lru = i;
        }
    }
    removeBackPre(lru);
}

size_t
TLB::l2RefillLine(int level, Addr vpn)
{
    const size_t lines = l2TlbSize[level - 1];
    size_t first = 0;
    const size_t ways = l2Ways(level);
    if (level == L_L2L1 || level == L_L2L0) {
        const unsigned shift = PageShift + L2TLB_BLK_OFFSET +
                               (level == L_L2L1 ? LEVEL_BITS : 0);
        const size_t set = (vpn >> shift) & (lines / ways - 1);
        first = set * ways;
    }

    const unsigned ptes_per_entry = l2tlbPtesPerEntry(level);
    const auto *slots = l2Tlb[level - 1];
    for (size_t line = first; line < first + ways; ++line) {
        // A line's first trie handle serves as its valid bit.
        if (!slots[line * ptes_per_entry].trieHandle)
            return line;
    }

    const size_t victim = l2ReplacementFor(level).getVictim(first, ways);
    // Superpage sizes share one bank and one eviction counter.
    const int stats_level = std::min(level, static_cast<int>(L_L2sp3));
    stats.l2TlbEvictions[stats_level]++;
    l2TLBRemove(victim * ptes_per_entry,
                std::min(level, static_cast<int>(L_L2sp3)));
    return victim;
}

TlbEntry *
TLB::lookup(Addr vpn, uint16_t asid, BaseMMU::Mode mode, bool hidden,
            bool sign_used, uint8_t translateMode, bool is_prefetch)
{
    TlbEntry *entry = trie.lookup(buildKey(vpn, asid, translateMode));
    if (!hidden && entry && entry->isCompressed) {
        const uint8_t sub_idx = (vpn >> PageShift) & VADDR_CHOOSE_MASK;
        if (!(entry->validIdx & (1 << sub_idx))) {
            TlbEntry *fallback_entry =
                lookupL1CompressedFallback(vpn, asid, translateMode, entry);
            if (fallback_entry) {
                entry = fallback_entry;
                if (!hidden && !is_prefetch) {
                    stats.l1CompressedLookupHits++;
                    stats.l1CompressedLookupFallbackHits++;
                }
            } else {
                if (!hidden && !is_prefetch) {
                    stats.l1CompressedLookupMisses++;
                    stats.l1CompressedLookupFallbackMisses++;
                }
                entry = nullptr;
            }
        } else if (!hidden && !is_prefetch) {
            if (entry->l1CompressedNarrow)
                stats.l1CompressedLookupFallbackHits++;
            stats.l1CompressedLookupHits++;
        }
    }

    if (!hidden) {
        if (entry)
            touchL1(*entry);

        if (is_prefetch) {
            if (mode == BaseMMU::Write)
                stats.writeprefetchAccesses++;
            else
                stats.readprefetchAccesses++;
        } else {
            if (mode == BaseMMU::Write)
                stats.writeAccesses++;
            else
                stats.readAccesses++;
        }

        if (!entry) {
            if (is_prefetch) {
                if (mode == BaseMMU::Write)
                    stats.writeprefetchMisses++;
                else
                    stats.readprefetchMisses++;
            } else {
                if (mode == BaseMMU::Write)
                    stats.writeMisses++;
                else
                    stats.readMisses++;
            }
        }
        else {
            if (is_prefetch) {
                if (mode == BaseMMU::Write)
                    stats.writeprefetchHits++;
                else
                    stats.readprefetchHits++;
            } else {
                if (mode == BaseMMU::Write)
                    stats.writeHits++;
                else
                    stats.readHits++;
            }
        }

        if (entry && !is_prefetch) {
            if (entry->isSquashed) {
                if (mode == BaseMMU::Write)
                    stats.writeHitsSquashed++;
                else
                    stats.readHitsSquashed++;
            }
        }

        DPRINTF(TLBVerbose, "lookup(vpn=%#x, asid=%#x): %s ppn %#x\n",
                vpn, asid, entry ? "hit" : "miss", entry ? entry->paddr : 0);
    }
    if (sign_used) {
        if (entry) {
            entry->used = true;
        }
    }

    return entry;
}
TlbEntry *
TLB::lookupForwardPre(Addr vpn, uint64_t asid, bool hidden)
{
    TlbEntry *entry = trieForwardPre.lookup(buildKey(vpn, asid, 0));
    if (!hidden) {
        if (entry) {
            entry->lruSeq = nextSeq();
            entry->used = true;
        }
    }
    return entry;
}

TlbEntry *
TLB::lookupBackPre(Addr vpn, uint64_t asid, bool hidden)
{
    TlbEntry *entry = trieBackPre.lookup(buildKey(vpn, asid, 0));
    if (!hidden) {
        if (entry) {
            entry->lruSeq = nextSeq();
            entry->used = true;
            stats.backHits++;
        }
    }
    return entry;
}

bool
TLB::autoOpenNextline()
{
    TLB *l2tlb;

    if (isStage2) {
        l2tlb = this;
    } else {
        l2tlb = static_cast<TLB *>(nextLevel());
    }

    int pre_num_c = l2tlb->AllPre;
    int removePreUnused_c = l2tlb->RemovePreUnused;

    bool auto_nextline = true;
    double precision = (double)((pre_num_c - removePreUnused_c) / (pre_num_c + 1));
    if (isOpenAutoNextLine) {
        if (removePreUnused_c > regulationNum) {
            if (precision < nextlinePrecision) {
                DPRINTF(autoNextline, "pre_num %d removePreUnused %d precision %f\n", pre_num_c, removePreUnused_c,
                        precision);
                auto_nextline = false;
            }
        }
    }
    return auto_nextline;
}

TlbEntry *
TLB::lookupL2TLB(Addr vpn, uint16_t asid, BaseMMU::Mode mode, bool hidden, int f_level, bool sign_used,
                 uint8_t translateMode)
{
    Addr tem;
    // f_vpnl2l? : vpn[3] vpn[2] vpn[1] vpn[0] offset
    // f_vpnl2l3 : vpn[3]   0      0      0       0
    // f_vpnl2l2 : vpn[3] vpn[2]   0      0       0
    // f_vpnl2l1 : vpn[3] vpn[2] vpn[1]   0       0
    // f_vpnl2l0 : vpn[3] vpn[2] vpn[1] vpn[0]    0
    tem = vpn >> PageShift;
    Addr f_vpnl2l3 = (tem >> 3 * LEVEL_BITS) << (PageShift + 3 * LEVEL_BITS);
    Addr f_vpnl2l2 = (tem >> 2 * LEVEL_BITS) << (PageShift + 2 * LEVEL_BITS);
    Addr f_vpnl2l1 = (tem >> 1 * LEVEL_BITS) << (PageShift + 1 * LEVEL_BITS);
    Addr f_vpnl2l0 = (tem >> 0 * LEVEL_BITS) << (PageShift + 0 * LEVEL_BITS);
    DPRINTF(TLB, "f_vpnl2l3 %#x f_vpnl2l2 %#x f_vpnl2l1 %#x f_vpnl2l0 %#x vpn %#x\n",
            f_vpnl2l3, f_vpnl2l2, f_vpnl2l1, f_vpnl2l0, vpn);

    tem = vpn >> (PageShift + L2TLB_BLK_OFFSET);
    Addr vpnl2l1 = (tem >> 1 * LEVEL_BITS) << (PageShift + 1 * LEVEL_BITS + L2TLB_BLK_OFFSET);
    Addr vpnl2l0 = (tem >> 0 * LEVEL_BITS) << (PageShift + 0 * LEVEL_BITS + L2TLB_BLK_OFFSET);

    Addr step;
    int i;

    TlbEntry *entry_l2 = nullptr;

    if (is_L1tlb && !isStage2)
        panic("wrong in tlb config\n");

    if (f_level == L_L2L3) {
        DPRINTF(TLB, "look up l2tlb in l2l3\n");
        TlbEntry *entry_l2l3 = trieL2L3.lookup(buildKey(f_vpnl2l3, asid, translateMode));
        entry_l2 = entry_l2l3;
    }
    if (f_level == L_L2L2) {
        DPRINTF(TLB, "look up l2tlb in l2l2 key %#x\n", buildKey(f_vpnl2l2, asid, translateMode));
        TlbEntry *entry_l2l2 = trieL2L2.lookup(buildKey(f_vpnl2l2, asid, translateMode));
        entry_l2 = entry_l2l2;
    }
    if (f_level == L_L2L1) {
        DPRINTF(TLB, "look up l2tlb in l2l1\n");
        TlbEntry *entry_l2l1 = trieL2L1.lookup(buildKey(f_vpnl2l1, asid, translateMode));
        entry_l2 = entry_l2l1;
        if (!hidden && entry_l2l1) {
            constexpr Addr stride = Addr(1) << (PageShift + LEVEL_BITS);
            constexpr unsigned prefix_width =
                TlbEntryTrie::MaxBits - LEVEL_BITS;
            for (int i = 0; i < l2tlbLineSize; ++i) {
                const Addr addr = vpnl2l1 + stride * i;
                panic_if(!trieL2L1.lookup(buildKey(addr, asid, translateMode),
                                          prefix_width),
                         "L2 TLB L1 line %#x is missing PTE %#x", vpnl2l1,
                         addr);
            }
        }
    }
    if (f_level == L_L2L0) {
        DPRINTF(TLB, "look up l2tlb in l2l0\n");
        TlbEntry *entry_l2l0 = trieL2L0.lookup(buildKey(vpn, asid, translateMode));
        entry_l2 = entry_l2l0;
        step = 0x1000;
        bool write_sign = false;
        if (entry_l2l0) {
            if (sign_used) {
                if (entry_l2l0->isPre && (!entry_l2l0->preSign)) {
                    write_sign = true;
                    stats.hitPreEntry++;
                    hitPreEntry++;
                }
                if (entry_l2l0->isPre) {
                    stats.hitPreNum++;
                    hitPreNum++;
                }
            }
            for (i = 0; i < l2tlbLineSize; i++) {
                TlbEntry *m_entry_l2l0 = trieL2L0.lookup(buildKey((vpnl2l0 + step * i), asid, translateMode));
                if (m_entry_l2l0 == nullptr) {
                    DPRINTF(TLB, "l2l0 vaddr basic %#x vaddr %#x\n", vpnl2l0, vpnl2l0 + step * i);
                    panic("l2l0 TLB link num is empty\n");
                }
                if (write_sign)
                    m_entry_l2l0->preSign = true;
            }
            if (!hidden) {
                if (mode == BaseMMU::Write) {
                    stats.writeL2Tlbl0Hits++;
                } else {
                    stats.ReadL2Tlbl0Hits++;
                }
                if (entry_l2l0->isSquashed) {
                    if (mode == BaseMMU::Write) {
                        stats.writeL2l0TlbSquashedHits++;
                    } else {
                        stats.ReadL2l0TlbSquashedHits++;
                    }
                }
            }
        } else if (!hidden) {
            if (mode == BaseMMU::Write) {
                stats.writeL2l0TlbMisses++;
            } else {
                stats.ReadL2l0TlbMisses++;
            }
        }
    }
    if (f_level == L_L2sp3) {
        DPRINTF(TLB, "look up l2tlb in l2sp3\n");
        constexpr unsigned prefix_width =
            TlbEntryTrie::MaxBits - 3 * LEVEL_BITS;
        TlbEntry *entry_l2sp3 = trieL2sp.lookup(
            buildKey(f_vpnl2l3, asid, translateMode), prefix_width);
        entry_l2 = entry_l2sp3;
    }
    if (f_level == L_L2sp2) {
        DPRINTF(TLB, "look up l2tlb in l2sp2\n");
        constexpr unsigned prefix_width =
            TlbEntryTrie::MaxBits - 2 * LEVEL_BITS;
        TlbEntry *entry_l2sp2 = trieL2sp.lookup(
            buildKey(f_vpnl2l2, asid, translateMode), prefix_width);
        entry_l2 = entry_l2sp2;
    }
    if (f_level == L_L2sp1) {
        DPRINTF(TLB, "look up l2tlb in l2sp1\n");
        constexpr unsigned prefix_width =
            TlbEntryTrie::MaxBits - LEVEL_BITS;
        TlbEntry *entry_l2sp1 = trieL2sp.lookup(
            buildKey(f_vpnl2l1, asid, translateMode), prefix_width);
        entry_l2 = entry_l2sp1;
    }

    if (!hidden) {
        const int stats_level =
            std::min(f_level, static_cast<int>(L_L2sp3));
        if (mode == BaseMMU::Write) {
            stats.l2TlbWriteAccesses[stats_level]++;
            if (entry_l2)
                stats.l2TlbWriteHits[stats_level]++;
            else
                stats.l2TlbWriteMisses[stats_level]++;
        } else {
            stats.l2TlbReadAccesses[stats_level]++;
            if (entry_l2)
                stats.l2TlbReadHits[stats_level]++;
            else
                stats.l2TlbReadMisses[stats_level]++;
        }

        if (entry_l2) {
            l2ReplacementFor(f_level).touch(
                l2ReplacementUnit(entry_l2, f_level), nextSeq());
        }
    }

    if (sign_used) {
        if (entry_l2)
            entry_l2->used = true;
    }

    return entry_l2;
}

TlbEntry *
TLB::insert(Addr vpn, const TlbEntry &entry,bool squashed_update,uint8_t translateMode) //insertion function entry
{
    DPRINTF(TLBGPre, "insert(vpn=%#x, asid=%#x): ppn=%#x pte=%#x size=%#x\n",
            vpn, translateMode == gstage ? entry.vmid : entry.asid, entry.paddr, entry.pte, entry.size());

    if (!squashed_update && enableL1DirectCompression &&
        translateMode == direct && !entry.isCompressed) {
        TlbEntry compressed_entry;
        panic_if(!buildSingleL1CompressedEntry(vpn, entry, translateMode,
                                               compressed_entry),
                 "normal direct L1 entry inserted while compression is "
                 "enabled: vpn %#x pte %#x level %d\n",
                 vpn, entry.pte, (int)entry.level);
        return insert(compressed_entry.vaddr, compressed_entry, false,
                      translateMode);
    }

    if (!squashed_update && enableL1DirectCompression &&
        translateMode == direct) {
        TlbEntry *merged_entry = prepareL1CompressedInsert(
            entry, translateMode);
        if (merged_entry) {
            if (walker)
                walker->notifyTlbRefillHint(*this, *merged_entry, translateMode);
            return merged_entry;
        }
    }

    // If somebody beat us to it, just use that existing entry.
    TlbEntry *newEntry = nullptr;
    if (translateMode == gstage)
        newEntry = lookup(vpn, entry.vmid, BaseMMU::Read, true, false, translateMode);
    else
        newEntry = lookup(vpn, entry.asid, BaseMMU::Read, true, false, translateMode);

    if (squashed_update) {
        if (newEntry) {
            if (newEntry->isSquashed) {
                return newEntry;
            }
            // update isSquashed flag
            newEntry->isSquashed = entry.isSquashed;
            stats.squashedInsert++;

        } else {
            DPRINTF(TLBVerbosel2, "update isSquashed flag but no entry\n");
        }
        return newEntry;
    }

    if (translateMode == allstage && newEntry) {
        if (newEntry->vmid != entry.vmid || newEntry->logBytes != entry.logBytes) {
            remove(newEntry - tlb.data());
            newEntry = nullptr;
        } else {
            TlbEntryTrie::Handle kept_handle = newEntry->trieHandle;
            *newEntry = entry;
            newEntry->trieHandle = kept_handle;
            newEntry->translateMode = allstage;
            newEntry->vaddr = vpn;
            touchL1(*newEntry);
            if (walker)
                walker->notifyTlbRefillHint(*this, *newEntry, translateMode);
            return newEntry;
        }
    }

    if (newEntry) {
        if (entry.isCompressed && translateMode == direct &&
            newEntry->isCompressed && newEntry->l1CompressedNarrow)
            newEntry = nullptr;
    }

    if (newEntry) {
        if (entry.isCompressed && translateMode == direct &&
            newEntry->isCompressed) {
            const Addr entry_base =
                tlbKeyComparablePageBase(entry.vaddr, entry.logBytes);
            const Addr new_entry_base =
                tlbKeyComparablePageBase(newEntry->vaddr, newEntry->logBytes);
            panic_if(entry_base != new_entry_base ||
                         newEntry->logBytes != entry.logBytes,
                     "direct L1 compressed refill matched a different block: "
                     "vpn %#x entry_base %#x new_entry_base %#x entry_log %#x "
                     "new_entry_log %#x\n",
                     vpn, entry_base, new_entry_base, entry.logBytes,
                     newEntry->logBytes);
            panic_if((newEntry->validIdx & entry.pteIdx) != entry.pteIdx,
                     "direct L1 compressed refill found an existing entry "
                     "without the refill subentry: vpn %#x entry_vaddr %#x "
                     "new_entry_vaddr %#x entry_valid %#x new_entry_valid %#x "
                     "entry_pte_idx %#x\n",
                     vpn, entry.vaddr, newEntry->vaddr, entry.validIdx,
                     newEntry->validIdx, entry.pteIdx);
            newEntry->vaddr = new_entry_base;
        }

        // update PTE flags (maybe we set the dirty/writable flag)
        newEntry->pte = entry.pte;
        Addr newEntryAddr = buildKey(newEntry->vaddr, newEntry->asid, translateMode);
        Addr vpnAddr = buildKey(entry.vaddr, entry.asid, translateMode);
        if (newEntry->vaddr != vpn) {
            DPRINTF(TLBGPre, "tlb in newEntryAddr %#x vpnAddr %#x\n", newEntryAddr, vpnAddr);
            DPRINTF(TLBGPre, "l1 tlb insert(vpn=%#x, vpn2 %#x asid=%#x): ppn=%#x pte=%#x size=%#x\n", vpn, entry.vaddr,
                    entry.asid, entry.paddr, entry.pte, entry.size());
            DPRINTF(TLBGPre, "l1 newentry(vpn=%#x, vpn2 %#x asid=%#x): ppn=%#x pte=%#x size=%#x \n", vpn,
                    newEntry->vaddr, newEntry->asid, newEntry->paddr, newEntry->pte, newEntry->size());
            DPRINTF(TLBGPre, "l1 newEntry->vaddr %#x vpn %#x \n", newEntry->vaddr, vpn);
        }

        if (walker)
            walker->notifyTlbRefillHint(*this, *newEntry, translateMode);
        return newEntry;
    }

    const size_t way = l1RefillWay();
    newEntry = &tlb[way];

    Addr key = buildKey(vpn, entry.asid, translateMode);
    if (translateMode == gstage)
        key = buildKey(vpn, entry.vmid, translateMode);
    *newEntry = entry;
    newEntry->translateMode = translateMode;
    newEntry->lruSeq = nextSeq();
    l1Replacement.reset(way, newEntry->lruSeq);
    newEntry->vaddr = vpn;
    newEntry->trieHandle = trie.insert(
        key, TlbEntryTrie::MaxBits - entry.logBytes + PGSHFT, newEntry);
    DPRINTF(TLBVerbosel2, "trie insert key %#x logbytes %#x paddr %#x\n", key,
            entry.logBytes, newEntry->paddr);
    // stats all insert number
    stats.ALLInsert++;
    allUsed++;
    if (walker)
        walker->notifyTlbRefillHint(*this, *newEntry, translateMode);
    return newEntry;
}

TlbEntry *
TLB::insertForwardPre(Addr vpn, const TlbEntry &entry)  //insert pre-fetech
{
    TlbEntry *newEntry = lookupForwardPre(vpn, entry.asid, true);
    if (newEntry)
        return newEntry;
    if (freeListForwardPre.empty()) {
        evictForwardPre();
    }
    newEntry = freeListForwardPre.front();
    freeListForwardPre.pop_front();

    Addr key = buildKey(vpn, entry.asid, 0);
    *newEntry = entry;
    newEntry->lruSeq = nextSeq();
    newEntry->vaddr = vpn;
    newEntry->used = false;
    newEntry->trieHandle = trieForwardPre.insert(key, TlbEntryTrie::MaxBits - entry.logBytes + PGSHFT, newEntry);
    allForwardPre++;
    return newEntry;
}

TlbEntry *
TLB::insertBackPre(Addr vpn, const TlbEntry &entry) //insert pre-fetech
{
    TlbEntry *newEntry = lookupBackPre(vpn, entry.asid, true);
    if (newEntry)
        return newEntry;
    if (freeListBackPre.empty()) {
        evictBackPre();
    }
    newEntry = freeListBackPre.front();
    freeListBackPre.pop_front();

    Addr key = buildKey(vpn, entry.asid, 0);
    *newEntry = entry;
    newEntry->lruSeq = nextSeq();
    newEntry->vaddr = vpn;
    newEntry->used = false;
    newEntry->trieHandle = trieBackPre.insert(key, TlbEntryTrie::MaxBits - entry.logBytes + PGSHFT, newEntry);
    return newEntry;
}

TlbEntry *
TLB::L2TLBInsertIn(Addr vpn, const TlbEntry &entry, int choose, unsigned pte_index,
                   bool squashed_update, uint8_t translateMode)
{
    DPRINTF(TLB,
            "l2tlb insert(vpn=%#x, entry.vaddr %#x asid=%#x): ppn=%#x pte=%#x "
            "size=%#x choose %d\n",
            vpn, entry.vaddr, translateMode == gstage ? entry.vmid : entry.asid,
            entry.paddr, entry.pte, entry.size(), choose);
    const uint16_t id = translateMode == gstage ? entry.vmid : entry.asid;
    const Addr key = buildKey(vpn, id, translateMode);
    const unsigned width = TlbEntryTrie::MaxBits - entry.logBytes + PGSHFT;
    auto &bank_trie = *l2Trie[choose - 1];
    const unsigned ptes_per_entry = l2tlbPtesPerEntry(choose);
    TlbEntry *newEntry = bank_trie.lookup(key, width);

    if (squashed_update) {
        if (newEntry) {
            if (newEntry->isSquashed) {
                return newEntry;
            }
            newEntry->isSquashed = true;
            stats.squashedInsertL2++;
            const Addr step = Addr(1) << entry.logBytes;
            for (unsigned i = 1; i < ptes_per_entry; ++i) {
                newEntry = bank_trie.lookup(
                    buildKey(vpn + step * i, id, translateMode), width);
                stats.squashedInsertL2++;
                if (newEntry)
                    newEntry->isSquashed = true;
            }
        }
        return newEntry;
    }
    if (newEntry) {
        newEntry->pte = entry.pte;
        newEntry->paddr = entry.paddr;
        newEntry->translateMode = translateMode;
        if (newEntry->vaddr != vpn) {
            const uint16_t saved_id =
                translateMode == gstage ? newEntry->vmid : newEntry->asid;
            const Addr old_key = buildKey(newEntry->vaddr, saved_id, translateMode);
            panic_if(old_key != key,
                     "L2TLB refresh key mismatch: old=%#lx new=%#lx "
                     "(newEntry->vaddr=%#lx vpn=%#lx mode=%u)\n",
                     old_key, key, newEntry->vaddr, vpn, translateMode);
        }
        return newEntry;
    }
    auto *slots = l2Tlb[choose - 1];
    const unsigned pte = ptes_per_entry == 1 ? 0 : pte_index;
    assert(pte < ptes_per_entry);
    size_t line;
    if (pte == 0) {
        line = l2RefillLine(choose, vpn);
    } else {
        // The walker refills a whole line in PTE order in one callback.
        const Addr line_vpn = vpn - (Addr(pte) << entry.logBytes);
        const auto *head = bank_trie.lookup(
            buildKey(line_vpn, id, translateMode), width);
        assert(head);
        line = (head - slots) / ptes_per_entry;
    }

    newEntry = &slots[line * ptes_per_entry + pte];
    assert(!newEntry->trieHandle);
    *newEntry = entry;
    newEntry->translateMode = translateMode;
    newEntry->vaddr = vpn;
    newEntry->trieHandle = bank_trie.insert(key, width, newEntry);
    if (pte == 0)
        l2ReplacementFor(choose).reset(line, nextSeq());

    DPRINTF(TLB, "l2tlb trie insert key %#x logbytes %#x len %#x\n",
            key, entry.logBytes, width);
    stats.ALLInsertL2++;
    if (choose == L_L2L0)
        allUsed++;
    if (entry.isPre) {
        stats.AllPre++;
        AllPre++;
    }

    return newEntry;

}

TlbEntry *
TLB::L2TLBInsert(Addr vpn, const TlbEntry &entry, int level, int choose, unsigned pte_index, bool squashed_update,
                 uint8_t translateMode)
{
    TLB *l2tlb = sharedL2();

    TlbEntry *newEntry = nullptr;
    DPRINTF(TLB, "choose %d vpn %#x entry->vaddr %#x\n", choose, vpn, entry.vaddr);
    newEntry = l2tlb->L2TLBInsertIn(vpn, entry, choose, pte_index,
                                    squashed_update, translateMode);

    if (!squashed_update) {
        assert(newEntry != nullptr);
    }

    return newEntry;
}

void
TLB::demapPage(Addr vpn, uint64_t asid)
{
    demapLocal(vpn, asid);
    sharedL2()->demapPageL2(vpn, asid);
}

void
TLB::demapLocal(Addr vpn, uint64_t asid)
{
    asid &= 0xFFFF;
    DPRINTF(TLB, "L1 demap(vpn=%#x, asid=%#x)\n", vpn, asid);

    for (size_t i = 0; i < size; i++) {
        const auto &entry = tlb[i];
        if (!entry.trieHandle)
            continue;
        const Addr mask = ~(entry.size() - 1);
        const bool vaMatch = entry.isCompressed && entry.translateMode == direct ?
            tlbKeyComparablePageBase(vpn, entry.logBytes) ==
            tlbKeyComparablePageBase(entry.vaddr, entry.logBytes) :
            (vpn & mask) == (entry.vaddr & mask);
        if (((vpn == 0 || vaMatch) && (asid == 0 || entry.asid == asid)) ||
            ((vpn == 0 || (vpn & mask) == (entry.gpaddr & mask)) &&
             (asid == 0 || entry.vmid == asid))) {
            remove(i);
        }
    }
    notifyInvalidation();
}

void
TLB::demapPageL2(Addr vpn, uint64_t asid)
{
    asid &= 0xFFFF;
    if (vpn == 0 && asid == 0) {
        flushAll();
        return;
    }
    advanceTranslationGen();
    std::vector<Addr> vpn_vec;
    Addr vpnl2l3 = (vpn >> (PageShift + 3 * LEVEL_BITS))
                   << (PageShift + 3 * LEVEL_BITS);
    Addr vpnl2l2 = (vpn >> (PageShift + 2 * LEVEL_BITS))
                   << (PageShift + 2 * LEVEL_BITS);
    Addr vpnl2l1 = (vpn >> (PageShift + LEVEL_BITS + L2TLB_BLK_OFFSET)) << (PageShift + LEVEL_BITS + L2TLB_BLK_OFFSET);
    Addr vpnl2l0 = (vpn >> (PageShift + L2TLB_BLK_OFFSET)) << (PageShift + L2TLB_BLK_OFFSET);
    Addr vpnl2sp3 = (vpn >> (PageShift + 3 * LEVEL_BITS))
                    << (PageShift + 3 * LEVEL_BITS);
    Addr vpnl2sp2 = (vpn >> (PageShift + 2 * LEVEL_BITS))
                    << (PageShift + 2 * LEVEL_BITS);
    Addr vpnl2sp1 = (vpn >> (PageShift + LEVEL_BITS))
                    << (PageShift + LEVEL_BITS);
    vpn_vec.push_back(vpnl2l3);
    vpn_vec.push_back(vpnl2l2);
    vpn_vec.push_back(vpnl2l1);
    vpn_vec.push_back(vpnl2l0);
    vpn_vec.push_back(vpnl2sp3);
    vpn_vec.push_back(vpnl2sp2);
    vpn_vec.push_back(vpnl2sp1);
    int i;

    DPRINTF(TLB, "l2 flush(vpn=%#x, asid=%#x)\n", vpn, asid);
    DPRINTF(TLBVerbose3, "l2tlb flush(vpn=%#x, asid=%#x)\n", vpn, asid);

    TlbEntry *l2_newEntry[L_L2SUM]  = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    TlbEntry *l2_newEntry1[L_L2SUM] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    TlbEntry *l2_newEntry2[L_L2SUM] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};

    for (int ii = 1; ii < L_L2SUM; ii++) {
        l2_newEntry[ii] = lookupL2TLB(vpn_vec[ii - 1], asid, BaseMMU::Read, true, ii, false, direct);
    }
    for (int ii = 1; ii < L_L2SUM; ii++) {
        l2_newEntry1[ii] = lookupL2TLB(vpn_vec[ii - 1], asid, BaseMMU::Read, true, ii, true, gstage);
    }
    for (int ii = 1; ii < L_L2SUM; ii++) {
        l2_newEntry2[ii] = lookupL2TLB(vpn_vec[ii - 1], asid, BaseMMU::Read, true, ii, true, vsstage);
    }



    if (vpn != 0 && asid != 0) {
        if (isStage2 || isTheSharedL2) {
            for (i = 1; i < L_L2SUM; i++) {
                const auto *slots = l2Tlb[i - 1];
                if (l2_newEntry[i]) {
                    TlbEntry *m_newEntry = lookupL2TLB(vpn_vec[i - 1], asid, BaseMMU::Read, true, i, false, direct);
                    assert(m_newEntry != nullptr);
                    l2TLBRemove(m_newEntry - slots, i);
                }
                if (l2_newEntry1[i]) {
                    TlbEntry *m_newEntry = lookupL2TLB(vpn_vec[i - 1], asid, BaseMMU::Read, true, i, true, gstage);
                    assert(m_newEntry != nullptr);
                    l2TLBRemove(m_newEntry - slots, i);
                }
                if (l2_newEntry2[i]) {
                    TlbEntry *m_newEntry = lookupL2TLB(vpn_vec[i - 1], asid, BaseMMU::Read, true, i, true, vsstage);
                    assert(m_newEntry != nullptr);
                    l2TLBRemove(m_newEntry - slots, i);
                }
            }
        }
    } else {
        if (isStage2 || isTheSharedL2) {
            for (int i_type = 0; i_type < L2PageTypeNum; i_type++) {
                const unsigned ptesPerEntry = l2tlbPtesPerEntry(i_type + 1);
                for (i = 0; i < l2TlbSize[i_type] * ptesPerEntry; i += ptesPerEntry) {
                    if ((l2Tlb[i_type] + i)->trieHandle) {
                        l2TLBRemove(i, i_type + 1);
                    }
                }
            }
        }
        for (int i_type = 0; i_type < L2PageTypeNum; i_type++) {
            const unsigned ptesPerEntry = l2tlbPtesPerEntry(i_type + 1);
            for (i = 0; i < l2TlbSize[i_type] * ptesPerEntry; i += ptesPerEntry) {
                Addr mask = ~((l2Tlb[i_type] + i)->size() - 1);
                if ((l2Tlb[i_type] + i)->trieHandle) {
                    if ((vpn_vec[i_type] == 0 || (vpn_vec[i_type] & mask) == ((l2Tlb[i_type] + i)->vaddr & mask)) &&
                        (asid == 0 || (l2Tlb[i_type] + i)->asid == asid)) {
                        l2TLBRemove(i, i_type + 1);
                    }
                }
                if ((l2Tlb[i_type] + i)->trieHandle) {
                    if ((vpn_vec[i_type] == 0 ||
                         (vpn_vec[i_type] & mask) == ((l2Tlb[i_type] + i)->gpaddr & mask)) &&
                        (asid == 0 || (l2Tlb[i_type] + i)->vmid == asid)) {
                        l2TLBRemove(i, i_type + 1);
                    }
                }
            }
        }
    }
}

void
TLB::demapFenceLocal(FenceKind kind, Addr addr, uint16_t id,
                     uint16_t cur_vmid, bool all_addr, bool all_id)
{
    const Addr norm_addr = tlbKeyComparableVaddr(addr);
    for (size_t i = 0; i < size; i++) {
        const auto &entry = tlb[i];
        if (!entry.trieHandle)
            continue;

        bool match = false;
        switch (kind) {
          case FenceKind::SfenceHS: {
            if (entry.translateMode != direct)
                break;
            if (!all_id && (entry.pte.g || entry.asid != id))
                break;
            if (all_addr) {
                match = true;
            } else if (entry.isCompressed) {
                match = tlbKeyComparablePageBase(addr, entry.logBytes) ==
                        tlbKeyComparablePageBase(entry.vaddr, entry.logBytes);
            } else {
                const Addr mask = ~(entry.size() - 1);
                match = (norm_addr & mask) ==
                        (tlbKeyComparableVaddr(entry.vaddr) & mask);
            }
            break;
          }
          case FenceKind::SfenceVS:
          case FenceKind::HfenceVVMA: {
            // Align with XiangShan L1 TLBStorage: match allstage entries of
            // current VMID; ignore VA in L1 to safely cover VS-large + G-small
            // merged entries, while preserving global VS entries on specific ASID.
            if (entry.translateMode != allstage || entry.vmid != cur_vmid)
                break;
            if (!all_id && (entry.pteVS.g || entry.asid != id))
                break;
            match = true;
            break;
          }
          case FenceKind::HfenceGVMA: {
            if (entry.translateMode != gstage && entry.translateMode != allstage)
                break;
            if (!all_id && entry.vmid != id)
                break;
            match = true;
            break;
          }
        }

        if (match)
            remove(i);
    }
    notifyInvalidation();
}

static bool
l2LineIsGlobal(const TlbEntry *head, unsigned ptes_per_entry)
{
    bool any_valid = false;
    for (unsigned k = 0; k < ptes_per_entry; ++k) {
        if (head[k].pte.v) {
            any_valid = true;
            if (!head[k].pte.g)
                return false;
        }
    }
    return any_valid;
}

void
TLB::demapFenceL2(FenceKind kind, Addr addr, uint16_t id,
                  uint16_t cur_vmid, bool all_addr, bool all_id)
{
    advanceTranslationGen();
    if (!(isStage2 || isTheSharedL2))
        return;

    const Addr norm_addr = tlbKeyComparableVaddr(addr);
    const Addr l0_line_mask =
        ~((static_cast<Addr>(1) << (PageShift + L2TLB_BLK_OFFSET)) - 1);

    // Physical L2 banks: L3, L2, L1, L0, and unified SP (L_L2sp3 aliases tlbL2Sp).
    static constexpr std::array<int, 5> physical_banks = {
        L_L2L3, L_L2L2, L_L2L1, L_L2L0, L_L2sp3
    };

    for (const int bank : physical_banks) {
        // Align with XiangShan PageTableCache: single-address fences only flush
        // leaf entries (L0/SP) and preserve upper non-leaf pointers (L3/L2/L1).
        if (!all_addr && (bank == L_L2L3 || bank == L_L2L2 || bank == L_L2L1))
            continue;

        const int bank_idx = bank - 1;
        const unsigned ptes_per_entry = l2tlbPtesPerEntry(bank);
        const size_t total_slots = l2TlbSize[bank_idx] * ptes_per_entry;
        auto *slots = l2Tlb[bank_idx];

        for (size_t i = 0; i < total_slots; i += ptes_per_entry) {
            const TlbEntry *head = slots + i;
            if (!head->trieHandle)
                continue;

            bool match = false;
            switch (kind) {
              case FenceKind::SfenceHS: {
                if (head->translateMode != direct)
                    break;
                if (!all_id &&
                    (l2LineIsGlobal(head, ptes_per_entry) || head->asid != id))
                    break;
                match = true;
                break;
              }
              case FenceKind::SfenceVS:
              case FenceKind::HfenceVVMA: {
                // Guest sfence.vma / hfence.vvma only invalidates VS-stage
                // (onlyStage1) entries of current VMID; never G-stage entries.
                if (head->translateMode != vsstage || head->vmid != cur_vmid)
                    break;
                if (!all_id &&
                    (l2LineIsGlobal(head, ptes_per_entry) || head->asid != id))
                    break;
                match = true;
                break;
              }
              case FenceKind::HfenceGVMA: {
                if (all_addr) {
                    if (head->translateMode != gstage &&
                        head->translateMode != vsstage)
                        break;
                } else {
                    if (head->translateMode != gstage)
                        break;
                }
                if (!all_id && head->vmid != id)
                    break;
                match = true;
                break;
              }
            }

            if (!match)
                continue;

            if (!all_addr) {
                const Addr entry_norm = tlbKeyComparableVaddr(head->vaddr);
                if (bank == L_L2L0) {
                    if ((norm_addr & l0_line_mask) != (entry_norm & l0_line_mask))
                        continue;
                } else {
                    const Addr sp_mask = ~(head->size() - 1);
                    if ((norm_addr & sp_mask) != (entry_norm & sp_mask))
                        continue;
                }
            }

            l2TLBRemove(i, bank);
        }
    }
}

void
TLB::flushLocal()
{
    for (size_t i = 0; i < size; i++) {
        if (tlb[i].trieHandle)
            remove(i);
    }
    notifyInvalidation();
}

void
TLB::flushAll()
{
    if (is_L1tlb) {
        flushLocal();
        if (sharedL2() != this)
            sharedL2()->advanceTranslationGen();
    }
    if (isStage2 || isTheSharedL2) {
        advanceTranslationGen();
        for (int i_type = 0; i_type < L2PageTypeNum; i_type++) {
            const unsigned ptesPerEntry = l2tlbPtesPerEntry(i_type + 1);
            for (size_t i = 0; i < l2TlbSize[i_type] * ptesPerEntry; i += ptesPerEntry) {
                if ((l2Tlb[i_type] + i)->trieHandle) {
                    l2TLBRemove(i, i_type + 1);
                }
            }
        }
    }
}

void
TLB::remove(size_t idx)
{
    assert(tlb[idx].trieHandle);
    l1Replacement.invalidate(idx);
    if (tlb[idx].used) {
        stats.l1tlbUsedRemove++;
    } else {
        stats.l1tlbUnusedRemove++;
    }
    trie.remove(tlb[idx].trieHandle);
    tlb[idx].trieHandle = nullptr;
    stats.l1tlbRemove++;
}

void
TLB::removeForwardPre(size_t idx)
{
    assert(forwardPre[idx].trieHandle);
    if (!forwardPre[idx].used) {
        removeNoUseForwardPre++;
        stats.removeNoUseForwardPre++;
    } else {
        forwardUsedPre++;
        stats.usedForwardPre++;
    }
    trieForwardPre.remove(forwardPre[idx].trieHandle);
    forwardPre[idx].trieHandle = nullptr;
    freeListForwardPre.push_back(&forwardPre[idx]);
}

void
TLB::removeBackPre(size_t idx)
{
    assert(backPre[idx].trieHandle);
    if (!backPre[idx].used) {
        removeNoUseBackPre++;
        stats.removeNoUseBackPre++;
    } else {
        usedBackPre++;
        stats.usedBackPre++;
    }
    trieBackPre.remove(backPre[idx].trieHandle);
    backPre[idx].trieHandle = nullptr;
    freeListBackPre.push_back(&backPre[idx]);
}
void
TLB::l2TLBRemove(size_t idx, int choose)
{
    const unsigned ptes_per_entry = l2tlbPtesPerEntry(choose);
    const size_t line = idx / ptes_per_entry;
    auto *head = l2Tlb[choose - 1] + line * ptes_per_entry;
    auto &bank_trie = *l2Trie[choose - 1];

    l2ReplacementFor(choose).invalidate(line);
    stats.l2tlbRemove[choose]++;
    bool line_used = false;
    for (unsigned i = 0; i < ptes_per_entry; ++i) {
        if (head[i].used) {
            line_used = true;
            break;
        }
    }
    if (line_used)
        stats.l2tlbUsedRemove[choose]++;
    else
        stats.l2tlbUnusedRemove[choose]++;

    for (unsigned i = 0; i < ptes_per_entry; ++i) {
        auto &entry = head[i];
        DPRINTF(TLB, "remove L2 TLB bank %d line %d pte %d "
                "(vpn=%#x, asid=%#x): ppn=%#x pte=%#x size=%#x\n",
                choose, line, i, entry.vaddr, entry.asid,
                entry.paddr, entry.pte, entry.size());
        assert(entry.trieHandle);
        bank_trie.remove(entry.trieHandle);
        entry.trieHandle = nullptr;
    }
}

Fault
TLB::checkPermissions(STATUS status, PrivilegeMode pmode, Addr vaddr,
                      BaseMMU::Mode mode, PTE pte,Addr gpaddr,bool G)
{
    Fault fault = NoFault;

    if (mode == BaseMMU::Read && !pte.r) {
        fault = createPagefault(vaddr, gpaddr, mode, G);
    } else if (mode == BaseMMU::Write && !pte.w) {
        fault = createPagefault(vaddr, gpaddr, mode, G);
    } else if (mode == BaseMMU::Execute && !pte.x) {
        fault = createPagefault(vaddr, gpaddr, mode, G);
    }

    if (fault == NoFault) {
        if (pmode == PrivilegeMode::PRV_U && !pte.u) {
            fault = createPagefault(vaddr, gpaddr, mode, G);
        } else if (pmode == PrivilegeMode::PRV_S && pte.u && (status.sum == 0)) {
            fault = createPagefault(vaddr, gpaddr, mode, G);
        }
    }

    return fault;
}

std::pair<bool, Fault>
TLB::checkGPermissions(STATUS status,Addr vaddr,Addr gpaddr,BaseMMU::Mode mode, PTE pte,bool h_inst){
    bool continuePtw = false;
    if (pte.v && !pte.r && !pte.w && !pte.x) {
        return std::make_pair(true,NoFault);
    } else if (!pte.v || (!pte.r && pte.w)) {
        return std::make_pair(continuePtw,createPagefault(vaddr, gpaddr, mode, true));
    } else if (!pte.u) {
        return std::make_pair(continuePtw,createPagefault(vaddr, gpaddr, mode, true));
    } else if (((mode == BaseMMU::Execute) || (h_inst)) && (!pte.x)) {
        return std::make_pair(continuePtw,createPagefault(vaddr, gpaddr, mode, true));
    } else if ((mode == BaseMMU::Read) && (!pte.r && !(status.mxr && pte.x))) {
        return std::make_pair(continuePtw,createPagefault(vaddr, gpaddr, mode, true));
    } else if ((mode == BaseMMU::Write) && !(pte.r && pte.w)) {
        return std::make_pair(continuePtw,createPagefault(vaddr, gpaddr, mode, true));
    }
    return std::make_pair(continuePtw,NoFault);
}

bool
TLB::pteNeedsADUpdate(const PTE &pte, BaseMMU::Mode mode)
{
    return !pte.a || (mode == BaseMMU::Write && !pte.d);
}

Fault
TLB::createPagefault(Addr vaddr, Addr gPaddr,BaseMMU::Mode mode,bool G)
{
    ExceptionCode code;
    if (G) {
        if (mode == BaseMMU::Read) {
            code = ExceptionCode::LOAD_G_PAGE;
        } else if (mode == BaseMMU::Write) {
            code = ExceptionCode::STORE_G_PAGE;
        } else {
            code = ExceptionCode::INST_G_PAGE;
        }
    } else {
        if (mode == BaseMMU::Read) {
            code = ExceptionCode::LOAD_PAGE;
        } else if (mode == BaseMMU::Write) {
            code = ExceptionCode::STORE_PAGE;
        } else {
            code = ExceptionCode::INST_PAGE;
        }
    }

    DPRINTF(TLB, "Create page fault #%i on %#lx\n", code, vaddr);
    return std::make_shared<AddressFault>(vaddr, gPaddr, code);
}

Addr
TLB::getEntryPaddr(const TlbEntry *entry, Addr vaddr) const
{
    assert(entry != nullptr);

    if (!entry->isCompressed || entry->level != 0)
        return (entry->paddr << PageShift) | (vaddr & mask(entry->logBytes));

    const uint8_t sub_idx = (vaddr >> PageShift) & VADDR_CHOOSE_MASK;
    assert(entry->validIdx & (1 << sub_idx));

    const Addr ppn =
        (entry->paddr << L2TLB_BLK_OFFSET) | entry->ppnLow[sub_idx];
    return (ppn << PageShift) | (vaddr & mask(PageShift));
}

static inline Addr
twoStageCanonVaddr(SATP vsatp, HGATP hgatp, Addr raw_vaddr)
{
    return (vsatp.mode == AddrXlateMode::BARE) ?
        VADDR_SEXT(hgatp.mode, raw_vaddr) :
        VADDR_SEXT(vsatp.mode, raw_vaddr);
}

bool
TLB::refillHintMaySatisfy(const RequestPtr &req, ThreadContext *tc,
                          BaseMMU::Mode mode, const TlbEntry &entry,
                          uint8_t translateMode) const
{
    (void)mode;

    auto covers = [&entry](Addr addr, Addr base) {
        return (addr & ~mask(entry.logBytes)) == base;
    };

    if (entry.isCompressed) {
        if (translateMode != direct || req->get_two_stage_state())
            return false;
        SATP satp = tc->readMiscReg(MISCREG_SATP);
        if (satp.mode != AddrXlateMode::SV39 &&
            satp.mode != AddrXlateMode::SV48)
            return false;
        Addr vaddr = VADDR_SEXT(satp.mode, req->getVaddr());
        const uint8_t sub_idx = (vaddr >> PageShift) & VADDR_CHOOSE_MASK;
        return entry.asid == satp.asid &&
               tlbKeyComparablePageBase(vaddr, entry.logBytes) ==
                   tlbKeyComparablePageBase(entry.vaddr, entry.logBytes) &&
               (entry.validIdx & (1 << sub_idx));
    }

    if (translateMode == direct) {
        if (req->get_two_stage_state())
            return false;

        SATP satp = tc->readMiscReg(MISCREG_SATP);
        if (satp.mode != AddrXlateMode::SV39 &&
            satp.mode != AddrXlateMode::SV48)
            return false;
        Addr vaddr = VADDR_SEXT(satp.mode, req->getVaddr());
        return entry.asid == satp.asid && covers(vaddr, entry.vaddr);
    }

    if (!req->get_two_stage_state())
        return false;

    SATP vsatp = tc->readMiscReg(MISCREG_VSATP);
    HGATP hgatp = tc->readMiscReg(MISCREG_HGATP);
    Addr vaddr = twoStageCanonVaddr(vsatp, hgatp, req->getVaddr());

    switch (translateMode) {
      case allstage:
        return vsatp.mode != 0 && entry.asid == vsatp.asid &&
               entry.vmid == hgatp.vmid && covers(vaddr, entry.vaddr);
      case vsstage:
        return false;
      case gstage:
        return false;
      default:
        return false;
    }
}

TlbEntry *
TLB::lookupL1CompressedFallback(Addr vaddr, uint16_t asid,
                                uint8_t translateMode,
                                const TlbEntry *missed_entry)
{
    if (!enableL1DirectCompression || translateMode != direct)
        return nullptr;

    const uint8_t sub_idx = (vaddr >> PageShift) & VADDR_CHOOSE_MASK;
    const Addr block_base = l1CompressedBlockBase(vaddr);

    TlbEntry *fallback = nullptr;
    for (size_t i = 0; i < size; i++) {
        TlbEntry &entry = tlb[i];
        if (&entry == missed_entry || !entry.trieHandle)
            continue;
        if (!entry.isCompressed || entry.translateMode != direct)
            continue;
        if (entry.asid != asid ||
            l1CompressedBlockBase(entry.vaddr) != block_base ||
            entry.level != 0)
            continue;
        if (!(entry.validIdx & (1 << sub_idx)))
            continue;

        if (!fallback || entry.lruSeq > fallback->lruSeq)
            fallback = &entry;
    }

    return fallback;
}

TlbEntry *
TLB::prepareL1CompressedInsert(const TlbEntry &entry, uint8_t translateMode)
{
    if (!entry.isCompressed || translateMode != direct)
        return nullptr;

    TlbEntry *merged_entry = nullptr;
    const Addr block_base =
        tlbKeyComparablePageBase(entry.vaddr, entry.logBytes);
    const Addr block_limit = block_base + entry.size();

    auto reinsert_narrow = [this](TlbEntry &narrow_entry,
                                  size_t entry_idx) {
        const int narrow_idx = firstValidIdx(narrow_entry.validIdx);
        panic_if(narrow_idx < 0,
                 "compressed TLB entry has no valid subentry\n");

        if (narrow_entry.trieHandle) {
            trie.remove(narrow_entry.trieHandle);
            narrow_entry.trieHandle = nullptr;
        }
        narrow_entry.l1CompressedNarrow = true;

        const Addr narrow_base =
            tlbKeyComparablePageBase(narrow_entry.vaddr,
                                     narrow_entry.logBytes);
        narrow_entry.vaddr = narrow_base;
        const Addr narrow_vaddr =
            narrow_base + (static_cast<Addr>(narrow_idx) << PageShift);
        for (size_t j = 0; j < size; j++) {
            if (j == entry_idx)
                continue;

            TlbEntry &other_entry = tlb[j];
            if (!other_entry.trieHandle || !other_entry.isCompressed ||
                !other_entry.l1CompressedNarrow ||
                other_entry.translateMode != direct ||
                other_entry.asid != narrow_entry.asid)
                continue;

            const int other_idx = firstValidIdx(other_entry.validIdx);
            if (other_idx < 0) {
                remove(j);
                continue;
            }

            const Addr other_base =
                tlbKeyComparablePageBase(other_entry.vaddr,
                                         other_entry.logBytes);
            Addr other_vaddr =
                other_base + (static_cast<Addr>(other_idx) << PageShift);
            if (other_vaddr == narrow_vaddr)
                remove(j);
        }

        const Addr narrow_key =
            buildKey(narrow_vaddr, narrow_entry.asid, direct);
        narrow_entry.trieHandle =
            trie.insert(narrow_key, TlbEntryTrie::MaxBits, &narrow_entry);
    };

    for (size_t i = 0; i < size; i++) {
        TlbEntry &old_entry = tlb[i];
        if (!old_entry.trieHandle)
            continue;
        if (old_entry.translateMode != direct)
            continue;
        if (old_entry.asid != entry.asid)
            continue;

        const Addr old_base =
            tlbKeyComparablePageBase(old_entry.vaddr, old_entry.logBytes);
        const Addr old_limit = old_base + old_entry.size();
        if (old_limit <= block_base || old_base >= block_limit)
            continue;

        if (old_entry.isCompressed) {
            if (old_base != block_base || old_entry.logBytes != entry.logBytes ||
                old_entry.paddr != entry.paddr ||
                !hasSameCompressionAttrs(old_entry.pte, entry.pte)) {
                old_entry.validIdx &= ~entry.validIdx;
                old_entry.pteIdx &= ~entry.validIdx;
                if (!old_entry.validIdx) {
                    remove(i);
                    continue;
                }

                const bool was_narrow = old_entry.l1CompressedNarrow;
                reinsert_narrow(old_entry, i);
                if (!was_narrow)
                    stats.l1CompressedNarrowInserts++;
                continue;
            }
            if (old_entry.l1CompressedNarrow) {
                old_entry.validIdx &= ~entry.validIdx;
                old_entry.pteIdx &= ~entry.validIdx;
                if (!old_entry.validIdx) {
                    remove(i);
                } else {
                    reinsert_narrow(old_entry, i);
                }
                continue;
            }
            const uint8_t new_valid_idx =
                entry.validIdx & static_cast<uint8_t>(~old_entry.validIdx);
            for (int sub_idx = 0; sub_idx < l2tlbLineSize; sub_idx++) {
                if (new_valid_idx & (1 << sub_idx))
                    old_entry.ppnLow[sub_idx] = entry.ppnLow[sub_idx];
            }
            old_entry.vaddr = block_base;
            old_entry.validIdx |= new_valid_idx;
            old_entry.pteIdx |= entry.pteIdx & old_entry.validIdx;
            old_entry.pte = entry.pte;
            touchL1(old_entry);
            if (!old_entry.l1CompressedNarrow)
                merged_entry = &old_entry;
            continue;
        }

        remove(i);
    }

    return merged_entry;
}

bool
TLB::buildL1CompressedEntry(Addr vaddr, const TlbEntry &base_entry,
                            const std::array<PTE, l2tlbLineSize> &ptes,
                            uint8_t translateMode, int level,
                            TlbEntry &compressed_entry) const
{
    if (translateMode != direct || level != 0)
        return false;

    if (!isCompressibleLeafPte(base_entry.pte))
        return false;

    const Addr base_ppn_high = base_entry.pte.ppn >> L2TLB_BLK_OFFSET;
    uint8_t valid_idx = 0;
    std::array<uint8_t, l2tlbLineSize> ppn_low{};
    unsigned valid_count = 0;

    for (int i = 0; i < l2tlbLineSize; i++) {
        const PTE pte = ptes[i];
        if (!isCompressibleLeafPte(pte))
            continue;
        if (!hasSameCompressionAttrs(pte, base_entry.pte))
            continue;
        if ((pte.ppn >> L2TLB_BLK_OFFSET) != base_ppn_high)
            continue;

        valid_idx |= 1 << i;
        ppn_low[i] = pte.ppn & VADDR_CHOOSE_MASK;
        valid_count++;
    }

    if (valid_count == 0)
        return false;

    const Addr normalized_vaddr = tlbKeyComparableVaddr(vaddr);
    const uint8_t pte_idx =
        (normalized_vaddr >> PageShift) & VADDR_CHOOSE_MASK;
    assert(valid_idx & (1 << pte_idx));

    compressed_entry = base_entry;
    compressed_entry.isCompressed = true;
    compressed_entry.validIdx = valid_idx;
    compressed_entry.pteIdx = 1 << pte_idx;
    compressed_entry.ppnLow = ppn_low;
    compressed_entry.paddr = base_ppn_high;
    compressed_entry.vaddr = l1CompressedBlockBase(normalized_vaddr);
    compressed_entry.logBytes = PageShift + L2TLB_BLK_OFFSET;
    compressed_entry.level = 0;

    return true;
}

bool
TLB::buildSingleL1CompressedEntry(Addr vaddr, const TlbEntry &base_entry,
                                  uint8_t translateMode,
                                  TlbEntry &compressed_entry) const
{
    if (translateMode != direct)
        return false;

    if (!isCompressibleLeafPte(base_entry.pte))
        return false;

    const Addr normalized_vaddr = tlbKeyComparableVaddr(vaddr);
    const uint8_t pte_idx =
        (normalized_vaddr >> PageShift) & VADDR_CHOOSE_MASK;

    compressed_entry = base_entry;
    compressed_entry.isCompressed = true;
    compressed_entry.pteIdx = 1 << pte_idx;
    compressed_entry.ppnLow = {};
    compressed_entry.trieHandle = nullptr;

    if (base_entry.level == 0) {
        compressed_entry.validIdx = 1 << pte_idx;
        compressed_entry.ppnLow[pte_idx] =
            base_entry.pte.ppn & VADDR_CHOOSE_MASK;
        compressed_entry.paddr = base_entry.pte.ppn >> L2TLB_BLK_OFFSET;
        compressed_entry.vaddr = l1CompressedBlockBase(normalized_vaddr);
        compressed_entry.logBytes = PageShift + L2TLB_BLK_OFFSET;
    } else {
        compressed_entry.validIdx = (1 << l2tlbLineSize) - 1;
        compressed_entry.paddr = base_entry.paddr;
        compressed_entry.vaddr =
            tlbKeyComparablePageBase(normalized_vaddr, base_entry.logBytes);
        compressed_entry.logBytes = base_entry.logBytes;
    }

    return true;
}

Addr
TLB::translateWithTLB(Addr vaddr, uint16_t asid, BaseMMU::Mode mode, uint8_t translateMode)
{
    TlbEntry *e = lookup(vaddr, asid, mode, false, false, translateMode);
    DPRINTF(TLB, "translateWithTLB vaddr %#x \n", vaddr);
    panic_if(e == nullptr,
             "translateWithTLB missed after PTW: vaddr %#x asid %#x mode %d "
             "translateMode %d\n",
             vaddr, asid, mode, translateMode);
    Addr paddr = getEntryPaddr(e, vaddr);
    DPRINTF(TLBGPre, "translateWithTLB vaddr %#x paddr %#x\n", vaddr, paddr);
    return paddr;
}

void
TLB::recordL1CompressionPotential(Addr vaddr, PTE base_pte,
                                  const std::array<PTE, l2tlbLineSize> &ptes,
                                  uint8_t translateMode, int level)
{
    if (translateMode != direct || level != 0)
        return;

    stats.l1CompressPotentialAttempts++;

    unsigned valid_count = 0;

    if (isCompressibleLeafPte(base_pte)) {
        const Addr base_ppn_high = base_pte.ppn >> L2TLB_BLK_OFFSET;

        for (int i = 0; i < l2tlbLineSize; i++) {
            const PTE pte = ptes[i];
            if (!isCompressibleLeafPte(pte))
                continue;
            if (!hasSameCompressionAttrs(pte, base_pte))
                continue;
            if ((pte.ppn >> L2TLB_BLK_OFFSET) != base_ppn_high)
                continue;

            valid_count++;
        }

        if (valid_count > 0)
            stats.l1CompressPotentialPages += valid_count;

        if (valid_count >= 2) {
            stats.l1CompressPotentialBlocks++;
            stats.l1CompressPotentialSavedEntries += valid_count - 1;
        }
    }

    stats.l1CompressPotentialPagesPerBlock[valid_count]++;

    DPRINTF(TLBVerbose,
            "l1 compression potential vaddr %#x pteidx %u valid_count %u "
            "base_pte_valid %d\n",
            vaddr, (unsigned)((vaddr >> PageShift) & VADDR_CHOOSE_MASK),
            valid_count, isCompressibleLeafPte(base_pte));
}

void
TLB::recordL1CompressedEntry(const TlbEntry &entry)
{
    assert(entry.isCompressed);

    if (entry.level != 0)
        return;

    unsigned valid_count = 0;
    for (int i = 0; i < l2tlbLineSize; i++) {
        if (entry.validIdx & (1 << i))
            valid_count++;
    }

    assert(valid_count > 0);
    stats.l1CompressedBlocks++;
    stats.l1CompressedPages += valid_count;
    if (valid_count > 1)
        stats.l1CompressedSavedEntries += valid_count - 1;
}

Fault
TLB::L2TLBPagefault(Addr vaddr, BaseMMU::Mode mode, const RequestPtr &req, bool isPre, bool is_back_pre)
{
    if (req->isInstFetch()) {
        Addr page_l2_start = (vaddr >> 12) << 12;
        DPRINTF(TLBVerbosel2, "vaddr %#x,req_pc %#x,page_l2_start %#x\n",
                vaddr, req->getPC(), page_l2_start);
        if (req->getPC() < page_l2_start) {
            DPRINTF(TLBVerbosel2, "vaddr %#x,req_pc %#x,page_l2_start %#x\n",
                    vaddr, req->getPC(), page_l2_start);
            return createPagefault(page_l2_start, 0, mode, false);
        }
        return createPagefault(req->getPC(), 0, mode, false);
    } else {
        DPRINTF(TLBVerbosel2, "vaddr 2 %#x,req_pc %#x,get vaddr %#x\n", vaddr, req->getPC(), req->getVaddr());
        if (is_back_pre)
            return createPagefault(req->getBackPreVaddr(), 0, mode, false);
        else if (isPre)
            return createPagefault(req->getForwardPreVaddr(), 0, mode, false);
        else
            return createPagefault(req->getVaddr(), 0, mode, false);
    }
}

Fault
TLB::L2TLBCheck(PTE pte, int level, STATUS status, PrivilegeMode pmode, Addr vaddr, BaseMMU::Mode mode,
                const RequestPtr &req, bool isPre, bool is_back_pre)
{
    Fault fault = NoFault;
    hitInSp = false;
    DPRINTF(TLB, "L2TLBCheck level: %d , pte:%#x, pte.v:%d, pte.r:%d, pte.w:%d, ppn0:%#x, ppn1:%#x, ppn2:%#x\n",
            level, pte, pte.v, pte.r, pte.w, pte.ppn0, pte.ppn1, pte.ppn2);
    if (isPre) {
        DPRINTF(TLBGPre, "l2tlb_check paddr %#x vaddr %#x pte %#x\n", pte.ppn,
                vaddr, pte);
    }

    if (!pte.v || (!pte.r && pte.w)) {
        hitInSp = true;
        fault = L2TLBPagefault(vaddr, mode, req, isPre, is_back_pre);

    } else {
        if (pte.r || pte.x) {
            hitInSp = true;
            fault = checkPermissions(status, pmode, vaddr, mode, pte, 0, false);
            if (fault == NoFault) {
                if (level >= L2L1CheckLevel && pte.ppn0 != 0) {
                    fault = L2TLBPagefault(vaddr, mode, req, isPre, is_back_pre);
                } else if (level >= L2L2CheckLevel && pte.ppn1 != 0) {
                    fault = L2TLBPagefault(vaddr, mode, req, isPre, is_back_pre);
                } else if (level == L2L3CheckLevel && pte.ppn2 != 0) {
                    fault = L2TLBPagefault(vaddr, mode, req, isPre, is_back_pre);
                }
            }

            if (fault == NoFault) {
                if (!pte.a) {
                    fault = L2TLBPagefault(vaddr, mode, req, isPre, is_back_pre);
                }
                if (!pte.d && mode == BaseMMU::Write) {
                    fault = L2TLBPagefault(vaddr, mode, req, isPre, is_back_pre);
                }
            }

        } else {
            level--;
            if (level < 0) {
                hitInSp = true;
                fault = L2TLBPagefault(vaddr, mode, req, isPre, is_back_pre);
            } else {
                hitInSp = false;
            }
        }
    }
    DPRINTF(TLB, "tlb check final\n");
    if (fault == NoFault)
        DPRINTF(TLB, "the result is nofault\n");
    else
        DPRINTF(TLB, "the result is fault for some reason\n");
    if (fault != NoFault)
    {
        DPRINTF(TLBVerbose3, "hit in l2 vaddr is %#x\n", vaddr);
    }
    return fault;
}
bool
TLB::checkPrePrecision(uint64_t &removeNoUsePre, uint64_t &usedPre)
{
    bool prePrecision = false;
    if ((removeNoUsePre + removeNoUsePre) > preHitOnHitLNum) {
        if ((((double)(removeNoUsePre + 1) / (removeNoUsePre + usedPre))) < preHitOnHitPrecision) {
            prePrecision = true;
        } else {
            prePrecision = false;
        }
        removeNoUsePre = 0;
        usedPre = 0;
    }
    return prePrecision;
}
void
TLB::sendPreHitOnHitRequest(TlbEntry *e_pre_1, TlbEntry *e_pre_2, const RequestPtr &req, Addr pre_block, uint16_t asid,
                            bool forward, int check_level, STATUS status, PrivilegeMode pmode, BaseMMU::Mode mode,
                            ThreadContext *tc, BaseMMU::Translation *translation)
{
    TlbEntry pre_entry;
    TlbEntry *e_pre;
    double pre_precision = 0;
    TLB *l2tlb;
    if (isStage2) {
        l2tlb = this;
    } else {
        l2tlb = static_cast<TLB *>(nextLevel());
    }
    assert(l2tlb != nullptr);
    pre_entry.vaddr = pre_block;
    pre_entry.asid = asid;
    pre_entry.logBytes = PageShift;
    pre_entry.used = false;
    if (forward) {
        req->setForwardPreVaddr(pre_block);
        l2tlb->insertForwardPre(pre_block, pre_entry);
        pre_precision = forwardPrePrecision;
    } else {
        req->setBackPreVaddr(pre_block);
        l2tlb->insertBackPre(pre_block, pre_entry);
        pre_precision = backPrePrecision;
    }

    if (e_pre_1)
        e_pre = e_pre_1;
    else
        e_pre = e_pre_2;
    Fault pre_fault = L2TLBCheck(e_pre->pte, check_level, status, pmode, pre_block, mode, req, forward, !forward);
    if ((pre_fault == NoFault) && (!hitInSp) && pre_precision) {
        DPRINTF(TLBGPre, "pre_vaddr %#x\n", pre_block);
        walker->start(*this, e_pre->pte.ppn, tc, translation, req, mode, forward, !forward, check_level - 1, true,
                      e_pre->asid);
    }
}
std::pair<bool, Fault>
TLB::L2TLBSendRequest(Fault fault, TlbEntry *e_l2tlb, const RequestPtr &req,
                      ThreadContext *tc, BaseMMU::Translation *translation,
                      BaseMMU::Mode mode, Addr vaddr, bool &delayed, int level,
                      bool from_miss_queue)
{
    Addr paddr;
    const bool is_prefetch = req->isPrefetch();

    if (hitInSp) {
        if (fault == NoFault) {
            paddr = e_l2tlb->paddr << PageShift | (vaddr & mask(e_l2tlb->logBytes));
            walker->doL2TLBHitSchedule(*this, req, tc, translation, mode, paddr, *e_l2tlb,
                                       direct, captureTranslationContext(tc, req, mode), l2RefillCycles);
            delayed = true;
            return std::make_pair(true, fault);
        }
    } else {
        if (translation != nullptr) {
            auto [coalesced, coal_fault] = walker->tryCoalesceIfActive(
                *this, tc, translation, req, mode, true, e_l2tlb->asid,
                false, false);
            if (coalesced) {
                delayed = true;
                return std::make_pair(true, coal_fault);
            }
        }
        if (translation != nullptr && !from_miss_queue &&
            walker->shouldQueueBeforeStart(is_prefetch)) {
            if (walker->enqueuePtwMiss(*this, tc, translation, req, mode,
                                       false)) {
                delayed = true;
                return std::make_pair(true, fault);
            }
            assert(is_prefetch);
            delayed = false;
            return std::make_pair(
                true, std::make_shared<GenericPageTableFault>(vaddr));
        }
        if (translation != nullptr &&
            !walker->canStartPtwLevel(level, false, false)) {
            if (walker->enqueuePtwMiss(*this, tc, translation, req, mode,
                                       from_miss_queue)) {
                delayed = true;
                return std::make_pair(true, fault);
            }
            assert(is_prefetch);
            delayed = false;
            return std::make_pair(
                true, std::make_shared<GenericPageTableFault>(vaddr));
        }
        fault = walker->start(*this, e_l2tlb->pte.ppn, tc, translation, req, mode,
                              false, false, level, true, e_l2tlb->asid);
        if (translation != nullptr || fault != NoFault) {
            delayed = true;
            return std::make_pair(true, fault);
        }
    }
    return std::make_pair(false, fault);
}

bool
TLB::scheduleL2Lookup(const RequestPtr &req, ThreadContext *tc,
                      BaseMMU::Translation *translation, BaseMMU::Mode mode)
{
    if (!translation)
        return false;

    const auto context = captureTranslationContext(tc, req, mode);
    const bool both_stages = context.twoStage &&
        context.vsatp.mode != AddrXlateMode::BARE &&
        context.hgatp.mode != AddrXlateMode::BARE;
    // Approximate the VS recheck, G lookup and internal handoff as one wait.
    const unsigned lookup_cycles = both_stages ? l2TwoStageLookupCycles :
                                                 l2LookupCycles;
    const Cycles delay = Cycles(l2RequestCycles) + Cycles(lookup_cycles);
    if (delay == Cycles(0))
        return false;

    auto lookup = [this, req, tc, translation, mode, context] {
        if (!translationContextValid(context, tc, req, mode)) {
            if (translation->squashed())
                translation->finish(NoFault, req, tc, mode);
            else
                retryTimingPtwMiss(tc, translation, req, mode, false);
            return;
        }

        bool delayed = false;
        const Fault fault = translate(req, tc, translation, mode, delayed,
                                      false, true);
        if (!delayed || fault != NoFault)
            translation->finish(fault, req, tc, mode);
    };

    // Resume the parallel probes after request transit and lookup latency.
    walker->schedule(new EventFunctionWrapper(lookup, name() + ".l2Lookup",
                                              true),
                     curTick() + walker->cyclesToTicks(delay));
    return true;
}

bool
TLB::retryTimingPtwMiss(ThreadContext *tc,
                        BaseMMU::Translation *translation,
                        const RequestPtr &req, BaseMMU::Mode mode,
                        bool from_miss_queue)
{
    bool delayed = false;
    req->setTwoPtwWalk(false, 0, 0, 0, false);
    req->setgPaddr(0);
    req->setPte(0);
    Fault fault = translate(req, tc, translation, mode, delayed, from_miss_queue);
    if (!delayed || fault != NoFault) {
        translation->finish(fault, req, tc, mode);
        return true;
    }
    return false;
}

bool
TLB::TranslationContext::operator==(const TranslationContext &o) const
{
    if (gen != o.gen || twoStage != o.twoStage)
        return false;
    if (satp != o.satp || pmode != o.pmode)
        return false;
    if (status.mxr != o.status.mxr || status.sum != o.status.sum ||
        status.mprv != o.status.mprv || status.mpv != o.status.mpv ||
        status.mpp != o.status.mpp)
        return false;
    if (!twoStage)
        return virt == o.virt;
    return vsatp == o.vsatp && hgatp == o.hgatp && virt == o.virt &&
           vsstatus.mxr == o.vsstatus.mxr && vsstatus.sum == o.vsstatus.sum;
}

TLB::TranslationContext
TLB::captureTranslationContext(ThreadContext *tc, const RequestPtr &req,
                               BaseMMU::Mode mode)
{
    TranslationContext ctx;
    ctx.gen = sharedL2()->getTranslationGen();
    // Re-evaluate the route used by translate(), rather than trusting the
    // stage marker left on a request by its previous attempt.
    bool two_stage = useTwoStageRoute(tc, req, mode);
    int virt;
    PrivilegeMode stage_pmode;
    effectiveTwoStagePriv(tc, req, mode, virt, stage_pmode);
    two_stage = two_stage && virt != 0;
    if (two_stage) {
        ctx.twoStage = true;
        ctx.vsatp = tc->readMiscReg(MISCREG_VSATP);
        ctx.hgatp = tc->readMiscReg(MISCREG_HGATP);
        ctx.status = tc->readMiscReg(MISCREG_STATUS);
        ctx.vsstatus = tc->readMiscReg(MISCREG_VSSTATUS);
        ctx.virt = virt;
        ctx.pmode = stage_pmode;
    } else {
        ctx.satp = tc->readMiscReg(MISCREG_SATP);
        ctx.status = tc->readMiscReg(MISCREG_STATUS);
        ctx.pmode = getMemPriv(tc, mode);
        ctx.virt = tc->readMiscReg(MISCREG_VIRMODE);
    }
    return ctx;
}

bool
TLB::translationContextValid(const TranslationContext &ctx,
                             ThreadContext *tc, const RequestPtr &req,
                             BaseMMU::Mode mode)
{
    return ctx == captureTranslationContext(tc, req, mode);
}

void
TLB::effectiveTwoStagePriv(ThreadContext *tc, const RequestPtr &req,
                           BaseMMU::Mode mode, int &virt,
                           PrivilegeMode &pmode)
{
    STATUS status = tc->readMiscReg(MISCREG_STATUS);
    HSTATUS hstatus = tc->readMiscReg(MISCREG_HSTATUS);

    virt = tc->readMiscReg(MISCREG_VIRMODE);
    pmode = getMemPriv(tc, mode);
    if (mode != BaseMMU::Execute) {
        if (status.mprv) {
            pmode = (PrivilegeMode)(RegVal)status.mpp;
            virt = status.mpv && (pmode != PrivilegeMode::PRV_M);
        }

        if (req->get_h_inst()) {
            virt = 1;
            pmode = (PrivilegeMode)(RegVal)hstatus.spvp;
        }
    }
}

TlbEntry
TLB::buildAllStageEntry(Addr vaddr, Addr gpaddr, Addr hpa,
                        const StageLeaf &vs_leaf, const StageLeaf &g_leaf,
                        uint16_t asid, uint16_t vmid)
{
    panic_if(!vs_leaf.valid || !g_leaf.valid,
             "buildAllStageEntry needs both stage leaves: "
             "vs.valid %d g.valid %d\n",
             vs_leaf.valid, g_leaf.valid);

    const int level = std::min(vs_leaf.level, g_leaf.level);
    const unsigned log_bytes = PageShift + level * LEVEL_BITS;
    const Addr page_mask = mask(log_bytes);

    TlbEntry entry;
    entry.translateMode = allstage;
    entry.vaddr = vaddr & ~page_mask;
    entry.gpaddr = gpaddr & ~page_mask;
    entry.paddr = (hpa & ~page_mask) >> PageShift;
    entry.logBytes = log_bytes;
    entry.level = level;
    entry.VSlevel = vs_leaf.level;
    entry.pteVS = vs_leaf.pte;
    entry.pte = g_leaf.pte;
    entry.asid = asid;
    entry.vmid = vmid;
    return entry;
}

static TlbEntry *
lookupSingleStageL2(TLB *l2tlb, Addr addr, uint16_t id, BaseMMU::Mode mode,
                  uint8_t stage, uint8_t xlate_mode)
{
    TlbEntry *best = nullptr;
    int best_level = PTW_TOP_LEVEL(xlate_mode) + 1;
    for (int i_e = 1; i_e < L_L2SUM; i_e++) {
        if ((xlate_mode == AddrXlateMode::SV39) &&
            (i_e == L_L2L3 || i_e == L_L2sp3))
            continue;
        TlbEntry *e = l2tlb->lookupL2TLB(addr, id, mode, false, i_e, true, stage);
        if (e && e->pte.v && e->level < best_level) {
            best = e;
            best_level = e->level;
        }
    }
    return best;
}

bool
TLB::checkGTableReadPerm(STATUS status, const PTE &pte)
{
    // Implicit guest page-table reads check V, U, A, and read permission
    // (R or MXR&&X), independent of the original Execute/Write/isHInst mode.
    if (!pte.v || (!pte.r && pte.w) || !pte.u || !pte.a)
        return false;
    return pte.r || (status.mxr && pte.x);
}

TlbEntry *
TLB::lookupGStageL2(Addr gpa, uint16_t vmid, uint8_t hgatp_mode)
{
    return lookupSingleStageL2(this, gpa, vmid, BaseMMU::Read, gstage,
                               hgatp_mode);
}

Tick
TLB::reserveGStageLookupTick(Tick now, Tick period)
{
    if (gMidLookupCycles == 0)
        return now;
    const Tick start = nextMidGLookupTick > now ? nextMidGLookupTick : now;
    nextMidGLookupTick = start + period;
    return start + period * gMidLookupCycles;
}


std::pair<int, Fault>
TLB::checkHL1Tlb(const RequestPtr &req, ThreadContext *tc,
                 BaseMMU::Mode mode)
{
    SATP vsatp = tc->readMiscReg(MISCREG_VSATP);
    HGATP hgatp = tc->readMiscReg(MISCREG_HGATP);
    Addr vaddr = twoStageCanonVaddr(vsatp, hgatp, req->getVaddr());
    STATUS status = tc->readMiscReg(MISCREG_STATUS);
    STATUS vstatus = tc->readMiscReg(MISCREG_VSSTATUS);
    Fault fault = NoFault;
    PrivilegeMode pmode =
        (PrivilegeMode)(RegVal)req->get_twoStageTranslateMode();
    bool continuePtw = false;
    const bool is_prefetch = req->isPrefetch();
    const bool g_only = vsatp.mode == AddrXlateMode::BARE;

    TlbEntry *e = nullptr;
    if (!g_only) {
        e = lookup(vaddr, vsatp.asid, mode, false, true, allstage, is_prefetch);

        if (e && e->vmid != hgatp.vmid)
            e = nullptr;
    } else {
        e = lookup(vaddr, hgatp.vmid, mode, false, true, gstage, is_prefetch);
    }

    if (!e) {
        return std::make_pair(H_L1miss, NoFault);
    }

    DPRINTF(TLB, "l1tlb hit in %s\n", !g_only ? "Allstage" : "Gstage");
    if (!g_only) {
        // VS-stage permissions from the VS leaf; a/d included.
        if ((mode == BaseMMU::Write && !e->pteVS.d) || (!e->pteVS.a))
            fault = createPagefault(vaddr, 0, mode, false);
        if (fault != NoFault)
            return std::make_pair(h_l1AllstageHit, fault);
        fault = checkPermissions(vstatus, pmode, vaddr, mode, e->pteVS, 0, false);
        if (fault != NoFault)
            return std::make_pair(h_l1AllstageHit, fault);
    }

    Addr fault_gpaddr = e->gpaddr | (vaddr & mask(e->logBytes));
    std::pair(continuePtw, fault) =
        checkGPermissions(status, vaddr, fault_gpaddr, mode, e->pte, req->get_h_inst());
    if (fault != NoFault)
        return std::make_pair(h_l1AllstageHit, fault);

    if (g_only && pteNeedsADUpdate(e->pte, mode)) {
        return std::make_pair(h_l1AllstageHit,
                              createPagefault(vaddr, fault_gpaddr, mode, true));
    }

    req->setPaddr(e->paddr << PageShift | (vaddr & mask(e->logBytes)));
    return std::make_pair(h_l1AllstageHit, NoFault);
}

void
TLB::scheduleMissQueueGStageLookup(const RequestPtr &req, ThreadContext *tc,
                                  BaseMMU::Translation *translation,
                                  BaseMMU::Mode mode, const TlbEntry *vs_entry)
{
    const auto context = captureTranslationContext(tc, req, mode);
    // Keep the VS result across the G lookup, including a VS cache miss.
    const auto vs_result = vs_entry ?
        std::optional<TlbEntry>(*vs_entry) : std::nullopt;
    auto complete = [this, req, tc, translation, mode, context, vs_result] {
        if (translation->squashed()) {
            translation->finish(NoFault, req, tc, mode);
            return;
        }
        if (!translationContextValid(context, tc, req, mode)) {
            retryTimingPtwMiss(tc, translation, req, mode, false);
            return;
        }

        bool delayed = false;
        const Fault fault = doTwoStageTranslate(
            req, tc, translation, mode, delayed, true, true, &vs_result);
        if (!delayed || fault != NoFault)
            translation->finish(fault, req, tc, mode);
    };

    auto issue = [this, req, complete = std::move(complete)]() mutable {
        const Tick ready = sharedL2()->reserveGStageLookupTick(
            curTick(), walker->clockPeriod());
        DPRINTF(TLB, "MissQueue G-stage lookup for vaddr %#lx gpa %#lx "
                "ready %llu\n", req->getVaddr(), req->getgPaddr(), ready);
        if (ready == curTick())
            complete();
        else
            walker->schedulePtwMissQueueLookup(ready, std::move(complete));
    };
    // The PTW registers the VS result before issuing its G lookup.
    walker->schedulePtwMissQueueLookup(
        curTick() + walker->clockPeriod(), std::move(issue));
}

std::pair<bool, Fault>
TLB::prepareTwoStageL2(const RequestPtr &req, ThreadContext *tc,
                      BaseMMU::Translation *translation, BaseMMU::Mode mode,
                      bool from_miss_queue,
                      const std::optional<TlbEntry> *vs_result)
{
    SATP vsatp = tc->readMiscReg(MISCREG_VSATP);
    HGATP hgatp = tc->readMiscReg(MISCREG_HGATP);
    Addr vaddr = twoStageCanonVaddr(vsatp, hgatp, req->getVaddr());
    STATUS status = tc->readMiscReg(MISCREG_STATUS);
    STATUS vstatus = tc->readMiscReg(MISCREG_VSSTATUS);
    Fault fault = NoFault;
    PrivilegeMode pmode =
        (PrivilegeMode)(RegVal)req->get_twoStageTranslateMode();
    bool continuePtw = false;
    hitInSp = false;

    TLB *l2tlb;
    if (isStage2) {
        l2tlb = this;
    } else {
        l2tlb = static_cast<TLB *>(nextLevel());
    }
    assert(l2tlb != nullptr);

    const TlbEntry *e_vs = nullptr;
    if (vs_result) {
        if (vs_result->has_value())
            e_vs = &vs_result->value();
    } else if (vsatp.mode != AddrXlateMode::BARE) {
        e_vs = lookupSingleStageL2(l2tlb, vaddr, vsatp.asid, mode, vsstage,
                                   vsatp.mode);
    }

    const bool time_g_lookup = translation && from_miss_queue && !vs_result &&
        hgatp.mode != AddrXlateMode::BARE && walker->isRetryingPtwMissQueue();
    if (!e_vs) {
        if (vsatp.mode == AddrXlateMode::BARE) {
            // G-only mode starts from HGATP root.
            req->setTwoPtwWalk(true, PTW_TOP_LEVEL(vsatp.mode),
                               PTW_TOP_LEVEL(hgatp.mode), 0, false);
            req->setgPaddr(0);
            return std::make_pair(false, NoFault);
        }

        // Align with XiangShan RTL: on VS root miss, look up vsatp.ppn's GPA
        // in the shared L2TLB G-stage cache before walking HGATP.
        const int vs_top_level = PTW_TOP_LEVEL(vsatp.mode);
        const Addr root_shift = PageShift + LEVEL_BITS * vs_top_level;
        const Addr root_idx = (vaddr >> root_shift) & LEVEL_MASK;
        const Addr root_pte_gpa = (vsatp.ppn << PageShift) + (root_idx * PTESIZE);
        req->setgPaddr(root_pte_gpa);
        if ((root_pte_gpa & ~H_VADDR_MASK(hgatp.mode)) != 0) {
            return std::make_pair(false,
                                  createPagefault(vaddr, root_pte_gpa, mode, true));
        }
        if (time_g_lookup) {
            scheduleMissQueueGStageLookup(req, tc, translation, mode, e_vs);
            return std::make_pair(true, NoFault);
        }
        TlbEntry *e_g = lookupSingleStageL2(l2tlb, root_pte_gpa, hgatp.vmid,
                                            BaseMMU::Read, gstage, hgatp.mode);
        if (!e_g) {
            req->setTwoPtwWalk(true, vs_top_level, PTW_TOP_LEVEL(hgatp.mode),
                               0, false);
            return std::make_pair(false, NoFault);
        }
        if (!e_g->pte.v || (!e_g->pte.r && e_g->pte.w)) {
            return std::make_pair(false,
                                  createPagefault(vaddr, root_pte_gpa, mode, true));
        }
        if (!(e_g->pte.r || e_g->pte.x || e_g->pte.w)) {
            if (e_g->level == 0) {
                return std::make_pair(false,
                                      createPagefault(vaddr, root_pte_gpa, mode, true));
            }
            req->setTwoPtwWalk(true, vs_top_level, e_g->level - 1,
                               e_g->pte.ppn, false);
            return std::make_pair(false, NoFault);
        }
        if ((e_g->pte.ppn & mask(e_g->level * LEVEL_BITS)) != 0 ||
            !checkGTableReadPerm(status, e_g->pte)) {
            return std::make_pair(false,
                                  createPagefault(vaddr, root_pte_gpa, mode, true));
        }
        req->setTwoPtwWalk(false, vs_top_level, e_g->level, e_g->pte.ppn, false);
        return std::make_pair(false, NoFault);
    }

    req->setPte(e_vs->pte);

    fault = L2TLBCheck(e_vs->pte, e_vs->level, vstatus, pmode, vaddr, mode, req,
                       false, false);
    if (fault != NoFault) {
        return std::make_pair(false, fault);
    }

    if (hitInSp) {
        StageLeaf vs_leaf(e_vs->pte, e_vs->level);
        Addr gpa = stageTranslate(vaddr, vs_leaf);
        req->setgPaddr(gpa);
        if ((gpa & ~H_VADDR_MASK(hgatp.mode)) != 0) {
            return std::make_pair(false,
                                  createPagefault(vaddr, gpa, mode, true));
        }

        if (time_g_lookup) {
            scheduleMissQueueGStageLookup(req, tc, translation, mode, e_vs);
            return std::make_pair(true, NoFault);
        }
        TlbEntry *e_g = lookupSingleStageL2(l2tlb, gpa, hgatp.vmid, mode, gstage,
                                          hgatp.mode);
        if (!e_g) {
            req->setTwoPtwWalk(true, vs_leaf.level, PTW_TOP_LEVEL(hgatp.mode), 0,
                               true);
            return std::make_pair(false, NoFault);
        }

        DPRINTF(TLB, "l2tlb hit in Gstage for gpa %#x: level %d, ppn %#x\n",
                gpa, e_g->level, e_g->pte.ppn);
        std::pair<bool, Fault> g_result =
            checkGPermissions(status, vaddr, gpa, mode, e_g->pte, req->get_h_inst());
        continuePtw = g_result.first;
        fault = g_result.second;
        if (fault != NoFault) {
            return std::make_pair(false, fault);
        }
        if (continuePtw) {
            if (e_g->level == 0) {
                return std::make_pair(false,
                                      createPagefault(vaddr, gpa, mode, true));
            }
            req->setTwoPtwWalk(true, vs_leaf.level, e_g->level - 1, e_g->pte.ppn,
                               true);
            return std::make_pair(false, NoFault);
        }

        if ((e_g->pte.ppn & mask(e_g->level * LEVEL_BITS)) != 0) {
            return std::make_pair(false,
                                  createPagefault(vaddr, gpa, mode, true));
        }

        if (pteNeedsADUpdate(e_g->pte, mode)) {
            return std::make_pair(false,
                                  createPagefault(vaddr, gpa, mode, true));
        }

        StageLeaf g_leaf(e_g->pte, e_g->level);
        Addr hpa = stageTranslate(gpa, g_leaf);
        TlbEntry final_entry =
            buildAllStageEntry(vaddr, gpa, hpa, vs_leaf, g_leaf, vsatp.asid,
                               hgatp.vmid);
        // A cached G leaf returns through a PTW register on replay.
        const unsigned refill_cycles = l2RefillCycles + (vs_result != nullptr);
        walker->doL2TLBHitSchedule(
            *this, req, tc, translation, mode, hpa, final_entry, allstage,
            captureTranslationContext(tc, req, mode), refill_cycles);
        return std::make_pair(true, NoFault);
    }

    int vs_next_level = e_vs->level - 1;
    Addr shift = PageShift + LEVEL_BITS * vs_next_level;
    Addr idx_f = (vaddr >> shift) & LEVEL_MASK;
    // Byte address of the next VS PTE to read (idx_f * PTESIZE).
    Addr pte_gpa = (e_vs->pte.ppn << PageShift) + (idx_f * PTESIZE);
    req->setgPaddr(pte_gpa);
    if ((pte_gpa & ~H_VADDR_MASK(hgatp.mode)) != 0) {
        return std::make_pair(false,
                              createPagefault(vaddr, pte_gpa, mode, true));
    }

    if (time_g_lookup) {
        scheduleMissQueueGStageLookup(req, tc, translation, mode, e_vs);
        return std::make_pair(true, NoFault);
    }
    TlbEntry *e_g = lookupSingleStageL2(l2tlb, pte_gpa, hgatp.vmid, mode, gstage,
                                      hgatp.mode);
    if (!e_g) {
        req->setTwoPtwWalk(true, vs_next_level, PTW_TOP_LEVEL(hgatp.mode), 0,
                           false);
        return std::make_pair(false, NoFault);
    }

    DPRINTF(TLB, "l2tlb hit in Gstage for pt-page gpa %#x: level %d, ppn %#x\n",
            pte_gpa, e_g->level, e_g->pte.ppn);
    if (!e_g->pte.v || (!e_g->pte.r && e_g->pte.w)) {
        return std::make_pair(false,
                              createPagefault(vaddr, pte_gpa, mode, true));
    }
    if (!(e_g->pte.r || e_g->pte.x || e_g->pte.w)) {
        if (e_g->level == 0) {
            return std::make_pair(false,
                                  createPagefault(vaddr, pte_gpa, mode, true));
        }
        req->setTwoPtwWalk(true, vs_next_level, e_g->level - 1, e_g->pte.ppn,
                           false);
        return std::make_pair(false, NoFault);
    }

    if ((e_g->pte.ppn & mask(e_g->level * LEVEL_BITS)) != 0 ||
        !checkGTableReadPerm(status, e_g->pte)) {
        return std::make_pair(false,
                              createPagefault(vaddr, pte_gpa, mode, true));
    }

    req->setTwoPtwWalk(false, vs_next_level, e_g->level, e_g->pte.ppn, false);
    return std::make_pair(false, NoFault);
}

Fault
TLB::doTwoStageTranslate(const RequestPtr &req, ThreadContext *tc,
                 BaseMMU::Translation *translation, BaseMMU::Mode mode,
                 bool &delayed, bool from_miss_queue, bool resume_l2_lookup,
                 const std::optional<TlbEntry> *vs_result)
{
    SATP vsatp = tc->readMiscReg(MISCREG_VSATP);
    HGATP hgatp = tc->readMiscReg(MISCREG_HGATP);
    Addr vaddr = twoStageCanonVaddr(vsatp, hgatp, req->getVaddr());
    Fault fault = NoFault;
    int virt = 0;
    PrivilegeMode two_stage_pmode = PrivilegeMode::PRV_M;
    const bool is_prefetch = req->isPrefetch();

    TLB *l2tlb;
    if (isStage2) {
        l2tlb = this;
    } else {
        l2tlb = static_cast<TLB *>(nextLevel());
    }

    assert(l2tlb != nullptr);

    effectiveTwoStagePriv(tc, req, mode, virt, two_stage_pmode);

    if (virt != 0) {
        if (vsatp.mode == 0) {
            req->setVsatp0Mode(true);
            req->setTwoStageState(true, virt, two_stage_pmode);
            if ((vaddr & ~H_VADDR_MASK(hgatp.mode)) != 0 ){
                return createPagefault(vaddr,vaddr,mode,true);
            }
        } else {
            req->setVsatp0Mode(false);
            req->setTwoStageState(true, virt, two_stage_pmode);
        }

        if (!resume_l2_lookup) {
            const auto [result, l1_fault] = checkHL1Tlb(req, tc, mode);
            if (l1_fault != NoFault || result == h_l1AllstageHit)
                return l1_fault;

            if (!from_miss_queue &&
                scheduleL2Lookup(req, tc, translation, mode)) {
                delayed = true;
                return NoFault;
            }
        }

        std::pair<bool, Fault> l2_result =
            prepareTwoStageL2(req, tc, translation, mode, from_miss_queue,
                              vs_result);
        if (l2_result.second != NoFault) {
            return l2_result.second;
        }
        if (l2_result.first) {
            delayed = true;
            return NoFault;
        }

        {
            Addr shift = PageShift + LEVEL_BITS * req->get_level();
            Addr idx_f = (vaddr >> shift) & LEVEL_MASK;
            Addr gpaddr_check = (vsatp.ppn << PageShift) + (idx_f * sizeof(PTE));
            if (req->get_finish_gva() ||
                req->get_level() != PTW_TOP_LEVEL(vsatp.mode)) {
                gpaddr_check = req->getgPaddr();
            }
            if (req->get_vsatp_0_mode()) {
                gpaddr_check = vaddr;
            }
            if ((gpaddr_check & ~H_VADDR_MASK(hgatp.mode)) != 0) {
                return createPagefault(vaddr, gpaddr_check, mode, true);
            }
        }
        if (translation != nullptr) {
            auto [coalesced, coal_fault] = walker->tryCoalesceIfActive(
                *this, tc, translation, req, mode, false, 0, false, false);
            if (coalesced) {
                delayed = true;
                return coal_fault;
            }
        }
        if (translation != nullptr && !from_miss_queue &&
            walker->shouldQueueBeforeStart(is_prefetch)) {
            if (walker->enqueuePtwMiss(*this, tc, translation, req, mode,
                                       false)) {
                delayed = true;
                return fault;
            }
            assert(is_prefetch);
            delayed = false;
            return std::make_shared<GenericPageTableFault>(vaddr);
        }
        const bool starts_in_gstage =
            req->get_h_gstage() || req->get_vsatp_0_mode();
        int walk_level = starts_in_gstage ?
            req->get_two_stage_level() : req->get_level();
        if (translation != nullptr &&
            !walker->canStartPtwLevel(walk_level, false, false,
                                      starts_in_gstage)) {
            if (walker->enqueuePtwMiss(*this, tc, translation, req, mode,
                                       from_miss_queue)) {
                delayed = true;
                return fault;
            }
            assert(is_prefetch);
            delayed = false;
            return std::make_shared<GenericPageTableFault>(vaddr);
        }
        DPRINTFR(TLB, "doTwoStageTranslate: walker start\n");
        fault = walker->start(*this, 0, tc, translation, req, mode, false, false, 0, false, 0);
        if (translation != nullptr || fault != NoFault) {
            delayed = true;
            return fault;
        }
        return fault;
    }
    return fault;
}
Fault
TLB::doTranslate(const RequestPtr &req, ThreadContext *tc,
                 BaseMMU::Translation *translation, BaseMMU::Mode mode,
                 bool &delayed, bool from_miss_queue, bool resume_l2_lookup)
{
    delayed = false;
    SATP satp = tc->readMiscReg(MISCREG_SATP);
    // RISC-V Sv39/Sv48 require a canonical (sign-extended) virtual address.
    // If the incoming vaddr is non-canonical, it must raise a page fault and
    // STVAL should contain the *original* (non-canonical) vaddr.
    const Addr raw_vaddr = req->getVaddr();
    Addr vaddr = VADDR_SEXT(satp.mode, raw_vaddr);
    if ((satp.mode == AddrXlateMode::SV39 || satp.mode == AddrXlateMode::SV48) &&
        vaddr != raw_vaddr) {
        DPRINTF(TLB, "Non-canonical vaddr %#lx (canon %#lx), mode %d\n",
                raw_vaddr, vaddr, satp.mode);
        return createPagefault(raw_vaddr, 0, mode, false);
    }
    TlbEntry *e[L_L2SUM] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    TlbEntry *forward_pre[L_L2SUM] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    TlbEntry *back_pre[L_L2SUM] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    const bool is_prefetch = req->isPrefetch();
    if (!resume_l2_lookup)
        e[0] = lookup(vaddr, satp.asid, mode, false, true, direct, is_prefetch);
    if (!resume_l2_lookup && !is_prefetch) {
        if (e[0]) {
            stats.l1InitialLookupHits++;
            if (e[0]->isCompressed)
                stats.l1InitialCompressedHits++;
        } else {
            stats.l1InitialLookupMisses++;
        }
    }
    if (!e[0] && !resume_l2_lookup && !from_miss_queue &&
        scheduleL2Lookup(req, tc, translation, mode)) {
        delayed = true;
        return NoFault;
    }

    Addr vaddr_trace = (vaddr >> (PageShift + L2TLB_BLK_OFFSET)) << (PageShift + L2TLB_BLK_OFFSET);
    if (((vaddr_trace != lastVaddr) || (req->getPC() != lastPc)) &&
        is_dtlb) {
        traceFlag = true;
        lastVaddr = vaddr_trace;
        lastPc = req->getPC();
    } else {
        traceFlag = false;
    }

    Addr paddr = 0;
    Fault fault = NoFault;
    Fault fault_return = NoFault;
    Fault forward_pre_fault;
    Fault back_pre_fault;
    STATUS status = tc->readMiscReg(MISCREG_STATUS);
    PrivilegeMode pmode = getMemPriv(tc, mode);
    DPRINTF(TLB, "doTranslate: satp_mode is %d\n", satp.mode);

    TLB *l2tlb;
    if (isStage2) {
        l2tlb = this;
    } else {
        l2tlb = static_cast<TLB *>(nextLevel());
    }

    assert(l2tlb != nullptr);

    uint64_t remove_unused_forward_pre = l2tlb->removeNoUseForwardPre;
    uint64_t all_forward_pre_num = l2tlb->allForwardPre;
    uint64_t all_used_num = l2tlb->allUsed / l2tlbLineSize;
    uint64_t all_used_forward_pre_num = l2tlb->forwardUsedPre;
    auto precision = (double)(all_forward_pre_num - remove_unused_forward_pre) / (all_forward_pre_num + 1);

    auto recall = (double)all_used_forward_pre_num / (all_used_num + 1);
    RequestPtr pre_req = req;

    // Probe directional prefetch state only when at least one direction is enabled.
    const bool probe_directional_pre = openForwardPre || openBackPre;
    Addr forward_pre_block = 0;
    Addr vaddr_block = 0;
    Addr back_pre_block = 0;
    TlbEntry *pre_forward = nullptr;
    TlbEntry *pre_back = nullptr;

    if (probe_directional_pre) {
        const Addr block_shift = PageShift + L2TLB_BLK_OFFSET;
        const Addr forward_pre_vaddr = vaddr + (l2tlbLineSize << PageShift);
        forward_pre_block = (forward_pre_vaddr >> block_shift) << block_shift;
        vaddr_block = (vaddr >> block_shift) << block_shift;
        const Addr back_pre_vaddr = vaddr - (l2tlbLineSize << PageShift);
        back_pre_block = (back_pre_vaddr >> block_shift) << block_shift;

        l2tlb->lookupForwardPre(vaddr_block, satp.asid, false);
        pre_forward = l2tlb->lookupForwardPre(forward_pre_block, satp.asid, true);

        l2tlb->lookupBackPre(vaddr_block, satp.asid, false);
        pre_back = l2tlb->lookupBackPre(back_pre_block, satp.asid, true);
        backPrePrecision = checkPrePrecision(l2tlb->removeNoUseBackPre, l2tlb->usedBackPre);
        forwardPrePrecision = checkPrePrecision(l2tlb->removeNoUseForwardPre, l2tlb->forwardUsedPre);
    }

    for (int i_e = 1; i_e < L_L2SUM; i_e++) {
        if ((satp.mode == AddrXlateMode::SV39) && (i_e == L_L2L3 || i_e == L_L2sp3))
            continue;
        if (!e[0])
            e[i_e] = l2tlb->lookupL2TLB(vaddr, satp.asid, mode, false, i_e, true, direct);

        if (probe_directional_pre) {
            forward_pre[i_e] = l2tlb->lookupL2TLB(forward_pre_block, satp.asid, mode, true, i_e, true, direct);
            back_pre[i_e] = l2tlb->lookupL2TLB(back_pre_block, satp.asid, mode, true, i_e, true, direct);
        }
    }
    bool return_flag = false;
    if (archDBer && req->hasPC()) {
        Addr pc = req->getPC();
        Addr vaddr = req->hasVaddr() ? req->getVaddr() : 0;
        uint64_t curCycle = curTick();
        archDBer->vaddrTrace(curCycle, pc, vaddr, (e[0] || e[L_L2L0]));
    }

    if (!e[0]) {
        if (e[L_L2L0] && e[L_L2L0]->pte.v) {
            DPRINTF(TLBVerbosel2, "hit in l2TLB l0\n");
            fault = L2TLBCheck(e[L_L2L0]->pte, L2L0CheckLevel, status, pmode, vaddr, mode, req, false, false);
            if (hitInSp) {
                e[0] = e[L_L2L0];
                if (fault == NoFault) {
                    paddr = e[0]->paddr << PageShift | (vaddr & mask(e[0]->logBytes));
                    DPRINTF(TLBVerbosel2, "vaddr %#x,paddr %#x,pc %#x\n", vaddr, paddr, req->getPC());
                    walker->doL2TLBHitSchedule(
                        *this, req, tc, translation, mode, paddr, *e[L_L2L0],
                        direct, captureTranslationContext(tc, req, mode), l2RefillCycles);
                    DPRINTF(TLBVerbosel2, "finish Schedule\n");
                    delayed = true;
                    if ((forward_pre_block != vaddr_block) && (!forward_pre[L_L2L0])
                        && openForwardPre && (!pre_forward)) {
                        if (forward_pre[L_L2L1] || forward_pre[L_L2sp1]) {
                            sendPreHitOnHitRequest(forward_pre[L_L2sp1], forward_pre[L_L2L1], req, forward_pre_block,
                                                   satp.asid, true, L2L1CheckLevel, status, pmode, mode, tc,
                                                   translation);
                        } else {
                            if (forward_pre[L_L2L2] || forward_pre[L_L2sp2]) {
                                sendPreHitOnHitRequest(forward_pre[L_L2sp2], forward_pre[L_L2L2], req,
                                                       forward_pre_block, satp.asid, true, L2L2CheckLevel,
                                                       status, pmode, mode, tc, translation);
                            } else {
                                if (satp.mode == AddrXlateMode::SV48
                                    && (forward_pre[L_L2L3] || forward_pre[L_L2sp3])) {
                                    sendPreHitOnHitRequest(forward_pre[L_L2sp3], forward_pre[L_L2L3], req,
                                                           forward_pre_block, satp.asid, true, L2L3CheckLevel,
                                                           status, pmode, mode, tc, translation);
                                }
                            }
                        }
                    }
                    if ((back_pre_block != vaddr_block) && (!back_pre[L_L2L0]) && openBackPre && (!pre_back)) {
                        if (back_pre[L_L2L1] || back_pre[L_L2sp1]) {
                            sendPreHitOnHitRequest(back_pre[L_L2sp1], back_pre[L_L2L1], req, back_pre_block, satp.asid,
                                                   false, L2L1CheckLevel, status, pmode, mode, tc, translation);
                        }
                    }
                    if (traceFlag)
                        DPRINTF(TLBtrace, "tlb hit in vaddr %#x pc %#x\n", vaddr_trace, req->getPC());
                    return fault;
                }
            } else {
                panic("wrong in L2TLB\n");
            }

        } else if (e[L_L2sp1] && e[L_L2sp1]->pte.v) {
            DPRINTF(TLBVerbosel2, "hit in l2 tlb sp1\n");
            fault = L2TLBCheck(e[L_L2sp1]->pte, L2L1CheckLevel, status, pmode, vaddr, mode, req, false, false);
            if (hitInSp)
                e[0] = e[L_L2sp1];
            auto [return_flag, fault_return] =
                L2TLBSendRequest(fault, e[L_L2sp1], req, tc, translation, mode, vaddr, delayed,
                                  L2L1CheckLevel - 1, from_miss_queue);
            if (return_flag)
                return fault_return;
        } else if (e[L_L2sp2] && e[L_L2sp2]->pte.v) {
            DPRINTF(TLBVerbosel2, "hit in l2 tlb sp2\n");
            fault = L2TLBCheck(e[L_L2sp2]->pte, L2L2CheckLevel, status, pmode, vaddr, mode, req, false, false);
            if (hitInSp)
                e[0] = e[L_L2sp2];
            auto [return_flag, fault_return] =
                L2TLBSendRequest(fault, e[L_L2sp2], req, tc, translation, mode, vaddr, delayed,
                                  L2L2CheckLevel - 1, from_miss_queue);
            if (return_flag)
                return fault_return;
        } else if (satp.mode == AddrXlateMode::SV48 && e[L_L2sp3] && e[L_L2sp3]->pte.v) {
            DPRINTF(TLBVerbosel2, "hit in l2 tlb sp3\n");
            fault = L2TLBCheck(e[L_L2sp3]->pte, L2L3CheckLevel, status, pmode, vaddr, mode, req, false, false);
            if (hitInSp)
                e[0] = e[L_L2sp3];
            auto [return_flag, fault_return] =
                L2TLBSendRequest(fault, e[L_L2sp3], req, tc, translation, mode, vaddr, delayed,
                                  L2L3CheckLevel - 1, from_miss_queue);
            if (return_flag)
                return fault_return;
        } else if (e[L_L2L1] && e[L_L2L1]->pte.v) {
            DPRINTF(TLBVerbosel2, "hit in l2 tlb l1\n");
            DPRINTF(TLBVerbosel2, "hit ppn: %#x\n", e[L_L2L1]->pte.ppn);
            fault = L2TLBCheck(e[L_L2L1]->pte, L2L1CheckLevel, status, pmode, vaddr, mode, req, false, false);
            if (hitInSp)
                e[0] = e[L_L2L1];
            auto [return_flag, fault_return] =
                L2TLBSendRequest(fault, e[L_L2L1], req, tc, translation, mode, vaddr, delayed,
                                  L2L1CheckLevel - 1, from_miss_queue);
            if (return_flag)
                return fault_return;
        } else if (e[L_L2L2] && e[L_L2L2]->pte.v) {
            DPRINTF(TLBVerbosel2, "hit in l2 tlb l2\n");
            DPRINTF(TLBVerbosel2, "hit pte: %#x\n", e[L_L2L2]->pte);
            fault = L2TLBCheck(e[L_L2L2]->pte, L2L2CheckLevel, status, pmode, vaddr, mode, req, false, false);
            if (hitInSp)
                e[0] = e[L_L2L2];
            auto [return_flag, fault_return] =
                L2TLBSendRequest(fault, e[L_L2L2], req, tc, translation, mode, vaddr, delayed,
                                  L2L2CheckLevel - 1, from_miss_queue);
            if (return_flag)
                return fault_return;
        } else if (satp.mode == AddrXlateMode::SV48 && e[L_L2L3] && e[L_L2L3]->pte.v) {
            DPRINTF(TLBVerbosel2, "hit in l2 tlb l3\n");
            fault = L2TLBCheck(e[L_L2L3]->pte, L2L3CheckLevel, status, pmode, vaddr, mode, req, false, false);
            if (hitInSp)
                e[0] = e[L_L2L3];
            auto [return_flag, fault_return] =
                L2TLBSendRequest(fault, e[L_L2L3], req, tc, translation, mode, vaddr, delayed,
                                  L2L3CheckLevel - 1, from_miss_queue);
            if (return_flag)
                return fault_return;
        } else {
            DPRINTF(TLB, "miss in l1 tlb + l2 tlb\n");
            DPRINTF(TLBGPre, "pre_req %d vaddr %#x req_vaddr %#x pc %#x\n", req->get_forward_pre_tlb(), vaddr,
                    req->getVaddr(), req->getPC());

            if (traceFlag)
                DPRINTF(TLBtrace, "tlb miss vaddr %#x pc %#x\n", vaddr_trace, req->getPC());
            int walk_level = satp.mode == AddrXlateMode::SV48 ? 3 : 2;
            if (translation != nullptr) {
                auto [coalesced, coal_fault] = walker->tryCoalesceIfActive(
                    *this, tc, translation, req, mode, false, 0, false, false);
                if (coalesced) {
                    delayed = true;
                    return coal_fault;
                }
            }
            if (translation != nullptr && !from_miss_queue &&
                walker->shouldQueueBeforeStart(is_prefetch)) {
                if (walker->enqueuePtwMiss(*this, tc, translation, req, mode,
                                           false)) {
                    delayed = true;
                    return fault;
                }
                assert(is_prefetch);
                delayed = false;
                return std::make_shared<GenericPageTableFault>(vaddr);
            }
            if (translation != nullptr &&
                !walker->canStartPtwLevel(walk_level, false, false)) {
                if (walker->enqueuePtwMiss(*this, tc, translation, req, mode,
                                           from_miss_queue)) {
                    delayed = true;
                    return fault;
                }
                assert(is_prefetch);
                delayed = false;
                return std::make_shared<GenericPageTableFault>(vaddr);
            }
            fault = walker->start(*this, 0, tc, translation, req, mode, false, false, walk_level, false, 0);
            DPRINTF(TLB, "finish start\n");
            if (translation != nullptr || fault != NoFault) {
                // This gets ignored in atomic mode.
                delayed = true;
                return fault;
            }
            e[0] = lookup(vaddr, satp.asid, mode, false, true, direct,
                          is_prefetch);
            assert(e[0] != nullptr);
        }
    }
    if (!e[0])
        e[0] = lookup(vaddr, satp.asid, mode, false, true, direct,
                      is_prefetch);
    assert(e[0] != nullptr);

    status = tc->readMiscReg(MISCREG_STATUS);
    if (mode == BaseMMU::Write && !e[0]->pte.d) {
        fault = createPagefault(vaddr, 0, mode, false);
    }

    if (fault == NoFault) {
        DPRINTF(TLB, "final checkpermission\n");
        DPRINTF(TLB, "translate(vpn=%#x, asid=%#x): %#x pc %#x mode %i pte.d %d\n", vaddr, satp.asid, paddr,
                req->getPC(), mode, e[0]->pte.d);
        fault = checkPermissions(status, pmode, vaddr, mode, e[0]->pte, 0, false);
    }


    if (fault != NoFault) {
        // if we want to write and it isn't writable, do a page table walk
        // again to update the dirty flag.
        //change update a/d not need to do a pagetable walker
        DPRINTF(TLB, "raise pf pc%#x vaddr %#x\n", req->getPC(), vaddr);
        DPRINTF(TLBVerbose3, "mode %i pte.d %d pte.w %d pte.r %d pte.x %d pte.u %d\n", mode, e[0]->pte.d, e[0]->pte.w,
                e[0]->pte.r, e[0]->pte.x, e[0]->pte.u);
        DPRINTF(TLBVerbose3, "paddr %#x ppn %#x\n", e[0]->paddr, e[0]->pte.ppn);
        if (traceFlag)
            DPRINTF(TLBtrace, "tlb hit in l1 but pf vaddr %#x,pc%#x\n", vaddr_trace, req->getPC());
        return fault;
    }
    assert(e[0] != nullptr);
    paddr = getEntryPaddr(e[0], vaddr);

    DPRINTF(TLBVerbosel2, "translate(vpn=%#x, asid=%#x): %#x pc%#x\n", vaddr,
            satp.asid, paddr, req->getPC());
    req->setPaddr(paddr);

    if (e[0]) {
        // same block
        if (traceFlag)
            DPRINTF(TLBtrace, "tlb hit in l1 vaddr %#x,pc%#x\n", vaddr_trace,
                    req->getPC());
        if ((forward_pre_block != vaddr_block) && (!forward_pre[L_L2L0]) && openForwardPre && (!pre_forward)) {
            if (forward_pre[L_L2L1] || forward_pre[L_L2sp1]) {
                sendPreHitOnHitRequest(forward_pre[L_L2sp1], forward_pre[L_L2L1], req, forward_pre_block,
                                       satp.asid, true, L2L1CheckLevel, status, pmode, mode, tc, translation);
            } else {
                if (forward_pre[L_L2L2] || forward_pre[L_L2sp2]) {
                    sendPreHitOnHitRequest(forward_pre[L_L2sp2], forward_pre[L_L2L2], req, forward_pre_block,
                                           satp.asid, true, L2L2CheckLevel, status, pmode, mode, tc, translation);
                } else {
                    if (satp.mode == AddrXlateMode::SV48 && (forward_pre[L_L2L3] || forward_pre[L_L2sp3])){
                        sendPreHitOnHitRequest(forward_pre[L_L2sp3], forward_pre[L_L2L3], req, forward_pre_block,
                                               satp.asid, true, L2L3CheckLevel, status, pmode, mode, tc, translation);
                    }
                }
            }
        }
        if ((back_pre_block != vaddr_block) && (!back_pre[L_L2L0]) && openBackPre && (!pre_back)) {
            if (back_pre[L_L2L1] || back_pre[L_L2sp1]) {
                sendPreHitOnHitRequest(back_pre[L_L2sp1], back_pre[L_L2L1], req, back_pre_block, satp.asid, false,
                                       L2L1CheckLevel, status, pmode, mode, tc, translation);
            }
        }
    }

    return NoFault;
}

PrivilegeMode
TLB::currentMemPriv(ThreadContext *tc, BaseMMU::Mode mode)
{
    STATUS status = (STATUS)tc->readMiscReg(MISCREG_STATUS);
    PrivilegeMode pmode = (PrivilegeMode)tc->readMiscReg(MISCREG_PRV);
    if (mode != BaseMMU::Execute && status.mprv == 1)
        pmode = (PrivilegeMode)(RegVal)status.mpp;
    return pmode;
}

PrivilegeMode
TLB::getMemPriv(ThreadContext *tc, BaseMMU::Mode mode)
{
    if (mode != BaseMMU::Execute) {
        const int tid = tc->threadId();
        if (tid >= 0) {
            const auto thread_idx = static_cast<size_t>(tid);
            if (thread_idx < oldPrivByThread.size() &&
                oldPrivByThread[thread_idx].valid) {
                return oldPrivByThread[thread_idx].ldst;
            }
        }
    }
    return currentMemPriv(tc, mode);
}

void
TLB::setOldPriv(ThreadContext *tc)
{
    const int tid = tc->threadId();
    assert(tid >= 0);
    const auto thread_idx = static_cast<size_t>(tid);
    if (oldPrivByThread.size() <= thread_idx) {
        oldPrivByThread.resize(thread_idx + 1);
    }
    oldPrivByThread[thread_idx].valid = true;
    oldPrivByThread[thread_idx].ldst = currentMemPriv(tc, BaseMMU::Read);
}

void
TLB::useNewPriv(ThreadContext *tc)
{
    const int tid = tc->threadId();
    if (tid < 0) {
        return;
    }
    const auto thread_idx = static_cast<size_t>(tid);
    if (thread_idx < oldPrivByThread.size()) {
        oldPrivByThread[thread_idx].valid = false;
    }
}

bool
TLB::hasTwoStageTranslation(ThreadContext *tc, const RequestPtr &req, BaseMMU::Mode mode)
{
    STATUS status = (STATUS)tc->readMiscReg(MISCREG_STATUS);
    int v_mode = tc->readMiscReg(MISCREG_VIRMODE);
    return (req->get_h_inst()) || (status.mprv && status.mpv) || v_mode;
}

bool
TLB::useTwoStageRoute(ThreadContext *tc, const RequestPtr &req,
                      BaseMMU::Mode mode)
{
    const auto pmode = getMemPriv(tc, mode);
    const SATP satp = tc->readMiscReg(MISCREG_SATP);
    const bool physical = (req->getFlags() & Request::PHYSICAL) ||
        pmode == PrivilegeMode::PRV_M || satp.mode == AddrXlateMode::BARE;
    if (!physical)
        return hasTwoStageTranslation(tc, req, mode);

    const SATP vsatp = tc->readMiscReg(MISCREG_VSATP);
    const HGATP hgatp = tc->readMiscReg(MISCREG_HGATP);
    return pmode < PrivilegeMode::PRV_M &&
        (hgatp.mode == NEMU_SATP_SV39 || vsatp.mode == NEMU_SATP_SV39 ||
         hgatp.mode == NEMU_SATP_SV48 || vsatp.mode == NEMU_SATP_SV48);
}

MMUMode
TLB::isaMMUCheck(ThreadContext *tc, Addr vaddr, BaseMMU::Mode mode)
{
    STATUS status = tc->readMiscReg(MISCREG_STATUS);
    PrivilegeMode pp = (PrivilegeMode)tc->readMiscReg(MISCREG_PRV);
    SATP satp = tc->readMiscReg(MISCREG_SATP);
    SATP vsatp = tc->readMiscReg(MISCREG_VSATP);
    int v_mode = tc->readMiscReg(MISCREG_VIRMODE);
    HGATP hgatp = tc->readMiscReg(MISCREG_HGATP);
    bool vm_enable = (status.mprv && (mode == BaseMMU::Execute) ? status.mpp : pp) < PRV_M &&
                     (satp.mode == 8 || (v_mode && (vsatp.mode == 8 || hgatp.mode == 8)));
    Addr vaMask = ((((Addr)1) << (63 - 38 + 1)) - 1);
    Addr vaMsbs = vaddr >> 38;
    bool vaMsbsOk = (vaMsbs == vaMask) || vaMsbs == 0 || !vm_enable;
    bool gpf = false;
    if ((v_mode == 1) && (vsatp.mode == 0)) {
        Addr maxgpa = ((((Addr)1) << (41)) - 1);
        if ((vaddr & ~maxgpa) == 0) {
            vaMsbsOk = 1;
        } else {
            gpf = true;
        }
    }
    assert(vaMsbsOk);
    return MMU_DIRECT;
}

Fault
TLB::translate(const RequestPtr &req, ThreadContext *tc,
               BaseMMU::Translation *translation, BaseMMU::Mode mode,
               bool &delayed, bool from_miss_queue, bool resume_l2_lookup)
{
    delayed = false;

    if (FullSystem) {
        PrivilegeMode pmode = getMemPriv(tc, mode);
        SATP satp = tc->readMiscReg(MISCREG_SATP);
        SATP vsatp = tc->readMiscReg(MISCREG_VSATP);
        HGATP hgatp = tc->readMiscReg(MISCREG_HGATP);
        int v_mode = tc->readMiscReg(MISCREG_VIRMODE);
        bool two_stage_translation = false;
        STATUS status = tc->readMiscReg(MISCREG_STATUS);

        if ((pmode == PrivilegeMode::PRV_M || satp.mode == AddrXlateMode::BARE))
            req->setFlags(Request::PHYSICAL);

        Fault fault;

        if (req->getFlags() & Request::PHYSICAL) {
            req->setTwoStageState(false, 0, 0);
            /**
             * we simply set the virtual address to physical address
             */

            if (useTwoStageRoute(tc, req, mode)) {
                fault = doTwoStageTranslate(req, tc, translation, mode, delayed,
                                             from_miss_queue, resume_l2_lookup);
            } else {
                req->setPaddr(req->getVaddr());
                fault = NoFault;
                assert(!req->get_h_inst());
            }
        } else {
            two_stage_translation = useTwoStageRoute(tc, req, mode);
            if (two_stage_translation) {
                assert((vsatp.mode == NEMU_SATP_SV39) || (hgatp.mode == NEMU_SATP_SV39)
                       || (vsatp.mode == NEMU_SATP_SV48) || (hgatp.mode == NEMU_SATP_SV48));
                fault = doTwoStageTranslate(req, tc, translation, mode, delayed,
                                             from_miss_queue, resume_l2_lookup);
            } else {
                req->setTwoStageState(false, 0, 0);
                if (!resume_l2_lookup)
                    controlNum++;
                fault = doTranslate(req, tc, translation, mode, delayed,
                                    from_miss_queue, resume_l2_lookup);
            }
        }

        // according to the RISC-V tests, negative physical addresses trigger
        // an illegal address exception.
        // TODO where is that written in the manual?
        if (!delayed && fault == NoFault && bits(req->getPaddr(), 63)) {
            ExceptionCode code;
            if (mode == BaseMMU::Read)
                code = ExceptionCode::LOAD_ACCESS;
            else if (mode == BaseMMU::Write) {
                code = ExceptionCode::STORE_ACCESS;
            }
            else
                code = ExceptionCode::INST_ACCESS;
            fault = std::make_shared<AddressFault>(req->getVaddr(), 0, code);
        }

        if (!delayed && fault == NoFault) {
            pma->check(req);

            // do pmp check if any checking condition is met.
            // mainFault will be NoFault if pmp checks are
            // passed, otherwise an address fault will be returned.
            fault = pmp->pmpCheck(req, mode, pmode, tc);
        }

        return fault;
    } else {
        // In the O3 CPU model, sometimes a memory access will be speculatively
        // executed along a branch that will end up not being taken where the
        // address is invalid.  In that case, return a fault rather than trying
        // to translate it (which will cause a panic).  Since RISC-V allows
        // unaligned memory accesses, this should only happen if the request's
        // length is long enough to wrap around from the end of the memory to
        // the start.
        assert(req->getSize() > 0);
        if (req->getVaddr() + req->getSize() - 1 < req->getVaddr())
            return std::make_shared<GenericPageTableFault>(req->getVaddr());

        Process * p = tc->getProcessPtr();

        Fault fault = p->pTable->translate(req);
        if (fault != NoFault)
            return fault;

        return NoFault;
    }
}

Fault
TLB::translateAtomic(const RequestPtr &req, ThreadContext *tc,
                     BaseMMU::Mode mode)
{
    bool delayed;
    return translate(req, tc, nullptr, mode, delayed);
}

void
TLB::translateTiming(const RequestPtr &req, ThreadContext *tc,
                     BaseMMU::Translation *translation, BaseMMU::Mode mode)
{
    bool delayed;
    assert(translation);
    Fault fault = translate(req, tc, translation, mode, delayed);
    if (!delayed){
        translation->finish(fault, req, tc, mode);
    }
    else
        translation->markDelayed();
}

void
TLB::configVmodeInTLB(const RequestPtr &req, ThreadContext *tc,
                      BaseMMU::Mode mode)
{
    SATP vsatp = tc->readMiscReg(MISCREG_VSATP);
    HGATP hgatp = tc->readMiscReg(MISCREG_HGATP);
    int v_mode = 0;
    PrivilegeMode two_stage_pmode = PrivilegeMode::PRV_M;

    effectiveTwoStagePriv(tc, req, mode, v_mode, two_stage_pmode);
    if (v_mode != 0) {
        req->setVsatp0Mode(vsatp.mode == 0);
        req->setTwoStageState(true, v_mode, two_stage_pmode);
        req->setTwoPtwWalk(true, PTW_TOP_LEVEL(vsatp.mode),
                           PTW_TOP_LEVEL(hgatp.mode), 0, false);
        req->setgPaddr(0);
    }
}

void
TLB::configFunctional(const RequestPtr &req, ThreadContext *tc,
                       BaseMMU::Mode mode)
{
    PrivilegeMode pmode = getMemPriv(tc, mode);
    SATP vsatp = tc->readMiscReg(MISCREG_VSATP);
    HGATP hgatp = tc->readMiscReg(MISCREG_HGATP);
    SATP satp = tc->readMiscReg(MISCREG_SATP);

    if ((pmode == PrivilegeMode::PRV_M || satp.mode == AddrXlateMode::BARE)) {
        req->setTwoStageState(false, 0, 0);
        if ((hgatp.mode == 8 || vsatp.mode == 8) && (pmode < PrivilegeMode::PRV_M)) {
            configVmodeInTLB(req, tc, mode);
        }
    } else {
        if (hasTwoStageTranslation(tc, req, mode)) {
            configVmodeInTLB(req, tc, mode);
        } else {
            req->setTwoStageState(false, 0, 0);
        }
    }
}

Fault
TLB::translateFunctional(const RequestPtr &req, ThreadContext *tc,
                         BaseMMU::Mode mode)
{
    const Addr vaddr = req->getVaddr();
    Addr paddr = vaddr;

    if (FullSystem) {
        MMU *mmu = static_cast<MMU *>(tc->getMMUPtr());

        PrivilegeMode pmode = mmu->getMemPriv(tc, mode);
        SATP satp = tc->readMiscReg(MISCREG_SATP);
        SATP vsatp = tc->readMiscReg(MISCREG_VSATP);
        HGATP hgatp = tc->readMiscReg(MISCREG_HGATP);
        if ((pmode != PrivilegeMode::PRV_M &&
             satp.mode != AddrXlateMode::BARE) ||
            ((hgatp.mode == AddrXlateMode::SV39 || vsatp.mode == AddrXlateMode::SV39 ||
              hgatp.mode == AddrXlateMode::SV48 || vsatp.mode == AddrXlateMode::SV48) &&
             (pmode < PrivilegeMode::PRV_M))) {
            Walker *walker = mmu->getDataWalker();
            unsigned logBytes;
            configFunctional(req, tc, mode);
            Fault fault = walker->startFunctional(
                    *this, req, tc, paddr, logBytes, mode);
            if (fault != NoFault)
                return fault;

            Addr masked_addr = vaddr & mask(logBytes);
            paddr |= masked_addr;
        }
    }
    else {
        Process *process = tc->getProcessPtr();
        const auto *pte = process->pTable->lookup(vaddr);

        if (!pte && mode != BaseMMU::Execute) {
            // Check if we just need to grow the stack.
            if (process->fixupFault(vaddr)) {
                // If we did, lookup the entry for the new page.
                pte = process->pTable->lookup(vaddr);
            }
        }

        if (!pte)
            return std::make_shared<GenericPageTableFault>(req->getVaddr());

        paddr = pte->paddr | process->pTable->pageOffset(vaddr);
    }

    DPRINTF(TLB, "Translated (functional) %#x -> %#x.\n", vaddr, paddr);
    req->setPaddr(paddr);
    pma->check(req);
    return pmp->pmpCheck(req, mode, static_cast<MMU *>(tc->getMMUPtr())->getMemPriv(tc, mode), tc);
}

void
TLB::translateFunctional(const RequestPtr &req, ThreadContext *tc,
                     BaseMMU::Translation *translation, BaseMMU::Mode mode)
{
    assert(translation);
    Fault fault = translateFunctional(req, tc, mode);
    translation->finish(fault, req, tc, mode);
}

Fault
TLB::finalizePhysical(const RequestPtr &req,
                      ThreadContext *tc, BaseMMU::Mode mode) const
{
    return NoFault;
}

Fault
TLB::checkPhysicalAccess(const RequestPtr &req,
                         ThreadContext *tc, BaseMMU::Mode mode)
{
    if (!FullSystem) {
        return NoFault;
    }
    pma->check(req);
    return pmp->pmpCheck(
        req, mode,
        static_cast<MMU *>(tc->getMMUPtr())->getMemPriv(tc, mode), tc);
}

void
TLB::serialize(CheckpointOut &cp) const
{
    // Shared L2 tables start cold on restore.
    if (!is_L1tlb)
        return;

    // Only store the entries in use.
    printf("serialize\n");
    const uint32_t _size = std::count_if(tlb.begin(), tlb.end(),
        [](const TlbEntry &entry) { return entry.trieHandle != nullptr; });
    SERIALIZE_SCALAR(_size);
    SERIALIZE_SCALAR(lruSeq);

    uint32_t _count = 0;
    for (uint32_t x = 0; x < size; x++) {
        if (tlb[x].trieHandle != nullptr)
            tlb[x].serializeSection(cp, csprintf("Entry%d", _count++));
    }
}

void
TLB::unserialize(CheckpointIn &cp)
{
    if (!is_L1tlb)
        return;

    // Do not allow to restore with a smaller tlb.
    printf("unserialize\n");
    uint32_t _size;
    UNSERIALIZE_SCALAR(_size);
    if (_size > size) {
        fatal("TLB size less than the one in checkpoint!");
    }

    UNSERIALIZE_SCALAR(lruSeq);

    for (uint32_t x = 0; x < _size; x++) {
        // Checkpoints store valid entries in way order without the holes.
        TlbEntry *newEntry = &tlb[x];

        newEntry->unserializeSection(cp, csprintf("Entry%d", x));
        Addr key_vaddr = newEntry->vaddr;
        unsigned trie_width =
            TlbEntryTrie::MaxBits - newEntry->logBytes + PGSHFT;
        if (newEntry->isCompressed && newEntry->l1CompressedNarrow) {
            const int narrow_idx = firstValidIdx(newEntry->validIdx);
            panic_if(narrow_idx < 0,
                     "compressed TLB entry has no valid subentry\n");
            key_vaddr += static_cast<Addr>(narrow_idx) << PageShift;
            trie_width = TlbEntryTrie::MaxBits;
        }
        Addr key = buildKey(key_vaddr, newEntry->asid, 0);
        newEntry->trieHandle = trie.insert(key, trie_width, newEntry);
        l1Replacement.reset(x, newEntry->lruSeq);
    }
}

TLB::TlbStats::TlbStats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(readHits, statistics::units::Count::get(), "read hits"),
      ADD_STAT(readMisses, statistics::units::Count::get(), "read misses"),
      ADD_STAT(readAccesses, statistics::units::Count::get(), "read accesses"),
      ADD_STAT(writeHits, statistics::units::Count::get(), "write hits"),
      ADD_STAT(writeMisses, statistics::units::Count::get(), "write misses"),
      ADD_STAT(writeAccesses, statistics::units::Count::get(),
               "write accesses"),
      ADD_STAT(readprefetchHits, statistics::units::Count::get(),
               "read prefetch Hits"),
      ADD_STAT(writeprefetchHits, statistics::units::Count::get(),
               "write prefetch Hits"),
      ADD_STAT(readprefetchAccesses, statistics::units::Count::get(),
               "read prefetch Accesses"),
      ADD_STAT(writeprefetchAccesses, statistics::units::Count::get(),
               "write prefetch Accesses"),
      ADD_STAT(readprefetchMisses, statistics::units::Count::get(),
               "read prefetch Misses"),
      ADD_STAT(writeprefetchMisses, statistics::units::Count::get(),
               "write prefetch Misses"),
      ADD_STAT(writeHitsSquashed, statistics::units::Count::get(),
               "write squashed hits"),
      ADD_STAT(readHitsSquashed, statistics::units::Count::get(),
               "read squashed hits"),
      ADD_STAT(squashedInsert, statistics::units::Count::get(),
               "number of squashed pte insert"),
      ADD_STAT(ALLInsert, statistics::units::Count::get(),
               "number of all pte insert"),
      ADD_STAT(backHits, statistics::units::Count::get(),
               "number of backHitst"),
      ADD_STAT(usedBackPre, statistics::units::Count::get(),
               "number of used back pre"),
      ADD_STAT(removeNoUseBackPre, statistics::units::Count::get(),
               "number of unused back pre"),
      ADD_STAT(usedForwardPre, statistics::units::Count::get(),
               "number of used forward pre"),
      ADD_STAT(removeNoUseForwardPre, statistics::units::Count::get(),
               "number of unused forward pre"),
      ADD_STAT(writeL2l0TlbMisses, statistics::units::Count::get(),
               "non-hidden write lookup misses in the L2 TLB L0 table"),
      ADD_STAT(ReadL2l0TlbMisses, statistics::units::Count::get(),
               "non-hidden non-write lookup misses in the L2 TLB L0 table"),
      ADD_STAT(writeL2Tlbl0Hits, statistics::units::Count::get(),
               "write hits in l2tlb"),
      ADD_STAT(ReadL2Tlbl0Hits, statistics::units::Count::get(),
               "read hits in l2tlb"),
      ADD_STAT(l2TlbReadHits, statistics::units::Count::get(),
               "non-hidden non-write hits by L2 TLB bank"),
      ADD_STAT(l2TlbReadMisses, statistics::units::Count::get(),
               "non-hidden non-write misses by L2 TLB bank"),
      ADD_STAT(l2TlbReadAccesses, statistics::units::Count::get(),
               "non-hidden non-write accesses by L2 TLB bank"),
      ADD_STAT(l2TlbWriteHits, statistics::units::Count::get(),
               "non-hidden write hits by L2 TLB bank"),
      ADD_STAT(l2TlbWriteMisses, statistics::units::Count::get(),
               "non-hidden write misses by L2 TLB bank"),
      ADD_STAT(l2TlbWriteAccesses, statistics::units::Count::get(),
               "non-hidden write accesses by L2 TLB bank"),
      ADD_STAT(l2TlbEvictions, statistics::units::Count::get(),
               "capacity evictions by L2 TLB bank"),
      ADD_STAT(squashedInsertL2, statistics::units::Count::get(),
               "number of l2 squashe pte insert"),
      ADD_STAT(ALLInsertL2, statistics::units::Count::get(),
               "number of all l2 pte insert"),
      ADD_STAT(writeL2l0TlbSquashedHits, statistics::units::Count::get(),
               "l2 write squashed hits"),
      ADD_STAT(ReadL2l0TlbSquashedHits, statistics::units::Count::get(),
               "l2 read squashed hits"),
      ADD_STAT(l1tlbRemove, statistics::units::Count::get(),
               "l1tlb remove num"),
      ADD_STAT(l1tlbEvictions, statistics::units::Count::get(),
               "valid L1 TLB entries evicted on refill"),
      ADD_STAT(l1tlbUsedRemove, statistics::units::Count::get(),
               "l1tlb used remove"),
      ADD_STAT(l1tlbUnusedRemove, statistics::units::Count::get(),
               "l1tlb unused remove"),
      ADD_STAT(l1CompressPotentialAttempts, statistics::units::Count::get(),
               "number of direct level-0 PTW leaf blocks checked for L1 TLB compression"),
      ADD_STAT(l1CompressPotentialBlocks, statistics::units::Count::get(),
               "number of direct level-0 PTW leaf blocks with at least two compressible entries"),
      ADD_STAT(l1CompressPotentialPages, statistics::units::Count::get(),
               "number of compressible 4KB PTEs seen in checked L1 compression blocks"),
      ADD_STAT(l1CompressPotentialSavedEntries, statistics::units::Count::get(),
               "ideal L1 entry savings if each compressible block is stored as one compressed entry"),
      ADD_STAT(l1CompressPotentialPagesPerBlock, statistics::units::Count::get(),
               "histogram of compressible 4KB PTE count per checked block"),
      ADD_STAT(l1CompressedBlocks, statistics::units::Count::get(),
               "number of direct level-0 PTW leaf blocks inserted as L1 compressed entries"),
      ADD_STAT(l1CompressedPages, statistics::units::Count::get(),
               "number of 4KB PTEs covered by inserted L1 compressed entries"),
      ADD_STAT(l1CompressedSavedEntries, statistics::units::Count::get(),
               "actual L1 entry savings from inserted L1 compressed entries"),
      ADD_STAT(l1CompressedLookupHits, statistics::units::Count::get(),
               "number of demand L1 lookups served by valid compressed entries"),
      ADD_STAT(l1CompressedLookupMisses, statistics::units::Count::get(),
               "number of demand L1 lookups that matched a compressed entry but missed its valid index"),
      ADD_STAT(l1CompressedLookupFallbackHits, statistics::units::Count::get(),
               "number of demand L1 compressed lookups recovered by fallback candidates"),
      ADD_STAT(l1CompressedLookupFallbackMisses, statistics::units::Count::get(),
               "number of demand L1 compressed lookups still missing after fallback"),
      ADD_STAT(l1CompressedNarrowInserts, statistics::units::Count::get(),
               "number of L1 compressed entries stored with a narrow fallback key"),
      ADD_STAT(l1InitialLookupHits, statistics::units::Count::get(),
               "number of non-prefetch direct one-stage initial L1 lookup hits"),
      ADD_STAT(l1InitialLookupMisses, statistics::units::Count::get(),
               "number of non-prefetch direct one-stage initial L1 lookup misses"),
      ADD_STAT(l1InitialCompressedHits, statistics::units::Count::get(),
               "number of non-prefetch direct one-stage initial L1 lookup hits served by compressed entries"),
      ADD_STAT(l2tlbRemove, statistics::units::Count::get(),
               "l2tlb remove"),
      ADD_STAT(l2tlbUsedRemove, statistics::units::Count::get(),
               "l2sptlb used remove"),
      ADD_STAT(l2tlbUnusedRemove, statistics::units::Count::get(),
               "l2sptlb unused remove"),
      ADD_STAT(hitPreEntry, statistics::units::Count::get(),
               "number of pre entry hit"),
      ADD_STAT(hitPreNum, statistics::units::Count::get(),
               "number of pre hit times"),
      ADD_STAT(RemovePreUnused, statistics::units::Count::get(),
               "remove unused pre number"),
      ADD_STAT(AllPre, statistics::units::Count::get(), "all pre num"),
      ADD_STAT(hits, statistics::units::Count::get(),
               "Total TLB (read and write) hits", readHits + writeHits),
      ADD_STAT(misses, statistics::units::Count::get(),
               "Total TLB (read and write) misses", readMisses + writeMisses),
      ADD_STAT(accesses, statistics::units::Count::get(),
               "Total TLB (read and write) accesses",
               readAccesses + writeAccesses)
{
    l2TlbReadHits.init(L_L2SUM).flags(gem5::statistics::total);
    l2TlbReadMisses.init(L_L2SUM).flags(gem5::statistics::total);
    l2TlbReadAccesses.init(L_L2SUM).flags(gem5::statistics::total);
    l2TlbWriteHits.init(L_L2SUM).flags(gem5::statistics::total);
    l2TlbWriteMisses.init(L_L2SUM).flags(gem5::statistics::total);
    l2TlbWriteAccesses.init(L_L2SUM).flags(gem5::statistics::total);
    l2TlbEvictions.init(L_L2SUM).flags(gem5::statistics::total);

    const std::array<const char *, L_L2sp3 + 1> l2BankNames = {
        "unused", "L3", "L2", "L1", "L0", "SP"};
    for (int level = L_L2L3; level <= L_L2sp3; ++level) {
        const char *bank = l2BankNames[level];
        l2TlbReadHits.subname(level, bank);
        l2TlbReadMisses.subname(level, bank);
        l2TlbReadAccesses.subname(level, bank);
        l2TlbWriteHits.subname(level, bank);
        l2TlbWriteMisses.subname(level, bank);
        l2TlbWriteAccesses.subname(level, bank);
        l2TlbEvictions.subname(level, bank);
    }

    l2tlbRemove
        .init(L_L2SUM)
        .flags(gem5::statistics::total);
    l2tlbUsedRemove
        .init(L_L2SUM)
        .flags(gem5::statistics::total);
    l2tlbUnusedRemove
        .init(L_L2SUM)
        .flags(gem5::statistics::total);
    l1CompressPotentialPagesPerBlock
        .init(l2tlbLineSize + 1)
        .flags(gem5::statistics::total);
    for (int i = 0; i <= l2tlbLineSize; i++) {
        l1CompressPotentialPagesPerBlock.subname(i, csprintf("%d_pages", i));
    }
}

Port *
TLB::getTableWalkerPort()
{
    return &walker->getPort("port");
}

} // namespace gem5
