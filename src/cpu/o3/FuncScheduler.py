# Copyright (c) 2017 ARM Limited
# All rights reserved
#
# The license below extends only to copyright in the software and shall
# not be construed as granting a license to any other intellectual
# property including but not limited to intellectual property relating
# to a hardware implementation of the functionality of the software
# licensed hereunder.  You may use the software subject to the license
# terms below provided that you ensure that this notice is replicated
# unmodified and in its entirety in all distributions of the software,
# modified or unmodified, in source code or in binary form.
#
# Copyright (c) 2006-2007 The Regents of The University of Michigan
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

from m5.SimObject import SimObject
from m5.params import *
from m5.objects.FuncUnit import *
from m5.objects.FuncUnitConfig import *

class FUPool(SimObject):
    type = 'FUPool'
    cxx_class = 'gem5::o3::FUPool'
    cxx_header = "cpu/o3/fu_pool.hh"
    FUList = VectorParam.FUDesc("list of FU's for this pool")

class SpecWakeupChannel(SimObject):
    type = 'SpecWakeupChannel'
    cxx_class = 'gem5::o3::SpecWakeupChannel'
    cxx_header = "cpu/o3/issue_queue.hh"

    srcs = VectorParam.String("dest IQ name (data path: srcIQ -> dstIQ)")
    dsts = VectorParam.String("dest IQ name")

class IssuePort(SimObject):
    type = 'IssuePort'
    cxx_class = 'gem5::o3::IssuePort'
    cxx_header = "cpu/o3/issue_queue.hh"

    fu = VectorParam.FUDesc("Combined FU")
    rp = VectorParam.Int([], "Integer register read port id and priority ()")

class BaseSelector(SimObject):
    type = 'BaseSelector'
    cxx_class = 'gem5::o3::BaseSelector'
    cxx_header = "cpu/o3/issue_queue.hh"

class PAgeSelector(BaseSelector):
    type = 'PAgeSelector'
    cxx_class = 'gem5::o3::PAgeSelector'
    cxx_header = "cpu/o3/issue_queue.hh"

    piece = Param.Int(2, "number of instructions in a group")

class IssueQue(SimObject):
    type = 'IssueQue'
    cxx_class = 'gem5::o3::IssueQue'
    cxx_header = "cpu/o3/issue_queue.hh"

    name = Param.String("IQ name")
    size = Param.Int(16, "")
    replayQSize = Param.Unsigned(
        32, "Maximum per-IQ load/store replay queue occupancy before backpressure")
    inports = Param.Int(2, "")
    scheduleToExecDelay = Param.Cycles(2, "")
    deferNewEnqueueSelection = Param.Bool(
        False, "Delay selection of newly enqueued instructions until the next cycle"
    )
    vectorSplitUnits = Param.Unsigned(
        2, "Number of independent vector load/store split units per direction")
    oports = VectorParam.IssuePort("")
    sel = Param.BaseSelector(BaseSelector(), "Selector for this IQ")
    smtIQWatermark = Param.Int(0, "SMT IQ watermark per thread")

class Scheduler(SimObject):
    type = 'Scheduler'
    cxx_class = 'gem5::o3::Scheduler'
    cxx_header = "cpu/o3/issue_queue.hh"

    IQs = VectorParam.IssueQue([], "")
    specWakeupNetwork = VectorParam.SpecWakeupChannel([], "")
    xbarWakeup = Param.Bool(False, "use xbar wakeup network, (will override specWakeupNetwork)")
    useOldDisp = Param.Bool(False, "Use old dispatch algorithm")
    enableMainRdpOpt = Param.Bool(False, "Enable TX dynamic read port optimization")
    enableFpSpecWakeup = Param.Bool(
        True, "Enable speculative wakeup for scalar FP instructions from "
        "FMUL/FMA producers"
    )

    enableFpDivSqrtPipelining = Param.Bool(
        False,
        "Pipeline scalar FP DIV/SQRT with fixed latencies by precision; "
        "override FU descriptors while retaining shared issue/output ports",
    )

    enableLoadFanoutStats = Param.Bool(
        False,
        "Collect per-load unique last-source fanout statistics without changing "
        "scheduling",
    )
    enableLoadFanoutPredictor = Param.Bool(
        False,
        "Enable the PC-indexed 2-bit load fanout predictor. Positive predictions "
        "only affect scheduling when loadFanoutPriorityMask is non-zero.",
    )
    loadFanoutPriorityMask = Param.Unsigned(
        0,
        "Bitmask for predicted-high-fanout load scheduling: "
        "1=IQ ready queue, 2=per-IQ LRQ replayQ and LSQ replay arbitration, "
        "4=S1 bank-conflict arbitration. Zero preserves baseline behavior.",
    )
    loadFanoutTableSize = Param.Unsigned(
        4096,
        "Number of PC-indexed 2-bit saturating counters (must be a power of two)",
    )
    loadFanoutTrainThreshold = Param.Unsigned(
        3,
        "Unique last-source consumer count at or above which a committed load "
        "trains the counter high",
    )
    loadFanoutPredictThreshold = Param.Unsigned(
        3,
        "2-bit counter value at or above which a load is predicted high-fanout "
        "(1..3)",
    )
    loadFanoutRobStallCycles = Param.Unsigned(
        32,
        "Consecutive ROBFull, blocked-head, or no-commit cycles before "
        "load-fanout priority falls back to age order; zero disables this fallback",
    )
    loadFanoutAgeLimit = Param.Cycles(
        64,
        "Ready age after which an older eligible instruction forces age-order "
        "arbitration; zero disables this anti-starvation fallback",
    )

    intRegfileBanks = Param.Int(1, "number of integer register file banks")
    enableSpMT = Param.Bool(False, "Enable SpMT mode")
