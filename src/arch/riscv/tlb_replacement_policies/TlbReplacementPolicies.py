# Copyright (c) 2026 Beijing Institute of Open Source Chip (BOSC)
#
# This file is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
#          http://license.coscl.org.cn/MulanPSL2
#
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
#
# See the Mulan PSL v2 for more details.

from m5.objects.ReplacementPolicies import BaseReplacementPolicy
from m5.params import Param


class BaseTlbReplacementPolicy(BaseReplacementPolicy):
    type = "BaseTlbReplacementPolicy"
    abstract = True
    cxx_class = "gem5::RiscvISA::TlbReplacementPolicy"
    cxx_header = "arch/riscv/tlb_replacement_policies/base.hh"


class TlbLRURP(BaseTlbReplacementPolicy):
    type = "TlbLRURP"
    cxx_class = "gem5::RiscvISA::TlbLRU"
    cxx_header = "arch/riscv/tlb_replacement_policies/lru_rp.hh"


class TlbRandomRP(BaseTlbReplacementPolicy):
    type = "TlbRandomRP"
    cxx_class = "gem5::RiscvISA::TlbRandom"
    cxx_header = "arch/riscv/tlb_replacement_policies/random_rp.hh"

    seed = Param.UInt32(5489, "Seed for this TLB table's random replacement")


class TlbTreePLRURP(BaseTlbReplacementPolicy):
    type = "TlbTreePLRURP"
    cxx_class = "gem5::RiscvISA::TlbTreePLRU"
    cxx_header = "arch/riscv/tlb_replacement_policies/tree_plru_rp.hh"

    num_leaves = Param.Unsigned("Number of ways in each TLB set")
