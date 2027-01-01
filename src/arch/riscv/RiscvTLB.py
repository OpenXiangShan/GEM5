# -*- mode:python -*-

# Copyright (c) 2007 MIPS Technologies, Inc.
# Copyright (c) 2020 Barkhausen Institut
# Copyright (c) 2021 Huawei International
# All rights reserved.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions are
# met: redistributions of source code must retain the above copyright
# notice, this list of conditions and the following disclaimer;
# redistributions in binary form must reproduce the above copyright
# notice, this list of conditions and the following disclaimer in the
# documentation and/or other materials provided with the distribution;
# neither the name of the copyright holders nor the names of its
# contributors may be used to endorse or promote products derived from
# this software without specific prior written permission.
#
# THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
# "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
# LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
# A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
# OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
# SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
# LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
# DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
# THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
# (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

from m5.params import *
from m5.proxy import *

from m5.objects.BaseTLB import BaseTLB
from m5.objects.ClockedObject import ClockedObject
from m5.objects.TlbReplacementPolicies import TlbTreePLRURP

class RiscvPagetableWalker(ClockedObject):
    type = 'RiscvPagetableWalker'
    cxx_class = 'gem5::RiscvISA::Walker'
    cxx_header = 'arch/riscv/pagetable_walker.hh'

    port = RequestPort("Port for the hardware table walker")
    system = Param.System(Parent.any, "system object")
    num_squash_per_cycle = Param.Unsigned(4,
            "Number of outstanding walks that can be squashed per cycle")
    #notice :only partial testing of open ptwsquash was carried out
    #open it may have some bugs
    enable_l1l2_replace = Param.Bool(True,"enable hit in l2tlb replace to l1tlb")
    ptw_squash = Param.Bool(False,
    "when squash xs will continue ptw until ptw finish")
    # Grab the pma_checker from the MMU
    pma_checker = Param.PMAChecker(Parent.any, "PMA Checker")
    pmp = Param.PMP(Parent.any, "PMP")
    open_nextline = Param.Bool(True, "open nextline pre")
    enable_ptw_level_limit = Param.Bool(True,
            "Enable one-stage direct PTW parallelism limits by walk level")
    ptw_level0_limit = Param.Unsigned(6, "PTW level-0 parallelism limit")
    ptw_level1_limit = Param.Unsigned(1, "PTW level-1 parallelism limit")
    ptw_level2_limit = Param.Unsigned(1, "PTW level-2 parallelism limit")
    ptw_level3_limit = Param.Unsigned(1, "PTW level-3 parallelism limit")
    ptw_miss_queue_size = Param.Unsigned(40,
            "Number of pending one-stage direct PTW misses")
    hptw_limit = Param.Unsigned(1,
            "Max concurrent G-stage HPTW walks (0 disables; 1=KMHv3 RTL, 4=h-perf-opt)")

class RiscvTLB(BaseTLB):
    type = 'RiscvTLB'
    cxx_class = 'gem5::RiscvISA::TLB'
    cxx_header = 'arch/riscv/tlb.hh'

    is_dtlb = Param.Bool(False, "the tlb is dtlb")
    is_L1tlb = Param.Bool(True,"the tlb is l1tlb")
    is_stage2 = Param.Bool(False,"the tlb is private l2tlb")
    is_the_sharedL2 = Param.Bool(False,"the tlb is shared l2tlb")
    size = Param.Int(48, "TLB size")
    l2tlb_l1_size = Param.Int(8, "l2TLB_l1 size")
    l2tlb_l2_size = Param.Int(16, "l2TLB_l2 size")
    l2tlb_l3_size = Param.Int(16, "l2TLB_l3 size")
    l2tlb_l0_size = Param.Int(256, "l2TLB_l0 size")
    l2tlb_sp_size = Param.Int(16, "l2TLB_sp size")

    dtlb_l2_request_cycles = Param.Unsigned(2, "DTLB miss to L2 request latency")
    itlb_l2_request_cycles = Param.Unsigned(5, "ITLB miss to L2 request latency")
    l2_lookup_cycles = Param.Unsigned(3, "Parallel L2 TLB lookup latency")
    l2_two_stage_lookup_cycles = Param.Unsigned(12, "Combined VS/G lookup and handoff latency")
    dtlb_l2_refill_cycles = Param.Unsigned(2, "L2-to-DTLB response and refill latency")
    itlb_l2_refill_cycles = Param.Unsigned(3, "L2-to-ITLB response and refill latency")

    replacement_policy = Param.BaseReplacementPolicy(
        TlbTreePLRURP(num_leaves=Parent.size),
        "L1 TLB replacement policy")

    _L2_L1_WAYS = 2
    _L2_L0_WAYS = 4
    l2_l3_replacement_policy = Param.BaseReplacementPolicy(
        TlbTreePLRURP(num_leaves=Parent.l2tlb_l3_size),
        "L2 TLB L3 replacement policy")
    l2_l2_replacement_policy = Param.BaseReplacementPolicy(
        TlbTreePLRURP(num_leaves=Parent.l2tlb_l2_size),
        "L2 TLB L2 replacement policy")
    l2_l1_replacement_policy = Param.BaseReplacementPolicy(
        TlbTreePLRURP(num_leaves=_L2_L1_WAYS),
        "L2 TLB L1 replacement policy")
    l2_l0_replacement_policy = Param.BaseReplacementPolicy(
        TlbTreePLRURP(num_leaves=_L2_L0_WAYS),
        "L2 TLB L0 replacement policy")
    l2_sp_replacement_policy = Param.BaseReplacementPolicy(
        TlbTreePLRURP(num_leaves=Parent.l2tlb_sp_size),
        "L2 TLB shared superpage replacement policy")

    enable_l1_direct_compression = Param.Bool(
        False, "enable L1 direct one-stage TLB compression")
    g_mid_lookup_cycles = Param.Unsigned(
        3, "Mid-walk G-stage L2TLB lookup latency in cycles "
           "(0 for zero-cycle lookup)")
    regulation_num = Param.Int(70000, "train nextline num")
    arch_db = Param.ArchDBer(Parent.any, "Arch DB")
    walker = Param.RiscvPagetableWalker(\
            RiscvPagetableWalker(), "page table walker")
    # Grab the pma_checker from the MMU
    pma_checker = Param.PMAChecker(Parent.any, "PMA Checker")
    pmp  = Param.PMP(Parent.any, "Physical Memory Protection Unit")
    is_open_nextline = Param.Bool(True, "open auto adjustment nextline")
    #G_pre_size = Param.Int(32,"g_pre size")
    forward_pre_size = Param.Int(32,"g_pre size")
    open_forward_pre = Param.Bool(False,"open g_pre")
    open_back_pre = Param.Bool(False,"open back_pre")
    initial_back_pre_precision_value = Param.Bool(False,"initial value of back_pre_precision")
    initial_forward_pre_precision_value = Param.Bool(False,"initial value of forward_pre_precision")

class RiscvTLBL2(RiscvTLB):
    is_L1tlb = False
    is_the_sharedL2 = True
