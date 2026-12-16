/***************************************************************************************
 * Copyright (c) 2026 Beijing Institute of Open Source Chip (BOSC)
 *
 * This file is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 *
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 *
 * See the Mulan PSL v2 for more details.
 ***************************************************************************************/

#ifndef __ARCH_RISCV_TLB_REPLACEMENT_POLICIES_LRU_RP_HH__
#define __ARCH_RISCV_TLB_REPLACEMENT_POLICIES_LRU_RP_HH__

#include <cstdint>

#include "arch/riscv/tlb_replacement_policies/base.hh"

namespace gem5
{

struct TlbLRURPParams;

namespace RiscvISA
{

/** LRU ordered by TLB events, including events within the same tick. */
class TlbLRU : public TlbReplacementPolicy
{
  private:
    struct LruData : replacement_policy::ReplacementData
    {
        uint64_t sequence = 0;
    };

  public:
    TlbLRU(const TlbLRURPParams &p);

    Data instantiateEntry() override;
    void invalidate(const Data &data) override;
    void resetOnFill(const Data &data, const Access &access) const override;
    void touchOnHit(const Data &data, const Access &access) const override;
    ReplaceableEntry *getVictim(
        const ReplacementCandidates &candidates) const override;
};

} // namespace RiscvISA
} // namespace gem5

#endif // __ARCH_RISCV_TLB_REPLACEMENT_POLICIES_LRU_RP_HH__
