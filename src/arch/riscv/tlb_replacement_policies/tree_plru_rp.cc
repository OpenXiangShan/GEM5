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

#include "arch/riscv/tlb_replacement_policies/tree_plru_rp.hh"

#include <cassert>

#include "base/intmath.hh"
#include "base/logging.hh"
#include "params/TlbTreePLRURP.hh"

namespace gem5
{
namespace RiscvISA
{

TlbTreePLRU::TlbTreePLRU(const TlbTreePLRURPParams &p)
    : TlbReplacementPolicy(p), numLeaves(p.num_leaves)
{
    fatal_if(!isPowerOf2(numLeaves),
             "%s requires a power-of-two number of leaves", name());
}

TlbReplacementPolicy::Data
TlbTreePLRU::instantiateEntry()
{
    if (nextWay == 0)
        currentTree = std::make_shared<Tree>(numLeaves - 1, false);
    auto data = std::make_shared<TreeData>(numLeaves - 1 + nextWay, currentTree);
    nextWay = (nextWay + 1) % numLeaves;
    return data;
}

void
TlbTreePLRU::resetOnFill(const Data &data, const Access &access) const
{
    touchOnHit(data, access);
}

void
TlbTreePLRU::touchOnHit(const Data &data, const Access &) const
{
    const auto &entry = static_cast<const TreeData &>(*data);
    auto &tree = *entry.tree;
    for (size_t node = entry.leaf; node != 0;) {
        // Odd indices are left children. Point the parent away from this way.
        const bool went_left = node % 2 != 0;
        node = (node - 1) / 2;
        tree[node] = went_left;
    }
}

ReplaceableEntry *
TlbTreePLRU::getVictim(const ReplacementCandidates &candidates) const
{
    assert(candidates.size() == numLeaves);
    const auto &head = static_cast<const TreeData &>(
        *candidates.front()->replacementData);
    const auto &tree = *head.tree;
    size_t node = 0;
    while (node < tree.size())
        node = 2 * node + 1 + tree[node];
    return candidates[node - tree.size()];
}

} // namespace RiscvISA
} // namespace gem5
