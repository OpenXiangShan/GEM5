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

#include "arch/riscv/tlb_replacement_policies/random_rp.hh"

#include <cassert>

#include "params/TlbRandomRP.hh"

namespace gem5
{
namespace RiscvISA
{

TlbRandom::TlbRandom(const TlbRandomRPParams &p)
    : TlbReplacementPolicy(p), rng(p.seed)
{
}

ReplaceableEntry *
TlbRandom::getVictim(const ReplacementCandidates &candidates) const
{
    assert(!candidates.empty());
    return candidates[rng.random<unsigned>(0, candidates.size() - 1)];
}

} // namespace RiscvISA
} // namespace gem5
