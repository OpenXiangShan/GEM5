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

#ifndef __ARCH_RISCV_TLB_REPLACEMENT_POLICIES_RANDOM_RP_HH__
#define __ARCH_RISCV_TLB_REPLACEMENT_POLICIES_RANDOM_RP_HH__

#include "arch/riscv/tlb_replacement_policies/base.hh"
#include "base/random.hh"

namespace gem5
{

struct TlbRandomRPParams;

namespace RiscvISA
{

/** Random replacement with an independent RNG for each table. */
class TlbRandom : public TlbReplacementPolicy
{
  private:
    mutable gem5::Random rng;

  public:
    TlbRandom(const TlbRandomRPParams &p);

    // TLBs use their free lists before asking a policy for a victim.
    void invalidate(const Data &) override {}
    void touchOnHit(const Data &, const Access &) const override {}
    void resetOnFill(const Data &, const Access &) const override {}
    Data instantiateEntry() override { return {}; }

    ReplaceableEntry *getVictim(
        const ReplacementCandidates &candidates) const override;
};

} // namespace RiscvISA
} // namespace gem5

#endif // __ARCH_RISCV_TLB_REPLACEMENT_POLICIES_RANDOM_RP_HH__
