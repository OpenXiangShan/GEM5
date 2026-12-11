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

#ifndef __ARCH_RISCV_TLB_REPLACEMENT_POLICIES_TREE_PLRU_RP_HH__
#define __ARCH_RISCV_TLB_REPLACEMENT_POLICIES_TREE_PLRU_RP_HH__

#include <cstddef>
#include <memory>
#include <vector>

#include "arch/riscv/tlb_replacement_policies/base.hh"

namespace gem5
{

struct TlbTreePLRURPParams;

namespace RiscvISA
{

/** Tree-PLRU for TLB sets instantiated in way order. */
class TlbTreePLRU : public TlbReplacementPolicy
{
  private:
    using Tree = std::vector<bool>;

    struct TreeData : replacement_policy::ReplacementData
    {
        TreeData(size_t way, const std::shared_ptr<Tree> &tree)
            : way(way), tree(tree)
        {}

        const size_t way;
        const std::shared_ptr<Tree> tree;
    };

    const size_t numLeaves;
    size_t nextWay = 0;
    std::shared_ptr<Tree> currentTree;

  public:
    TlbTreePLRU(const TlbTreePLRURPParams &p);

    size_t getNumLeaves() const { return numLeaves; }

    Data instantiateEntry() override;
    // TLB validity controls empty-way selection independently of the tree.
    void invalidate(const Data &) override {}
    void resetOnFill(const Data &data, const Access &access) const override;
    void touchOnHit(const Data &data, const Access &) const override;
    ReplaceableEntry *getVictim(
        const ReplacementCandidates &candidates) const override;
};

} // namespace RiscvISA
} // namespace gem5

#endif // __ARCH_RISCV_TLB_REPLACEMENT_POLICIES_TREE_PLRU_RP_HH__
