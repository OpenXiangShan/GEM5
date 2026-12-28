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

#ifndef __ARCH_RISCV_TLB_REPLACEMENT_POLICIES_BASE_HH__
#define __ARCH_RISCV_TLB_REPLACEMENT_POLICIES_BASE_HH__

#include <cstdint>
#include <memory>

#include "base/logging.hh"
#include "mem/cache/replacement_policies/base.hh"
#include "params/BaseTlbReplacementPolicy.hh"

namespace gem5
{
namespace RiscvISA
{

/** Extends replacement events with information supplied by the TLB. */
class TlbReplacementPolicy : public replacement_policy::Base
{
  public:
    using Data = std::shared_ptr<replacement_policy::ReplacementData>;

    struct Access
    {
        // Monotonic event order, including accesses within the same tick.
        uint64_t sequence;
    };

    TlbReplacementPolicy(const BaseTlbReplacementPolicyParams &p) : Base(p)
    {}

    virtual void resetOnFill(const Data &data, const Access &access) const = 0;
    virtual void touchOnHit(const Data &data, const Access &access) const = 0;

  private:
    void reset(const Data &) const final
    {
        panic("TLB replacement policy reset requires a TLB access");
    }

    void touch(const Data &) const final
    {
        panic("TLB replacement policy touch requires a TLB access");
    }
};

} // namespace RiscvISA
} // namespace gem5

#endif // __ARCH_RISCV_TLB_REPLACEMENT_POLICIES_BASE_HH__
