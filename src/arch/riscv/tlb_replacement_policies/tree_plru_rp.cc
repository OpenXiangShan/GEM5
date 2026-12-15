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

static size_t
splitWay(size_t first, size_t end)
{
    return first + (size_t{1} << floorLog2(end - first - 1));
}

TlbTreePLRU::TlbTreePLRU(const TlbTreePLRURPParams &p)
    : TlbReplacementPolicy(p), numLeaves(p.num_leaves)
{
    fatal_if(numLeaves == 0, "%s requires at least one leaf", name());
}

TlbReplacementPolicy::Data
TlbTreePLRU::instantiateEntry()
{
    if (nextWay == 0)
        currentTree = std::make_shared<Tree>(numLeaves - 1, false);
    auto data = std::make_shared<TreeData>(nextWay, currentTree);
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
    size_t first = 0;
    size_t end = numLeaves;
    while (end - first > 1) {
        const size_t split = splitWay(first, end);
        const bool touched_upper = entry.way >= split;
        tree[split - 1] = !touched_upper;
        if (touched_upper)
            first = split;
        else
            end = split;
    }
}

ReplaceableEntry *
TlbTreePLRU::getVictim(const ReplacementCandidates &candidates) const
{
    assert(candidates.size() == numLeaves);
    const auto &head = static_cast<const TreeData &>(
        *candidates.front()->replacementData);
    const auto &tree = *head.tree;
    size_t first = 0;
    size_t end = numLeaves;
    while (end - first > 1) {
        const size_t split = splitWay(first, end);
        if (tree[split - 1])
            first = split;
        else
            end = split;
    }
    return candidates[first];
}

} // namespace RiscvISA
} // namespace gem5
