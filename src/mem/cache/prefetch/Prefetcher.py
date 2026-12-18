# Copyright (c) 2012, 2014, 2019 ARM Limited
# All rights reserved.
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
# Copyright (c) 2005 The Regents of The University of Michigan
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

from m5.SimObject import *
from m5.params import *
from m5.proxy import *

from m5.objects.ClockedObject import ClockedObject
from m5.objects.IndexingPolicies import *
from m5.objects.ReplacementPolicies import *

class HWPProbeEvent(object):
    def __init__(self, prefetcher, obj, *listOfNames):
        self.obj = obj
        self.prefetcher = prefetcher
        self.names = listOfNames

    def register(self):
        if self.obj:
            for name in self.names:
                self.prefetcher.getCCObject().addEventProbe(
                    self.obj.getCCObject(), name)

class BasePrefetcher(ClockedObject):
    type = 'BasePrefetcher'
    abstract = True
    cxx_class = 'gem5::prefetch::Base'
    cxx_header = "mem/cache/prefetch/base.hh"
    cxx_exports = [
        PyBindMethod("addEventProbe"),
        PyBindMethod("addTLB"),
        PyBindMethod("addHintDownStream"),
    ]
    sys = Param.System(Parent.any, "System this prefetcher belongs to")
    arch_db = Param.ArchDBer(Parent.any, "Arch DB")

    # Get the block size from the parent (system)
    block_size = Param.Int(Parent.cache_line_size, "Block size in bytes")

    on_miss = Param.Bool(False, "Only notify prefetcher on misses")
    on_read = Param.Bool(True, "Notify prefetcher on reads")
    on_write = Param.Bool(True, "Notify prefetcher on writes")
    on_data  = Param.Bool(True, "Notify prefetcher on data accesses")
    on_inst  = Param.Bool(True, "Notify prefetcher on instruction accesses")
    prefetch_train = Param.Bool(True, "Allow upstream PF req train low level Prefetcher")
    prefetch_on_access = Param.Bool(False,
        "Notify the hardware prefetcher on every access (not just misses)")
    prefetch_on_pf_hit = Param.Bool(False,
        "Notify the hardware prefetcher on hit on prefetched lines")
    use_virtual_addresses = Param.Bool(False,
        "Use virtual addresses for prefetching")
    page_bytes = Param.MemorySize('4KiB',
            "Size of pages for virtual addresses")

    is_sub_prefetcher = Param.Bool(False, "Is this a sub-prefetcher")

    training_buffer_size = Param.Unsigned(8,
        "Maximum number of training requests buffered per cycle")

    def __init__(self, **kwargs):
        super().__init__(**kwargs)
        self._events = []
        self._tlbs = []
        self._functional_tlb = False
        self._downstream_pf = []

    def addEvent(self, newObject):
        self._events.append(newObject)

    # Override the normal SimObject::regProbeListeners method and
    # register deferred event handlers.
    def regProbeListeners(self):
        print("Registering probe listeners for Prefetcher {}".format(self))
        for tlb in self._tlbs:
            print(f"{self} addTLB {tlb}")
            self.getCCObject().addTLB(tlb.getCCObject(), self._functional_tlb)

        assert len(self._downstream_pf) <= 1
        if len(self._downstream_pf):
            print(f"{self} addHintDownStream {self._downstream_pf[0]}")
            self.getCCObject().addHintDownStream(self._downstream_pf[0].getCCObject())

        for event in self._events:
            event.register()
        self.getCCObject().regProbeListeners()

    def listenFromProbe(self, simObj, *probeNames):
        if not isinstance(simObj, SimObject):
            raise TypeError("argument must be of SimObject type")
        if len(probeNames) <= 0:
            raise TypeError("probeNames must have at least one element")
        self.addEvent(HWPProbeEvent(self, simObj, *probeNames))

    def registerTLB(self, simObj, functional):
        if not isinstance(simObj, SimObject):
            raise TypeError("argument must be a SimObject type")
        self._tlbs.append(simObj)
        self._functional_tlb = functional

    def add_pf_downstream(self, other_prefetcher):
        if not isinstance(other_prefetcher, SimObject):
            raise TypeError("other_prefetcher must be a SimObject type")
        self._downstream_pf.append(other_prefetcher)


class PrefetcherForwarder(BasePrefetcher):
    type = 'PrefetcherForwarder'
    cxx_header = "mem/cache/prefetch/forwarder.hh"
    cxx_class = 'gem5::prefetch::PrefetcherForwarder'
    cxx_exports = [
        PyBindMethod("setRealPrefetcher")
    ]

    def __init__(self, **kwargs):
        super().__init__(**kwargs)
        self._real_pf = None

    def regProbeListeners(self):
        if self._real_pf is None:
            print(f"real_pf of PrefetcherForwarder is None")
        else:
            self.getCCObject().setRealPrefetcher(self._real_pf.getCCObject())
        super().regProbeListeners()

    def setRealPrefetcher(self, real_pf):
        self._real_pf = real_pf


class QueuedPrefetcher(BasePrefetcher):
    type = "QueuedPrefetcher"
    abstract = True
    cxx_class = 'gem5::prefetch::Queued'
    cxx_header = "mem/cache/prefetch/queued.hh"
    latency = Param.Int(1, "Latency for generated prefetches")
    queue_size = Param.Int(32, "Maximum number of queued prefetches")
    max_prefetch_requests_with_pending_translation = Param.Int(32,
        "Maximum number of queued prefetches that have a missing translation")
    queue_squash = Param.Bool(True, "Squash queued prefetch on demand access")
    queue_filter = Param.Bool(True, "Don't queue redundant prefetches")
    cache_snoop = Param.Bool(True, "Snoop cache to eliminate redundant request")

    tag_prefetch = Param.Bool(True, "Tag prefetch with PC of generating access")

    # The throttle_control_percentage controls how many of the candidate
    # addresses generated by the prefetcher will be finally turned into
    # prefetch requests
    # - If set to 100, all candidates can be discarded (one request
    #   will always be allowed to be generated)
    # - Setting it to 0 will disable the throttle control, so requests are
    #   created for all candidates
    # - If set to 60, 40% of candidates will generate a request, and the
    #   remaining 60% will be generated depending on the current accuracy
    throttle_control_percentage = Param.Percent(0, "Percentage of requests \
        that can be throttled depending on the accuracy of the prefetcher.")

    pf_control = Param.Bool(False,
        "Enable windowed prefetch admission control")
    pf_control_window = Param.Cycles(100000,
        "Cycles per prefetch control window")
    pf_control_admit_pct = Param.Percent(100,
        "Fallback prefetch admission percentage for prefetch control")
    pf_control_sweep = VectorParam.Unsigned([],
        "Optional list of admission percentages to sweep, each in [0, 100]")
    pf_control_source_admit_pcts = VectorParam.Int([],
        "Optional per-PrefetchSourceType admission percentages; -1 means use "
        "the global prefetch control action")
    pf_control_sweep_windows = Param.Unsigned(1,
        "Number of windows to hold each prefetch control action")
    pf_control_warmup_windows = Param.Unsigned(0,
        "Number of initial windows using the fallback admission percentage")
    pf_adaptive = Param.Bool(False,
        "Enable online PFBad-guided prefetch adaptive admission")
    pf_adaptive_min_pct = Param.Percent(5,
        "Minimum per-source admission percentage for adaptive mode")
    pf_adaptive_pct_quantum = Param.Percent(10,
        "Adaptive admission percentage quantization step")
    pf_adaptive_gradient_step = Param.Int(10,
        "Adaptive per-source gradient step in percentage points")
    pf_adaptive_pfbad_weight_numer = Param.Unsigned(3,
        "PFBad penalty weight numerator")
    pf_adaptive_pfbad_weight_denom = Param.Unsigned(2,
        "PFBad penalty weight denominator")
    pf_adaptive_dpf_min_samples = Param.Unsigned(1,
        "Minimum useful+bad samples before trusting adaptive gradient")
    pf_adaptive_dpf_deadband = Param.Int(0,
        "Deadband around zero useful-bad adaptive gradient score")
    pf_adaptive_improve_margin_bps = Param.Unsigned(0,
        "Required demand miss-rate improvement in basis points")
    pf_adaptive_history_fallback = Param.Bool(True,
        "Use historical best miss-rate samples as adaptive fallback")
    pf_adaptive_best_topk = Param.Unsigned(1,
        "Number of best FIFO samples averaged for adaptive fallback pct")
    pf_adaptive_table_entries = Param.Unsigned(32,
        "Adaptive FIFO experience table entries")
    pf_adaptive_pfbad_entries = Param.Unsigned(0,
        "Adaptive PFBad detection table entries")
    pf_adaptive_warmup_windows = Param.Unsigned(1,
        "Initial completed windows before adaptive threshold updates")
    pf_adaptive_max_source_step = Param.Percent(10,
        "Maximum per-source admission movement per adaptive update")

    max_pfahead_recv = Param.Int(1,"Maximum number of pfahead received")
    use_pf_buffer = Param.Bool(False, "use prefetch buffer to filter prefetches")
    max_pf_buffer_size = Param.Int(16, "size of prefetch buffer")


class LLDPrefetcher(QueuedPrefetcher):
    type = 'LLDPrefetcher'
    cxx_class = 'gem5::prefetch::LLDPrefetcher'
    cxx_header = "mem/cache/prefetch/lldp.hh"

    use_virtual_addresses = True
    on_read = True
    on_write = False
    on_data = True
    on_inst = False
    training_cpu = Param.BaseCPU(NULL, "L1 IQ dependenceTrain source; NULL learns L2 loads")
    training_queue_size = Param.Unsigned(64, "Dependency training FIFO entries")
    confidence_bits = Param.Unsigned(3, "Width of saturating LLDT confidence counters")
    initial_confidence = Param.Unsigned(1, "Initial consumer and immediate confidence")
    producer_initial_confidence = Param.Unsigned(2, "Initial producer confidence")
    producer_threshold = Param.Unsigned(2, "Producer hint confidence threshold")
    consumer_threshold = Param.Unsigned(3, "Consumer replay confidence threshold")
    immediate_threshold = Param.Unsigned(3, "Load immediate stability threshold")


class XSStridePrefetcher(QueuedPrefetcher):
    type = 'XSStridePrefetcher'
    cxx_class = 'gem5::prefetch::XSStridePrefetcher'
    cxx_header = "mem/cache/prefetch/xs_stride.hh"

    use_virtual_addresses = True
    prefetch_on_pf_hit = True
    on_read = True
    on_write = False
    on_data = True
    on_inst = False
    region_size = Param.Int(1024, "region size")

    use_xs_depth = Param.Bool(True,"use xs rtl stride depth")
    fuzzy_stride_matching = Param.Bool(False, "Match stride with fuzzy condition")
    short_stride_thres = Param.Unsigned(512, "Ignore short strides when there are long strides (Bytes)")
    stride_dyn_depth = Param.Bool(False, "Dynamic depth of stride table")
    stride_entries = Param.MemorySize("10", "Stride Entries")
    stride_unique_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.stride_entries,
            size=Parent.stride_entries),
        "Indexing policy of stride table"
    )
    stride_unique_replacement_policy = Param.BaseReplacementPolicy(
        TreePLRURP(num_leaves=Parent.stride_entries),
        "Replacement policy of stride table"
    )
    stride_redundant_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.stride_entries,
            size=Parent.stride_entries),
        "Indexing policy of stride table"
    )
    stride_redundant_replacement_policy = Param.BaseReplacementPolicy(
        TreePLRURP(num_leaves=Parent.stride_entries),
        "Replacement policy of stride table"
    )
    use_redundant_table = Param.Bool(False, "Use redundant stride table")
    fuzzy_stride_matching = Param.Bool(False, "Match stride with fuzzy condition")

    # stride black list
    enable_non_stride_filter= Param.Bool(False, "Prevent non-stride PCs to touch stride table")
    non_stride_entries = Param.MemorySize("256", "Non-Stride Entries")
    non_stride_assoc = Param.Int(4, "Associativity of the non-stride pc table")
    non_stride_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.non_stride_assoc,
            size=Parent.non_stride_entries),
        "Indexing policy of non-stride PC table"
    )
    non_stride_replacement_policy = Param.BaseReplacementPolicy(
        TreePLRURP(num_leaves=Parent.non_stride_assoc),
        "Replacement policy of non-stride pc table"
    )

class OptPrefetcher(QueuedPrefetcher):
    # Opt is short for Offset pattern table prefetcher, a variant of SMS' pattern history table
    type = 'OptPrefetcher'
    cxx_class = 'gem5::prefetch::OptPrefetcher'
    cxx_header = "mem/cache/prefetch/opt.hh"
    region_size_64 = Param.Int(4096, "region size")
    opt_pf_level = Param.Int(3, "Prefetch target level")

    act_64_entries = Param.MemorySize(
        "64",
        "num of active generation table entries"
    )
    act_64_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.act_64_entries,
            size=Parent.act_64_entries),
        "Indexing policy of active generation table"
    )
    act_64_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(),
        "Replacement policy of active generation table"
    )
    opt_entries = Param.MemorySize("64","num of offset history table entried")
    opt_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.opt_entries,
            size=Parent.opt_entries),
        "Indexing policy of offset history table"
    )
    opt_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(),
        "Replacement policy of opt table"
    )

class XsStreamPrefetcher(QueuedPrefetcher):
    type = "XsStreamPrefetcher"
    cxx_class = "gem5::prefetch::XsStreamPrefetcher"
    cxx_header = "mem/cache/prefetch/xs_stream.hh"
    region_size = Param.Int(1024, "region size")
    use_virtual_addresses = True
    prefetch_on_pf_hit = True
    on_read = True
    on_write = False
    on_data  = True
    on_inst  = False
    xs_stream_depth = Param.Int(64, "The depth of xs_stream_depth")
    xs_stream_l2_depth = Param.Unsigned(
        640,
        "L2 stream lookahead in cache blocks; zero derives from depth << 2"
    )
    enable_auto_depth = Param.Bool(False, "enable autp depth.")
    enable_l3_stream_pre = Param.Bool(False, "enable l3 stream pre.")
    strict_active = Param.Bool(
        True,
        "Require neighboring active regions to exceed the active threshold"
    )
    xs_stream_entries = Param.MemorySize(
        "16",
        "num of active generation table entries"
    )
    xs_stream_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.xs_stream_entries,
            size=Parent.xs_stream_entries),
        "Indexing policy of active generation table"
    )
    xs_stream_replacement_policy = Param.BaseReplacementPolicy(
         TreePLRURP(num_leaves = Parent.xs_stream_entries),
        "Replacement policy of active generation table"
    )



class BertiPrefetcher(QueuedPrefetcher):
    type = "BertiPrefetcher"
    cxx_class = "gem5::prefetch::BertiPrefetcher"
    cxx_header = "mem/cache/prefetch/berti.hh"

    use_virtual_addresses = True
    prefetch_on_pf_hit = True
    on_read = True
    on_write = False
    on_data  = True
    on_inst  = False

    addrlist_size = Param.Int(6, "The size of address list")

    deltalist_size = Param.Int(4, "The size of delta list")

    max_deltafound = Param.Int(4, "The maximum number of delta can be found")

    aggressive_pf = Param.Bool(False, "Issue pf reqs as many as possible.")
    history_table_entries = Param.MemorySize(
        "64", "Number of history table entries."
    )
    history_table_assoc = Param.Int(4, "Associativity of the history table.")
    history_table_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.history_table_assoc,
            size=Parent.history_table_entries
        ),
        "Indexing policy of history table."
    )
    history_table_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(),
        "Replacement policy of history table"
    )
    use_byte_addr = Param.Bool(True, "Use byte address")
    trigger_pht = Param.Bool(True, "Use Berti's prediction to trigger PHT")
    dump_top_deltas = Param.Bool(True, "Dump top deltas on exit")

class StridePrefetcherHashedSetAssociative(SetAssociative):
    type = 'StridePrefetcherHashedSetAssociative'
    cxx_class = 'gem5::prefetch::StridePrefetcherHashedSetAssociative'
    cxx_header = "mem/cache/prefetch/stride.hh"

class WorkerPrefetcher(QueuedPrefetcher):
    type = 'WorkerPrefetcher'
    cxx_class = 'gem5::prefetch::WorkerPrefetcher'
    cxx_header = "mem/cache/prefetch/worker.hh"

    on_inst = False
    on_data = True
    on_miss = False

    prefetch_on_access = True
    prefetch_on_pf_hit = True
    use_virtual_addresses = True

class StridePrefetcher(QueuedPrefetcher):
    type = 'StridePrefetcher'
    cxx_class = 'gem5::prefetch::Stride'
    cxx_header = "mem/cache/prefetch/stride.hh"

    # Do not consult stride prefetcher on instruction accesses
    on_inst = False
    on_data = True
    on_miss = True

    prefetch_on_pf_hit = True

    confidence_counter_bits = Param.Unsigned(3,
        "Number of bits of the confidence counter")
    initial_confidence = Param.Unsigned(4,
        "Starting confidence of new entries")
    confidence_threshold = Param.Percent(50,
        "Prefetch generation confidence threshold")

    use_requestor_id = Param.Bool(True, "Use requestor id based history")

    degree = Param.Int(4, "Number of prefetches to generate")

    table_assoc = Param.Int(4, "Associativity of the PC table")
    table_entries = Param.MemorySize("64", "Number of entries of the PC table")
    table_indexing_policy = Param.BaseIndexingPolicy(
        StridePrefetcherHashedSetAssociative(entry_size = 1,
        assoc = Parent.table_assoc, size = Parent.table_entries),
        "Indexing policy of the PC table")
    table_replacement_policy = Param.BaseReplacementPolicy(RandomRP(),
        "Replacement policy of the PC table")

class TaggedPrefetcher(QueuedPrefetcher):
    type = 'TaggedPrefetcher'
    cxx_class = 'gem5::prefetch::Tagged'
    cxx_header = "mem/cache/prefetch/tagged.hh"

    degree = Param.Int(2, "Number of prefetches to generate")

class IndirectMemoryPrefetcher(QueuedPrefetcher):
    type = 'IndirectMemoryPrefetcher'
    cxx_class = 'gem5::prefetch::IndirectMemory'
    cxx_header = "mem/cache/prefetch/indirect_memory.hh"
    pt_table_entries = Param.MemorySize("16",
        "Number of entries of the Prefetch Table")
    pt_table_assoc = Param.Unsigned(16, "Associativity of the Prefetch Table")
    pt_table_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(entry_size = 1, assoc = Parent.pt_table_assoc,
        size = Parent.pt_table_entries),
        "Indexing policy of the pattern table")
    pt_table_replacement_policy = Param.BaseReplacementPolicy(LRURP(),
        "Replacement policy of the pattern table")
    max_prefetch_distance = Param.Unsigned(16, "Maximum prefetch distance")
    num_indirect_counter_bits = Param.Unsigned(3,
        "Number of bits of the indirect counter")
    ipd_table_entries = Param.MemorySize("4",
        "Number of entries of the Indirect Pattern Detector")
    ipd_table_assoc = Param.Unsigned(4,
        "Associativity of the Indirect Pattern Detector")
    ipd_table_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(entry_size = 1, assoc = Parent.ipd_table_assoc,
        size = Parent.ipd_table_entries),
        "Indexing policy of the Indirect Pattern Detector")
    ipd_table_replacement_policy = Param.BaseReplacementPolicy(LRURP(),
        "Replacement policy of the Indirect Pattern Detector")
    shift_values = VectorParam.Int([2, 3, 4, -3], "Shift values to evaluate")
    addr_array_len = Param.Unsigned(4, "Number of misses tracked")
    prefetch_threshold = Param.Unsigned(2,
        "Counter threshold to start the indirect prefetching")
    stream_counter_threshold = Param.Unsigned(4,
        "Counter threshold to enable the stream prefetcher")
    streaming_distance = Param.Unsigned(4,
        "Number of prefetches to generate when using the stream prefetcher")

class SignaturePathPrefetcher(QueuedPrefetcher):
    type = 'SignaturePathPrefetcher'
    cxx_class = 'gem5::prefetch::SignaturePath'
    cxx_header = "mem/cache/prefetch/signature_path.hh"

    signature_shift = Param.UInt8(3,
        "Number of bits to shift when calculating a new signature");
    signature_bits = Param.UInt16(12,
        "Size of the signature, in bits");
    signature_table_entries = Param.MemorySize("1024",
        "Number of entries of the signature table")
    signature_table_assoc = Param.Unsigned(2,
        "Associativity of the signature table")
    signature_table_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(entry_size = 1, assoc = Parent.signature_table_assoc,
        size = Parent.signature_table_entries),
        "Indexing policy of the signature table")
    signature_table_replacement_policy = Param.BaseReplacementPolicy(LRURP(),
        "Replacement policy of the signature table")

    num_counter_bits = Param.UInt8(3,
        "Number of bits of the saturating counters")
    pattern_table_entries = Param.MemorySize("4096",
        "Number of entries of the pattern table")
    pattern_table_assoc = Param.Unsigned(1,
        "Associativity of the pattern table")
    strides_per_pattern_entry = Param.Unsigned(4,
        "Number of strides stored in each pattern entry")
    pattern_table_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(entry_size = 1, assoc = Parent.pattern_table_assoc,
        size = Parent.pattern_table_entries),
        "Indexing policy of the pattern table")
    pattern_table_replacement_policy = Param.BaseReplacementPolicy(LRURP(),
        "Replacement policy of the pattern table")

    prefetch_confidence_threshold = Param.Float(0.5,
        "Minimum confidence to issue prefetches")
    lookahead_confidence_threshold = Param.Float(0.75,
        "Minimum confidence to continue exploring lookahead entries")

class SignaturePathPrefetcherV2(SignaturePathPrefetcher):
    type = 'SignaturePathPrefetcherV2'
    cxx_class = 'gem5::prefetch::SignaturePathV2'
    cxx_header = "mem/cache/prefetch/signature_path_v2.hh"

    signature_table_entries = "256"
    signature_table_assoc = 1
    pattern_table_entries = "512"
    pattern_table_assoc = 1
    num_counter_bits = 4
    prefetch_confidence_threshold = 0.25
    lookahead_confidence_threshold = 0.25

    global_history_register_entries = Param.MemorySize("8",
        "Number of entries of global history register")
    global_history_register_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(entry_size = 1,
        assoc = Parent.global_history_register_entries,
        size = Parent.global_history_register_entries),
        "Indexing policy of the global history register")
    global_history_register_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(), "Replacement policy of the global history register")

class CDP(QueuedPrefetcher):
    type = 'CDP'
    cxx_class = 'gem5::prefetch::CDP'
    cxx_header = "mem/cache/prefetch/cdp.hh"
    use_virtual_addresses = True
    prefetch_on_access = False
    prefetch_on_pf_hit = True
    on_read = True
    on_write = False
    on_data  = True
    on_inst  = False
    enable_coordinate = Param.Bool(False, "enable coordinate throttling or not")
    use_byteorder = Param.Bool(True,"")
    vpn_sub_entries = Param.Unsigned(4,
        "Sub entry number of each of vpnEntry")
    vpn_assoc = Param.Unsigned(4,
        "Ways of vpnTable")
    vpn_entries = Param.MemorySize(
        "16",
        "num of entries in vpnTable"
    )
    vpn_reset_period = Param.Unsigned(128,
        "reset vpn table after how many accesses")
    vpn_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.vpn_assoc,
            size=Parent.vpn_entries),
        "Indexing policy of vpnTable"
    )
    vpn_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(),
        "Replacement policy of vpnTable"
    )
    filter_table_assoc = Param.Unsigned(256,
        "Ways of filterTable")
    filter_table_entries = Param.MemorySize(
        "256",
        "num of entries in filterTable"
    )
    filter_table_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.filter_table_assoc,
            size=Parent.filter_table_entries),
        "Indexing policy of filterTable"
    )
    filter_table_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(),
        "Replacement policy of filterTable"
    )
    filter_entry_region_blks = Param.Unsigned(64,
        "How many blks a region can track")
    filter_entry_granularity = Param.Unsigned(4096,
        "How many bytes a blk in a region can track")
    use_dynamic_degree = Param.Bool(
        True,
        "Enable accuracy-based CDP degree control"
    )
    accuracy_threshold = Param.Float(
        0.05,
        "Accuracy threshold for CDP degree extensions"
    )
    use_accuracy_dependent_alignment = Param.Bool(
        True,
        "Use the legacy accuracy-dependent pointer alignment"
    )
    cdp_use_sv48 = Param.Bool(
        False,
        "Use Sv48 virtual-address recognition for CDP"
    )
    throttle_aggressiveness = Param.Float(2.0,
        "A parameter to control the aggressiveness of throttling")

class CompositeWithWorkerPrefetcher(WorkerPrefetcher):
    type = 'CompositeWithWorkerPrefetcher'
    cxx_class = 'gem5::prefetch::CompositeWithWorkerPrefetcher'
    cxx_header = "mem/cache/prefetch/composite_with_worker.hh"
    use_virtual_addresses = True
    prefetch_on_access = False
    prefetch_on_pf_hit = True
    on_read = True
    on_write = False
    on_data  = True
    on_inst  = False

class AccessMapPatternMatching(ClockedObject):
    type = 'AccessMapPatternMatching'
    cxx_class = 'gem5::prefetch::AccessMapPatternMatching'
    cxx_header = "mem/cache/prefetch/access_map_pattern_matching.hh"

    block_size = Param.Unsigned(Parent.block_size,
        "Cacheline size used by the prefetcher using this object")

    limit_stride = Param.Unsigned(0,
        "Limit the strides checked up to -X/X, if 0, disable the limit")
    start_degree = Param.Unsigned(4,
        "Initial degree (Maximum number of prefetches generated")
    hot_zone_size = Param.MemorySize("2KiB", "Memory covered by a hot zone")
    access_map_table_entries = Param.MemorySize("256",
        "Number of entries in the access map table")
    access_map_table_assoc = Param.Unsigned(8,
        "Associativity of the access map table")
    access_map_table_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(entry_size = 1, assoc = Parent.access_map_table_assoc,
        size = Parent.access_map_table_entries),
        "Indexing policy of the access map table")
    access_map_table_replacement_policy = Param.BaseReplacementPolicy(LRURP(),
        "Replacement policy of the access map table")
    high_coverage_threshold = Param.Float(0.25,
        "A prefetch coverage factor bigger than this is considered high")
    low_coverage_threshold = Param.Float(0.125,
        "A prefetch coverage factor smaller than this is considered low")
    high_accuracy_threshold = Param.Float(0.5,
        "A prefetch accuracy factor bigger than this is considered high")
    low_accuracy_threshold = Param.Float(0.25,
        "A prefetch accuracy factor smaller than this is considered low")
    high_cache_hit_threshold = Param.Float(0.875,
        "A cache hit ratio bigger than this is considered high")
    low_cache_hit_threshold = Param.Float(0.75,
        "A cache hit ratio smaller than this is considered low")
    epoch_cycles = Param.Cycles(256000, "Cycles in an epoch period")
    offchip_memory_latency = Param.Latency("30ns",
        "Memory latency used to compute the required memory bandwidth")

class AMPMPrefetcher(QueuedPrefetcher):
    type = 'AMPMPrefetcher'
    cxx_class = 'gem5::prefetch::AMPM'
    cxx_header = "mem/cache/prefetch/access_map_pattern_matching.hh"
    ampm = Param.AccessMapPatternMatching( AccessMapPatternMatching(),
        "Access Map Pattern Matching object")

class DeltaCorrelatingPredictionTables(SimObject):
    type = 'DeltaCorrelatingPredictionTables'
    cxx_class = 'gem5::prefetch::DeltaCorrelatingPredictionTables'
    cxx_header = "mem/cache/prefetch/delta_correlating_prediction_tables.hh"
    deltas_per_entry = Param.Unsigned(20,
        "Number of deltas stored in each table entry")
    delta_bits = Param.Unsigned(12, "Bits per delta")
    delta_mask_bits = Param.Unsigned(8,
        "Lower bits to mask when comparing deltas")
    table_entries = Param.MemorySize("128",
        "Number of entries in the table")
    table_assoc = Param.Unsigned(128,
        "Associativity of the table")
    table_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(entry_size = 1, assoc = Parent.table_assoc,
        size = Parent.table_entries),
        "Indexing policy of the table")
    table_replacement_policy = Param.BaseReplacementPolicy(LRURP(),
        "Replacement policy of the table")

class DCPTPrefetcher(QueuedPrefetcher):
    type = 'DCPTPrefetcher'
    cxx_class = 'gem5::prefetch::DCPT'
    cxx_header = "mem/cache/prefetch/delta_correlating_prediction_tables.hh"
    dcpt = Param.DeltaCorrelatingPredictionTables(
        DeltaCorrelatingPredictionTables(),
        "Delta Correlating Prediction Tables object")

class IrregularStreamBufferPrefetcher(QueuedPrefetcher):
    type = "IrregularStreamBufferPrefetcher"
    cxx_class = 'gem5::prefetch::IrregularStreamBuffer'
    cxx_header = "mem/cache/prefetch/irregular_stream_buffer.hh"

    num_counter_bits = Param.Unsigned(2,
        "Number of bits of the confidence counter")
    chunk_size = Param.Unsigned(256,
        "Maximum number of addresses in a temporal stream")
    degree = Param.Unsigned(4, "Number of prefetches to generate")
    training_unit_assoc = Param.Unsigned(128,
        "Associativity of the training unit")
    training_unit_entries = Param.MemorySize("128",
        "Number of entries of the training unit")
    training_unit_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(entry_size = 1, assoc = Parent.training_unit_assoc,
        size = Parent.training_unit_entries),
        "Indexing policy of the training unit")
    training_unit_replacement_policy = Param.BaseReplacementPolicy(LRURP(),
        "Replacement policy of the training unit")

    prefetch_candidates_per_entry = Param.Unsigned(16,
        "Number of prefetch candidates stored in a SP-AMC entry")
    address_map_cache_assoc = Param.Unsigned(128,
        "Associativity of the PS/SP AMCs")
    address_map_cache_entries = Param.MemorySize("128",
        "Number of entries of the PS/SP AMCs")
    ps_address_map_cache_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(entry_size = 1,
        assoc = Parent.address_map_cache_assoc,
        size = Parent.address_map_cache_entries),
        "Indexing policy of the Physical-to-Structural Address Map Cache")
    ps_address_map_cache_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(),
        "Replacement policy of the Physical-to-Structural Address Map Cache")
    sp_address_map_cache_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(entry_size = 1,
        assoc = Parent.address_map_cache_assoc,
        size = Parent.address_map_cache_entries),
        "Indexing policy of the Structural-to-Physical Address Mao Cache")
    sp_address_map_cache_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(),
        "Replacement policy of the Structural-to-Physical Address Map Cache")

class SlimAccessMapPatternMatching(AccessMapPatternMatching):
    start_degree = 2
    limit_stride = 4

class SlimDeltaCorrelatingPredictionTables(DeltaCorrelatingPredictionTables):
    table_entries = "256"
    table_assoc = 256
    deltas_per_entry = 9

class SlimAMPMPrefetcher(QueuedPrefetcher):
    type = 'SlimAMPMPrefetcher'
    cxx_class = 'gem5::prefetch::SlimAMPM'
    cxx_header = "mem/cache/prefetch/slim_ampm.hh"

    ampm = Param.AccessMapPatternMatching(SlimAccessMapPatternMatching(),
        "Access Map Pattern Matching object")
    dcpt = Param.DeltaCorrelatingPredictionTables(
        SlimDeltaCorrelatingPredictionTables(),
        "Delta Correlating Prediction Tables object")

class BOPPrefetcher(QueuedPrefetcher):
    type = "BOPPrefetcher"
    cxx_class = 'gem5::prefetch::BOP'
    cxx_header = "mem/cache/prefetch/bop.hh"

    use_virtual_addresses = False
    prefetch_on_pf_hit = True
    on_read = True
    on_write = False
    on_data  = True
    on_inst  = False

    score_max = Param.Unsigned(20, "Max. score to update the best offset")
    round_max = Param.Unsigned(50, "Max. round to update the best offset")
    bad_score = Param.Unsigned(12, "Score at which the HWP is disabled")
    rr_size = Param.Unsigned(256, "Number of entries of each RR bank")
    tag_bits = Param.Unsigned(24, "Bits used to store the tag")
    negative_offsets_enable = Param.Bool(False,
                "Initialize the offsets list also with negative values \
                (i.e. the table will have half of the entries with positive \
                offsets and the other half with negative ones)")
    delay_queue_enable = Param.Bool(True, "Enable the delay queue")
    delay_queue_size = Param.Unsigned(64,
                "Number of entries in the delay queue")
    delay_queue_cycles = Param.Cycles(150,
                "Cycles to delay a write in the left RR table from the delay queue")

    autoLearning = Param.Bool(False," auto learn offset")

    offsets = VectorParam.Int([72, 75, 80, 81, 90, 96, 100, 108, 120, 125, 128, 135, 144,
                              150, 160, 162, 180, 192, 200, 216, 225, 240, 243, 250, 256], "Predefined offsets")

    crossPage = Param.Bool(True, "Cross page prefetching")
    enable_adaptoffset = Param.Bool(True, "enable adapt offset")
    victimOffsetsListSize = Param.Int(10, "The size of victimOffsetsList")
    restoreCycle = Param.Int(250000, "Cycles which Restore one offset from victimOffsetsList")
    enable_student_cover = Param.Bool(False, "Enable teacher-student coverage learner")
    student_teacher_top_n = Param.Unsigned(1, "Number of teacher winners injected into the student pool")
    student_pool_size = Param.Unsigned(4, "Maximum number of offsets retained by the student pool")
    student_conf_alpha = Param.Float(0.0, "Rolling confidence smoothing factor for student offsets")
    student_cov_threshold = Param.Float(0.0, "Coverage ratio threshold required for student takeover")
    student_large_offset_priority_enable = Param.Bool(
        False,
        "Enable stream-like large-offset priority mode for Student BOP")
    student_large_offset_priority_coeff = Param.Float(
        0.99,
        "Coefficient used by the stream-like large-offset priority detector")
    student_filter_entries = Param.Unsigned(1024, "Entries in the student direct-mapped coverage filter")
    student_hash_mode = Param.String(
        "bop_rr",
        "Student coverage mode: bop_rr/pairs_low9/lowbits/splitmix "
        "for DM filter, oracle/exact for collision-free phase-local coverage")
    student_hash_count = Param.Unsigned(1, "Number of hashes used by the student direct-mapped filter")
    student_hash_addr_bits = Param.Unsigned(
        64,
        "Address width used by the student coverage hash")
    issue_gate_enable = Param.Bool(
        False,
        "Gate BOP requests using phase-level teacher confidence")
    issue_conf_threshold = Param.Unsigned(
        14,
        "Issue gate confidence threshold")
    student_delay_queue_enable = Param.Bool(
        False,
        "Enable delayed coverage update for the student filter")
    student_delay_queue_size = Param.Unsigned(
        16,
        "Maximum number of pending delayed student predictions")
    student_delay_queue_cycles = Param.Cycles(
        300,
        "Cycles before a student predicted address becomes visible in the student filter")


class CompoundBOPPrefetcher(QueuedPrefetcher):
    type = "CompoundBOPPrefetcher"
    cxx_class = "gem5::prefetch::CompoundBOP"
    cxx_header = "mem/cache/prefetch/compound_bop.hh"

    use_virtual_addresses = True
    prefetch_on_pf_hit = True
    on_read = True
    on_write = False
    on_data = True
    on_inst = False

    vbop_offsets = VectorParam.Int([
        -117, -147, -91, 117, 147, 91,
        -256, -250, -243, -240, -225, -216, -200,
        -192, -180, -162, -160, -150, -144, -135, -128,
        -125, -120, -108, -100, -96, -90, -81, -80,
        -75, -72, -64, -60, -54, -50, -48, -45,
        -40, -36, 32, 36, 40, 45, 48,
        50, 54, 60, 64, 72, 75, 80, 81,
        90, 96, 100, 108, 120, 125, 128, 135,
        144, 150, 160, 162, 180, 192, 200, 216,
        225, 240, 243, 250,
    ], "VBOP family offsets; entries before the minimum form the Teacher "
       "priority prefix")
    pbop_offsets = VectorParam.Int([
        x for magnitude in
        [1, 2, 3, 4, 5, 6, 8, 9, 10, 12, 15, 16, 18, 20, 24, 25, 27, 30]
        for x in (magnitude, -magnitude)
    ] + [-32], "PBOP family offsets merged into the sorted Teacher body")

    delivery_model = Param.Bool(
        False, "Model delivery Compound BOP ports, queues and phase fences")
    delivery_pool_votes = Param.Unsigned(
        0, "Minimum votes for one in-pool nomination per phase, 0 disables")
    delivery_pool_domain = Param.Unsigned(
        0, "Nominee scoring domain: 0 by distance, 1 V, 2 P")
    delivery_pool_scale = Param.Unsigned(
        1, "Multiplier for the winning delta, or 0 to double only near deltas")
    delivery_borrow_port = Param.Bool(
        False, "Let Global use the free physical input after logical gating")
    delivery_third_entries = Param.Unsigned(
        0, "Low-priority FIFO for a third offset alongside the main pair, "
        "zero keeps the two-offset replacement policy")
    delivery_global_marginal = Param.Bool(
        False, "Score Global only on credit not shared with the Extra mirror")
    delivery_third_parallel = Param.Bool(
        False, "Allow a second L2 prefetch queue input for the third FIFO")
    delivery_third_bypass_pct = Param.Unsigned(
        0, "Use the fixed Extra port instead of the third FIFO when Global "
        "wins by this percentage of the trial window, zero disables bypass")
    delivery_third_keep_extra_pct = Param.Int(
        -1, "Keep Global on the second lane and send Extra on the third if "
        "its unique credit reaches this percentage, -1 keeps Extra second")
    delivery_global_feedback = Param.Unsigned(
        0, "Global voting targets: 0 miss, 1 also BOP hits, 2 all trained hits")
    delivery_hold_pct = Param.Unsigned(
        0, "Give a strong winner one retest ahead of a different nominee")
    delivery_global_fallback = Param.Bool(
        False, "Allow a verified Global when fixed Student falls back to Teacher")
    delivery_second_chance = Param.Bool(
        True, "Give a strong overlapping VBOP winner a second chance")
    delivery_repeat_hits = Param.Bool(
        False, "Also train on repeated ever-prefetched gem5 hits")
    teacher_tests_per_access = Param.Unsigned(
        2, "Number of ordered Teacher offset tests per demand access")
    teacher_score_max = Param.Unsigned(20, "Teacher score phase threshold")
    teacher_round_max = Param.Unsigned(50, "Teacher round phase threshold")
    teacher_fallback_bad_score = Param.Unsigned(
        2, "Strict score threshold for cold-start global-best fallback")
    teacher_vbop_bad_score = Param.Unsigned(
        2, "Strict qualification threshold for the VBOP family winner")
    teacher_pbop_bad_score = Param.Unsigned(
        0, "Strict qualification threshold for the PBOP family winner")

    rr_size = Param.Unsigned(256, "Entries in each shared RR bank")
    tag_bits = Param.Unsigned(12, "RR tag width")
    delay_queue_size = Param.Unsigned(16, "Shared RR delay queue entries")
    delay_queue_cycles = Param.Cycles(300, "Shared RR insertion delay")
    cross_page = Param.Bool(True, "Allow cross-page Compound BOP predictions")

    student_vbop_slots = Param.Unsigned(4, "VBOP Student partition entries")
    student_pbop_slots = Param.Unsigned(4, "PBOP Student partition entries")
    student_timed_pbop_overlap = Param.Bool(
        False, "Count only delayed PBOP marks against a VBOP runner-up")
    student_broadcast_vbop = Param.Bool(
        False, "Feed VBOP from the RR source FIFO instead of queuing targets")
    student_marginal_extra = Param.Bool(
        False, "Choose the opposite-family runner-up by incremental coverage")
    student_global_mode = Param.Unsigned(
        0, "Two dedicated out-of-list slots: 0 off, 1 shadow, 2 extra, 3 both")
    student_global_route = Param.Unsigned(
        0, "Fast Extra: 0 off, 1 source PC, 2 PC spare only, 3 unrestricted, "
           "4 global spare only")
    student_global_verify = Param.Unsigned(
        0, "Validate a global Extra for one window: 0 off, 1 misses, "
           "2 alternate with the fixed Extra on misses and first BOP hits, "
           "3 strict RR, 4 delayed filter vs native Extra outside Primary, "
           "5 delay both sides outside Primary, 6 filter with strict RR sampling, "
           "7 write both filter columns from the existing RR delay output")
    student_global_residual_vote = Param.Bool(
        False, "Skip misses marked by the current Student Primary when voting")
    student_global_confirm_primary = Param.Bool(
        False, "Confirm Primary miss marks in the delayed 16-line source FIFO")
    student_global_primary_policy = Param.Unsigned(
        0, "RR-fed verification overlap: 0 native, 1 delayed Primary mirror, "
           "2 ignore Primary on misses, 3 ignore on all samples, "
           "4 reuse delayed fixed PBOP columns")
    student_global_retest = Param.Bool(
        False, "Recheck a verified winner if discovery has no next candidate")
    student_global_renew_pct = Param.Unsigned(
        0, "Additional minimum gain percent for a rechecked winner only")
    student_global_replace_pct = Param.Unsigned(
        0, "Extra gain threshold to displace a non-duplicate fixed runner-up")
    student_global_guard_extra = Param.Bool(
        False, "Displace only an Extra present throughout the winning trial")
    student_global_pair_reset = Param.Unsigned(
        0, "On Student phase end reset 0 only the Extra mirror, 1 both "
           "verification columns, 2 both only if the selected Extra changes, "
           "3 also restart scores and revoke replacement on an Extra change, "
           "4 reset Extra every phase and trial only on an Extra change, "
           "5 restart both columns and scores on change but keep issuing")
    student_global_choice = Param.Unsigned(
        0, "Choose between verified Global and a live Extra: 0 global, "
           "1 protect Extra by PC, 2 by source region, 3 on misses, "
           "4 require positive PC evidence, 5 prefer the target absent from RR")
    student_global_recent_entries = Param.Unsigned(
        0, "Recent training-line tags to avoid revisiting a Global target "
           "(0 disables, power of two from 32 to 256)")
    student_global_choice_skip = Param.Unsigned(
        0, "Diagnostic only: train but suppress live Extra vetoes during "
           "the first N training events for matched warmup")
    student_global_choice_span = Param.Unsigned(
        0, "Diagnostic only: apply vetoes for N training events after skip "
           "(zero leaves the end unbounded)")
    student_global_majority_min = Param.Unsigned(
        0, "Minimum uncancelled PC count for a spare trial (0 disables)")
    student_global_window = Param.Unsigned(
        512, "Training accesses per fast Extra election")
    student_global_source_depth = Param.Unsigned(
        1, "Delayed source rank, 0 uses the previous training access")
    student_global_region_bits = Param.Unsigned(
        0, "Select a delayed source by line region (6..10 low bits, 0 off). "
           "For verified depth > 1 use the region only for near deltas")
    student_global_early = Param.Bool(
        False, "Allow a routed candidate while the fixed Student is cold")
    student_global_cold_only = Param.Bool(
        False, "Stop routing once the fixed Student has a valid selection")
    student_global_wait_teacher = Param.Bool(
        False, "Protect the first complete Teacher phase from early issue")
    student_global_credit = Param.Unsigned(
        0, "Routed predictions per vote per window (0 unlimited, 8-bit budget)")
    student_global_source_min = Param.Unsigned(
        0, "Minimum triggering PC support in the last window (0 off, 1..255)")
    student_global_drop_limit = Param.Unsigned(
        0, "Suppress next window at this many RR queue drops (0 off, 1..255)")
    student_global_dense_votes = Param.Unsigned(
        0, "Allow a less frequent source at 1 vote per 8 accesses "
           "and at least this many votes (0 off)")
    student_global_weak_guard = Param.Unsigned(
        0, "Minimum-vote guard: 0 off, 1 require magnitude under 64 lines, "
           "2 also require a saturated source count")
    student_global_control_offsets = VectorParam.Int(
        [], "Experimental control: pin near/far deltas after routed admission")
    student_global_residual_tap = Param.Unsigned(
        0, "Delayed RR insertion rank for residual Extra scoring (0 off, 1..128)")
    student_global_tap_only = Param.Bool(
        False, "Confirm against four fixed 16-bit history taps without RR reads")
    student_global_protect_pct = Param.Unsigned(
        100, "Keep a fixed Extra above this marginal coverage in residual mode")
    student_global_near_hold = Param.Unsigned(
        1, "Sampled training accesses per near anchor (1..31 lines)")
    student_global_far_hold = Param.Unsigned(
        1, "Sampled training accesses per far anchor (32..1024 lines)")
    student_global_min_votes = Param.Unsigned(
        8, "Minimum peak votes to enter the next Student phase")
    student_global_miss_only = Param.Bool(
        False, "Only training misses may vote, all samples advance anchors")
    student_global_rr_anchor = Param.Bool(
        False, "Vote against the last actual delayed RR insertion")
    student_global_min_confirm = Param.Unsigned(
        0, "Minimum miss matches to the latest delayed RR line during scoring")
    student_global_min_gain_pct = Param.Unsigned(
        0, "Minimum union coverage gain in percentage points over the old pair")
    student_global_delay_entries = Param.Unsigned(
        16, "Independent delayed global predictions, 0 shares the VBOP queue")
    student_conf_alpha = Param.Float(
        0.0, "Student entry confidence smoothing factor")
    student_filter_entries = Param.Unsigned(
        2048, "Entries in the shared Student coverage filter")
    student_hash_addr_bits = Param.Unsigned(
        50, "Address width used by the pairs_low9 Student hash")
    student_vbop_delay_queue_size = Param.Unsigned(
        64, "Pending delayed VBOP Student predictions")
    student_vbop_delay_cycles = Param.Cycles(
        300, "Delay before a VBOP Student prediction becomes visible")
    student_primary_coverage_threshold_pct = Param.Unsigned(
        0, "Minimum primary coverage as a percentage of phase accesses")
    student_extra_marginal_threshold_pct = Param.Unsigned(
        2, "Minimum extra marginal coverage as a percentage of phase accesses")

    issue_confidence_threshold = Param.Unsigned(
        14, "Family issue confidence values below this threshold may issue")
    issue_confidence_max = Param.Unsigned(15, "Maximum family issue confidence")
    issue_confidence_pass_decrement = Param.Unsigned(
        1, "Family issue confidence decrement after qualification")
    issue_confidence_fail_increment = Param.Unsigned(
        2, "Family issue confidence increment after rejection")

    primary_fifo_entries = Param.Unsigned(8, "Primary output FIFO entries")
    extra_fifo_entries = Param.Unsigned(8, "Extra output FIFO entries")
    primary_arbiter_slots = Param.Unsigned(3, "Primary slots per arbitration period")
    extra_arbiter_slots = Param.Unsigned(1, "Extra slots per arbitration period")
    recent_filter_entries = Param.Unsigned(
        128, "Shared recent-address filter entries before both output FIFOs")

class XSPhysicalSmallBOP(BOPPrefetcher):
    score_max = 31
    round_max = 50
    bad_score = 1
    rr_size = 256
    tag_bits = 12
    negative_offsets_enable = False
    delay_queue_enable = True
    delay_queue_size = 16
    delay_queue_cycles = 300
    crossPage = False
    enable_student_cover = True
    student_teacher_top_n = 1
    student_pool_size = 8
    student_conf_alpha = 0.0
    student_cov_threshold = 0.05
    student_large_offset_priority_enable = False
    student_filter_entries = 2048
    student_hash_mode = "bop_rr"
    student_hash_count = 1
    student_hash_addr_bits = 48
    issue_gate_enable = True
    issue_conf_threshold = 14
    student_delay_queue_enable = False
    student_delay_queue_size = 16
    student_delay_queue_cycles = 300

    offsets = [x for i in [
        1, 2, 3, 4, 5, 6, 8, 9, 10, 12, 15, 16, 18, 20, 24, 25, 27, 30
    ] for x in (i, -i)] + [-32]

class XSVirtualLargeBOP(BOPPrefetcher):
    score_max = 31
    round_max = 50
    bad_score = 2
    rr_size = 256
    tag_bits = 12
    negative_offsets_enable = False
    delay_queue_enable = True
    delay_queue_size = 16
    delay_queue_cycles = 300
    enable_student_cover = True
    student_teacher_top_n = 1
    student_pool_size = 4
    student_conf_alpha = 0.0
    student_cov_threshold = 0.0
    student_large_offset_priority_enable = False
    student_filter_entries = 4096
    student_hash_mode = "pairs_low9"
    student_hash_count = 1
    student_hash_addr_bits = 50
    issue_gate_enable = True
    issue_conf_threshold = 14
    student_delay_queue_enable = True
    student_delay_queue_size = 64
    student_delay_queue_cycles = 300

    offsets = [
          -117, -147, -91, 117, 147, 91,
          -256, -250, -243, -240, -225, -216, -200,
          -192, -180, -162, -160, -150, -144, -135, -128,
          -125, -120, -108, -100, -96, -90, -81, -80,
          -75, -72, -64, -60, -54, -50, -48, -45,
          -40, -36, 32, 36, 40, 45, 48,
          50, 54, 60, 64, 72, 75, 80, 81,
          90, 96, 100, 108, 120, 125, 128, 135,
          144, 150, 160, 162, 180, 192, 200, 216,
          225, 240, 243, 250
    ]

class SmallBOPPrefetcher(BOPPrefetcher):
    score_max = 31
    round_max = 30
    bad_score = 8
    rr_size = 256
    tag_bits = 24
    negative_offsets_enable = True
    delay_queue_enable = False

    offsets = [1, 2, 3, 4, 5, 6, 8, 9, 10, 12, 15, 16, 18, 20,
               24, 25, 27, 30, 32, 36, 40, 45, 48, 50, 54, 60, 64]

class LearnedBOPPrefetcher(BOPPrefetcher):
    score_max = 31
    round_max = 30
    bad_score = 8
    rr_size = 256
    tag_bits = 24
    negative_offsets_enable = True
    delay_queue_enable = True
    delay_queue_size = 16
    delay_queue_cycles = 30

    autoLearning = True
    offsets = [64]

class FallenBOPPrefetcher(BOPPrefetcher):
    score_max = 31
    round_max = 30
    bad_score = 8
    rr_size = 256
    tag_bits = 24
    negative_offsets_enable = False
    delay_queue_enable = True
    delay_queue_size = 16
    delay_queue_cycles = 30

    autoLearning = False
    offsets = [24]

class SBOOEPrefetcher(QueuedPrefetcher):
    type = 'SBOOEPrefetcher'
    cxx_class = 'gem5::prefetch::SBOOE'
    cxx_header = "mem/cache/prefetch/sbooe.hh"
    latency_buffer_size = Param.Int(32, "Entries in the latency buffer")
    sequential_prefetchers = Param.Int(9, "Number of sequential prefetchers")
    sandbox_entries = Param.Int(1024, "Size of the address buffer")
    score_threshold_pct = Param.Percent(25, "Min. threshold to issue a \
        prefetch. The value is the percentage of sandbox entries to use")

class STeMSPrefetcher(QueuedPrefetcher):
    type = "STeMSPrefetcher"
    cxx_class = 'gem5::prefetch::STeMS'
    cxx_header = "mem/cache/prefetch/spatio_temporal_memory_streaming.hh"

    spatial_region_size = Param.MemorySize("2KiB",
        "Memory covered by a hot zone")
    active_generation_table_entries = Param.MemorySize("64",
        "Number of entries in the active generation table")
    active_generation_table_assoc = Param.Unsigned(64,
        "Associativity of the active generation table")
    active_generation_table_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(entry_size = 1,
            assoc = Parent.active_generation_table_assoc,
            size = Parent.active_generation_table_entries),
        "Indexing policy of the active generation table")
    active_generation_table_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(), "Replacement policy of the active generation table")

    pattern_sequence_table_entries = Param.MemorySize("16384",
        "Number of entries in the pattern sequence table")
    pattern_sequence_table_assoc = Param.Unsigned(16384,
        "Associativity of the pattern sequence table")
    pattern_sequence_table_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(entry_size = 1,
            assoc = Parent.pattern_sequence_table_assoc,
            size = Parent.pattern_sequence_table_entries),
        "Indexing policy of the pattern sequence table")
    pattern_sequence_table_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(), "Replacement policy of the pattern sequence table")

    region_miss_order_buffer_entries = Param.Unsigned(131072,
        "Number of entries of the Region Miss Order Buffer")
    add_duplicate_entries_to_rmob = Param.Bool(True,
        "Add duplicate entries to RMOB")
    reconstruction_entries = Param.Unsigned(256,
        "Number of reconstruction entries")

class HWPProbeEventRetiredInsts(HWPProbeEvent):
    def register(self):
        if self.obj:
            for name in self.names:
                self.prefetcher.getCCObject().addEventProbeRetiredInsts(
                    self.obj.getCCObject(), name)

class PIFPrefetcher(QueuedPrefetcher):
    type = 'PIFPrefetcher'
    cxx_class = 'gem5::prefetch::PIF'
    cxx_header = "mem/cache/prefetch/pif.hh"
    cxx_exports = [
        PyBindMethod("addEventProbeRetiredInsts"),
    ]

    prec_spatial_region_bits = Param.Unsigned(2,
        "Number of preceding addresses in the spatial region")
    succ_spatial_region_bits = Param.Unsigned(8,
        "Number of subsequent addresses in the spatial region")
    compactor_entries = Param.Unsigned(2, "Entries in the temp. compactor")
    stream_address_buffer_entries = Param.Unsigned(7, "Entries in the SAB")
    history_buffer_size = Param.Unsigned(16, "Entries in the history buffer")

    index_entries = Param.MemorySize("64",
        "Number of entries in the index")
    index_assoc = Param.Unsigned(64,
        "Associativity of the index")
    index_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(entry_size = 1, assoc = Parent.index_assoc,
        size = Parent.index_entries),
        "Indexing policy of the index")
    index_replacement_policy = Param.BaseReplacementPolicy(LRURP(),
        "Replacement policy of the index")

    def listenFromProbeRetiredInstructions(self, simObj):
        if not isinstance(simObj, SimObject):
            raise TypeError("argument must be of SimObject type")
        self.addEvent(HWPProbeEventRetiredInsts(self, simObj,"RetiredInstsPC"))


class IPCPrefetcher(QueuedPrefetcher):
    type = 'IPCPrefetcher'
    cxx_class = 'gem5::prefetch::IPCP'
    cxx_header = 'mem/cache/prefetch/ipcp.hh'

    use_rrf = Param.Bool(True,"")
    degree = Param.Int(4, "Number of prefetches to generate")
    ipt_size = Param.Int(64, "Size of IP Table")
    cspt_size = Param.Int(256, "Szie of CSP Table")


class CMCPrefetcher(QueuedPrefetcher):
    type = "CMCPrefetcher"
    cxx_class = "gem5::prefetch::CMCPrefetcher"
    cxx_header = "mem/cache/prefetch/cmc.hh"

    use_virtual_addresses = True
    prefetch_on_pf_hit = True
    on_read = True
    on_write = False
    on_data  = True
    on_inst  = False

    storage_entries = Param.MemorySize(
        "16384",
        "Number of CMC storage entries"
    )
    storage_assoc = Param.Int(16, "Associativity of the CMC storage table")
    storage_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.storage_assoc,
            size=Parent.storage_entries),
        "Indexing policy of active generation table"
    )
    # constituency_size = Param.Unsigned(32, "constituency_size")
    # team_size = Param.Unsigned(16, "Associativity of the CMC storage table")
    # storage_replacement_policy = Param.BaseReplacementPolicy(
    #     DRRIPRP(constituency_size = Parent.constituency_size,
    #       team_size = Parent.team_size),
    #     "Replacement policy of active generation table"
    # )
    storage_replacement_policy = Param.BaseReplacementPolicy(
        BRRIPRP(),
        "Replacement policy of active generation table"
    )

    degree = Param.Int(4, "prefetch degree")
    enablePrefetchDB = Param.Bool(
        False,
        "Enable prefetch database"
    )


class DespacitoStreamPrefetcher(QueuedPrefetcher):
    type = "DespacitoStreamPrefetcher"
    cxx_class = "gem5::prefetch::DespacitoStreamPrefetcher"
    cxx_header = "mem/cache/prefetch/despacito_stream.hh"

    use_virtual_addresses = False
    prefetch_on_pf_hit = False
    on_read = True
    on_write = False
    on_data  = True
    on_inst  = False

    sample_rate = Param.Int(256, "Sample rate")
    min_distance = Param.Int(4, "Minimum distance")
    max_distance = Param.Int(8192, "Maximum distance")

    sampler_entries = Param.MemorySize(
        "32",
        "num of pattern history table entries"
    )
    sampler_assoc = Param.Int(4, "Associativity of the pattern history table")
    sampler_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.sampler_assoc,
            size=Parent.sampler_entries),
        "Indexing policy of pattern history table"
    )
    sampler_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(),
        "Replacement policy of pattern history table"
    )

    patterns_entries = Param.MemorySize(
        "64",
        "num of pattern history table entries"
    )
    patterns_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.patterns_entries,
            size=Parent.patterns_entries),
        "Indexing policy of pattern history table"
    )
    patterns_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(),
        "Replacement policy of pattern history table"
    )


class XSCompositePrefetcher(QueuedPrefetcher):
    type = "XSCompositePrefetcher"
    cxx_class = 'gem5::prefetch::XSCompositePrefetcher'
    cxx_header = 'mem/cache/prefetch/sms.hh'

    use_virtual_addresses = True
    prefetch_on_pf_hit = True
    on_read = True
    on_write = False
    on_data  = True
    on_inst  = False

    queue_size = 128
    max_prefetch_requests_with_pending_translation = 128
    region_size = Param.Int(1024, "region size")

    # TrainFilter configuration
    enable_train_filter = Param.Bool(True, "Enable TrainFilter for ROB-order training")
    training_buffer_size = 8

    # filter table (full-assoc)
    filter_entries = Param.MemorySize("16", "num of filter table entries")
    filter_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.filter_entries,
            size=Parent.filter_entries),
        "Indexing policy of filter table"
    )
    filter_replacement_policy = Param.BaseReplacementPolicy(
        FIFORP(),
        "Replacement policy of filter table"
    )
    # active generation table (full-assoc)
    act_entries = Param.MemorySize(
        "32",
        "num of active generation table entries"
    )
    act_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.act_entries,
            size=Parent.act_entries),
        "Indexing policy of active generation table"
    )
    act_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(),
        "Replacement policy of active generation table"
    )
    re_act_entries = Param.MemorySize(
        "32",
        "num of recently active generation table entries"
    )
    re_act_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.re_act_entries,
            size=Parent.re_act_entries),
        "Indexing policy of recently active generation table"
    )
    sms_filter_entries = Param.MemorySize(
        "16",
        "num of pattern history table entries"
    )
    sms_filter_assoc = Param.Int(16, "Associativity of the pattern history table")
    sms_filter_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.sms_filter_assoc,
            size=Parent.sms_filter_entries),
        "Indexing policy of filter table"
    )
    sms_filter_replacement_policy = Param.BaseReplacementPolicy(
        TreePLRURP(num_leaves=Parent.sms_filter_entries),
        "Replacement policy of filter table"
    )

    stridestream_L1_filter_entries = Param.MemorySize(
        "16",
        "num of pattern history table entries"
    )
    stridestream_L1_filter_assoc = Param.Int(16, "Associativity of the pattern history table")
    stridestream_L1_filter_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.stridestream_L1_filter_assoc,
            size=Parent.stridestream_L1_filter_entries),
        "Indexing policy of filter table"
    )
    stridestream_L1_filter_replacement_policy = Param.BaseReplacementPolicy(
        TreePLRURP(num_leaves=Parent.stridestream_L1_filter_entries),
        "Replacement policy of filter table"
    )
    
    stridestream_L2L3_filter_entries = Param.MemorySize(
        "16",
        "num of pattern history table entries"
    )
    stridestream_L2L3_filter_assoc = Param.Int(16, "Associativity of the pattern history table")
    stridestream_L2L3_filter_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.stridestream_L2L3_filter_assoc,
            size=Parent.stridestream_L2L3_filter_entries),
        "Indexing policy of filter table"
    )
    stridestream_L2L3_filter_replacement_policy = Param.BaseReplacementPolicy(
        TreePLRURP(num_leaves=Parent.stridestream_L2L3_filter_entries),
        "Replacement policy of filter table"
    )
    vaddr_hash_width = Param.Int(5, "Width of virtual address hash")
    re_act_replacement_policy = Param.BaseReplacementPolicy(
        FIFORP(),
        "Replacement policy of recently active generation table"
    )
    stream_pf_ahead = Param.Bool(True, "Prefetch stream region ahead of current region")
    # stride table (full-assoc)
    stride_dyn_depth = Param.Bool(True, "Dynamic depth of stride table")
    stride_entries = Param.MemorySize("32", "Stride Entries")
    stride_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.stride_entries,
            size=Parent.stride_entries),
        "Indexing policy of stride table"
    )
    stride_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(),
        "Replacement policy of stride table"
    )
    fuzzy_stride_matching = Param.Bool(False, "Match stride with fuzzy condition")

    # stride black list
    enable_non_stride_filter= Param.Bool(False, "Prevent non-stride PCs to touch stride table")
    non_stride_entries = Param.MemorySize("256", "Non-Stride Entries")
    non_stride_assoc = Param.Int(4, "Associativity of the non-stride pc table")
    non_stride_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.non_stride_assoc,
            size=Parent.non_stride_entries),
        "Indexing policy of non-stride PC table"
    )
    non_stride_replacement_policy = Param.BaseReplacementPolicy(
        TreePLRURP(num_leaves=Parent.non_stride_assoc),
        "Replacement policy of non-stride pc table"
    )

    # pht table (set-assoc)
    pht_entries = Param.MemorySize(
        "64",
        "num of pattern history table entries"
    )
    pht_assoc = Param.Int(4, "Associativity of the pattern history table")
    pht_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.pht_assoc,
            size=Parent.pht_entries),
        "Indexing policy of pattern history table"
    )
    pht_replacement_policy = Param.BaseReplacementPolicy(
        # TreePLRURP(num_leaves=Parent.pht_entries),
        LRURP(),
        "Replacement policy of pattern history table"
    )
    pht_pf_ahead = Param.Bool(True, "Prefetch pattern region ahead with stride")
    pht_pf_level = Param.Int(2, "Prefetch target level")
    # pf gen table (full-assoc)
    # not implemented now, because queued prefetcher already had a filter
    pf_gen_entries = Param.MemorySize("16", "num of pf_gen entries")
    pf_gen_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1,
            assoc=Parent.pf_gen_entries,
            size=Parent.pf_gen_entries),
        "Indexing policy of pf_gen"
    )
    pf_gen_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(),
        "Replacement policy of pf_gen"
    )
    bop_large = Param.BasePrefetcher(
        BOPPrefetcher(is_sub_prefetcher=True, bad_score=10),
        "Large BOP used in composite prefetcher "
    )
    bop_small = Param.BasePrefetcher(
        SmallBOPPrefetcher(is_sub_prefetcher=True,
                           delay_queue_enable=True,
                           bad_score=5),
        "Small BOP used in composite prefetcher "
    )
    bop_learned = Param.BasePrefetcher(LearnedBOPPrefetcher(is_sub_prefetcher=True),
                                       "Learned BOP used in composite prefetcher ")
    bop_pf_level = Param.Int(2, "L1 BOP prefetch target level")
    spp = Param.BasePrefetcher(SignaturePathPrefetcher(is_sub_prefetcher=True),
                               "SPP used in composite prefetcher")
    ipcp = Param.IPCPrefetcher(IPCPrefetcher(use_rrf = False, is_sub_prefetcher=True), "")
    cmc = Param.CMCPrefetcher(CMCPrefetcher(is_sub_prefetcher=True), "")
    berti = Param.BertiPrefetcher(BertiPrefetcher(is_sub_prefetcher=True), "")
    sstride = Param.XSStridePrefetcher(XSStridePrefetcher(is_sub_prefetcher=True), "")
    opt = Param.OptPrefetcher(OptPrefetcher(is_sub_prefetcher=True), "")
    xsstream = Param.XsStreamPrefetcher(XsStreamPrefetcher(is_sub_prefetcher=True), "")

    short_stride_thres = Param.Unsigned(512, "Ignore short strides when there are long strides (Bytes)")
    pht_early_update = Param.Bool(True, "Enable update pht earlier")
    neighbor_pht_update = Param.Bool(True, "Enable use nearby act entry to update pht")

    enable_activepage = Param.Bool(False,"Enable activepage stream prefetcher")
    enable_xsstream = Param.Bool(False,"Enable xs_stream component")
    enable_sstride = Param.Bool(False,"Enable sms stride component")
    enable_pht = Param.Bool(False,"Enable sms pht prefetcher")
    enable_bop = Param.Bool(False, "Enable BOP")
    enable_temporal = Param.Bool(False, "Enable temporal component")
    enable_berti = Param.Bool(False,"Enable berti component")
    enable_cplx = Param.Bool(False, "Enable CPLX component")
    enable_spp = Param.Bool(False, "Enable SPP component")
    enable_opt = Param.Bool(False,"Enable opt component")
    lldp = Param.LLDPrefetcher(LLDPrefetcher(is_sub_prefetcher=True),
                               "LLDP component")
    enable_lldp = Param.Bool(False, "Enable LLDP component")

class MultiPrefetcher(BasePrefetcher):
    type = 'MultiPrefetcher'
    cxx_class = 'gem5::prefetch::Multi'
    cxx_header = 'mem/cache/prefetch/multi.hh'

    use_virtual_addresses = True
    prefetch_on_pf_hit = True
    on_read = True
    on_write = False
    on_data  = True
    on_inst  = False

    prefetchers = VectorParam.BasePrefetcher(
        [XSCompositePrefetcher(), BOPPrefetcher()],
        "Array of prefetchers")

class L2CompositeWithWorkerPrefetcher(CompositeWithWorkerPrefetcher):
    type = 'L2CompositeWithWorkerPrefetcher'
    cxx_class = 'gem5::prefetch::L2CompositeWithWorkerPrefetcher'
    cxx_header = "mem/cache/prefetch/l2_composite_with_worker.hh"

    cdp = Param.CDP(CDP(is_sub_prefetcher=True), "")
    cmc = Param.CMCPrefetcher(CMCPrefetcher(is_sub_prefetcher=True), "")
    bop_large = Param.BOPPrefetcher(BOPPrefetcher(is_sub_prefetcher=True),
                                     "Large BOP used in composite prefetcher ")
    bop_small = Param.BOPPrefetcher(SmallBOPPrefetcher(is_sub_prefetcher=True),
                                     "Small BOP used in composite prefetcher ")
    compound_bop = Param.CompoundBOPPrefetcher(
        CompoundBOPPrefetcher(is_sub_prefetcher=True),
        "Single merged Teacher and partitioned Student Compound BOP")
    use_compound_bop = Param.Bool(
        False, "Use Compound BOP instead of the legacy large/small BOP pair")
    despacito_stream = Param.DespacitoStreamPrefetcher(DespacitoStreamPrefetcher(is_sub_prefetcher=True),
                                                       "DespacitoStream used in composite prefetcher")
    enable_bop = Param.Bool(False, "Enable BOP")
    enable_cdp = Param.Bool(False, "Enable CDP")
    enable_cmc = Param.Bool(False, "Enable CMC")
    enable_despacito_stream = Param.Bool(False, "Enable despacito stream")
    lldp = Param.LLDPrefetcher(LLDPrefetcher(is_sub_prefetcher=True),
                               "LLDP component")
    enable_lldp = Param.Bool(False, "Enable LLDP component")
    offload_low_accuracy = Param.Bool(
        False,
        "Offload low-accuracy upstream pfahead sources to L3 when CDP dominates L2"
    )

class L3CompositeWithWorkerPrefetcher(CompositeWithWorkerPrefetcher):
    type = 'L3CompositeWithWorkerPrefetcher'
    cxx_class = 'gem5::prefetch::L3CompositeWithWorkerPrefetcher'
    cxx_header = "mem/cache/prefetch/l3_composite_with_worker.hh"

    bop = Param.BasePrefetcher(FallenBOPPrefetcher(is_sub_prefetcher=True), "")
