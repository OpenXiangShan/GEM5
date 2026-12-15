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

#include "arch/riscv/tlb_replacement_policies/lru_rp.hh"

#include <algorithm>
#include <cassert>

#include "params/TlbLRURP.hh"

namespace gem5
{
namespace RiscvISA
{

TlbLRU::TlbLRU(const TlbLRURPParams &p) : TlbReplacementPolicy(p)
{
}

TlbReplacementPolicy::Data
TlbLRU::instantiateEntry()
{
    return std::make_shared<LruData>();
}

void
TlbLRU::invalidate(const Data &data)
{
    static_cast<LruData &>(*data).sequence = 0;
}

void
TlbLRU::resetOnFill(const Data &data, const Access &access) const
{
    touchOnHit(data, access);
}

void
TlbLRU::touchOnHit(const Data &data, const Access &access) const
{
    static_cast<LruData &>(*data).sequence = access.sequence;
}

ReplaceableEntry *
TlbLRU::getVictim(const ReplacementCandidates &candidates) const
{
    assert(!candidates.empty());
    // Candidates are supplied in slot order. Keep the first on a tie.
    return *std::min_element(candidates.begin(), candidates.end(),
        [](const auto *a, const auto *b) {
            return static_cast<const LruData &>(*a->replacementData).sequence <
                   static_cast<const LruData &>(*b->replacementData).sequence;
        });
}

} // namespace RiscvISA
} // namespace gem5
