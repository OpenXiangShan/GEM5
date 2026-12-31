import argparse
import json
import os
import sys

import m5
from m5.defines import buildEnv
from m5.objects import *
from m5.util import addToPath
from m5.util.fdthelper import *

addToPath('../')
addToPath('../../')

from ruby import Ruby
from common.LSQBankConflict import set_lsq_bank_conflict_cache_params

from common.FSConfig import *
from common.SysPaths import *
from common.Benchmarks import *
from common import Simulation
from common.Caches import *
from common.xiangshan import *
from util.solver.runtime.integration import maybe_handle_solver_runtime


def setPtwLevelLimitParams(args, tlb):
    tlb.walker.enable_ptw_level_limit = args.enable_ptw_level_limit
    tlb.walker.ptw_level0_limit = args.ptw_level0_limit
    tlb.walker.ptw_level1_limit = args.ptw_level1_limit
    tlb.walker.ptw_level2_limit = args.ptw_level2_limit
    tlb.walker.ptw_level3_limit = args.ptw_level3_limit
    tlb.walker.ptw_miss_queue_size = args.ptw_miss_queue_size


def _oracle_pc_windows(path, checkpoint, per_slice=False):
    if os.path.isdir(path):
        # Normal GCPT layout: <workload>/<point>/<image>.zstd.
        workload = os.path.basename(os.path.dirname(os.path.dirname(checkpoint)))
        if per_slice:
            workload += "_" + os.path.basename(os.path.dirname(checkpoint))
        path = os.path.join(path, workload + ".json")
    with open(path) as stream:
        windows = json.load(stream)
    if not isinstance(windows, dict) or any(type(v) is not int for v in windows.values()):
        m5.util.fatal("Expected a JSON object mapping PC addresses to integer windows")
    return [int(pc, 0) for pc in windows], list(windows.values())


def setKmhV3Params(args, system, *, scheduler_cls=KMHV3Scheduler):
    for cpu in system.cpu:

        # fetch (idealfetch not care)
        cpu.mmu.itb.enable_l1_direct_compression = args.enable_l1_direct_compression
        cpu.mmu.dtb.enable_l1_direct_compression = args.enable_l1_direct_compression
        if cpu.mmu.stb != NULL:
            cpu.mmu.stb.enable_l1_direct_compression = args.enable_l1_direct_compression
        if cpu.mmu.ptb != NULL:
            cpu.mmu.ptb.enable_l1_direct_compression = args.enable_l1_direct_compression
        setPtwLevelLimitParams(args, cpu.mmu.itb)
        setPtwLevelLimitParams(args, cpu.mmu.dtb)
        cpu.fetchWidth = 32
        cpu.iewToFetchDelay = 4 # for resolved update, should train branch after squash
        cpu.commitToFetchDelay = 4
        cpu.fetchQueueSize = 64
        predecode_enabled = not getattr(args, "enable_trace_mode", False)
        cpu.enablePredecode = predecode_enabled

        # decode
        cpu.fetchToDecodeDelay = 3
        cpu.decodeWidth = 8
        cpu.enable_loadFusion = False
        cpu.enableConstantFolding = False
        cpu.enableDecodeFusionCompaction = False

        # rename
        cpu.renameWidth = 8
        cpu.numPhysIntRegs = 224
        cpu.numPhysFloatRegs = 256
        cpu.enable_storeSet_train = True
        cpu.EnablePHASTMDP = False

        # dispatch
        cpu.enableDispatchStage = False
        cpu.numDQEntries = [8, 8, 8]
        cpu.dispWidth = [8, 8, 8]

        # scheduler
        if args.enable_spmt:
            cpu.scheduler = KMHV3SpMTScheduler()
        else:
            cpu.scheduler = scheduler_cls()

        cpu.scheduler.disableAllRegArb()
        for iq in cpu.scheduler.IQs:
            iq.deferNewEnqueueSelection = not args.smt
        cpu.scheduler.enableMainRdpOpt = False
        cpu.scheduler.intRegfileBanks = 1
        if args.enable_spmt:
            # intiq0
            cpu.scheduler.IQs[0].oports[0].rp = [IntRD(0, 0), IntRD(2, 0)]
            cpu.scheduler.IQs[0].oports[1].rp = [IntRD(0, 1), IntRD(2, 1)]

            # intiq1
            cpu.scheduler.IQs[1].oports[0].rp = [IntRD(1, 0), IntRD(3, 0)]
            cpu.scheduler.IQs[1].oports[1].rp = [IntRD(1, 1), IntRD(3, 1)]

            # intiq2
            cpu.scheduler.IQs[2].oports[0].rp = [IntRD(4, 0), IntRD(6, 0)]
            cpu.scheduler.IQs[2].oports[1].rp = [IntRD(4, 1), IntRD(6, 1)]
            
            # intiq3
            cpu.scheduler.IQs[3].oports[0].rp = [IntRD(5, 0), IntRD(7, 0)]
            cpu.scheduler.IQs[3].oports[1].rp = [IntRD(5, 1), IntRD(7, 1)]
        else:
            # intiq0
            cpu.scheduler.IQs[0].oports[0].rp = [IntRD(0, 0), IntRD(1, 0)]
            cpu.scheduler.IQs[0].oports[1].rp = [IntRD(0, 1), IntRD(1, 1)]

            # intiq1
            cpu.scheduler.IQs[1].oports[0].rp = [IntRD(2, 0), IntRD(3, 0)]
            cpu.scheduler.IQs[1].oports[1].rp = [IntRD(2, 1), IntRD(3, 1)]

            # intiq2
            cpu.scheduler.IQs[2].oports[0].rp = [IntRD(4, 0), IntRD(5, 0)]
            cpu.scheduler.IQs[2].oports[1].rp = [IntRD(4, 1), IntRD(5, 1)]

        # rob
        cpu.commitWidth = 8
        cpu.squashWidth = 8
        cpu.phyregReleaseWidth = 8
        configure_kmhv3_rob(cpu, args)
        cpu.numRABEntries = 352
        cpu.robWalkPolicy = args.rob_walk_policy

        threshold = getattr(args, "lvp_context_threshold", 0)
        period = getattr(args, "lvp_period_threshold", 0)
        entries = getattr(args, "lvp_period_entries", 64)
        max_lag = getattr(args, "lvp_period_max", 32)
        penalty = getattr(args, "lvp_period_penalty", 0)
        if penalty and (not period or not 1 <= penalty <= 32767 or
                        args.lvp_period_perfect or args.oracle_lvp or args.oracle_lvp_sample):
            m5.util.fatal("Period penalty requires real Periodic and cost 1..32767")
        if period and (not args.enable_value_prediction or threshold or
                       not 1 <= period <= 65535 or not 2 <= max_lag <= 128 or
                       not 1 <= entries <= 65536):
            m5.util.fatal("Periodic requires Constant alone, threshold 1..65535, "
                          "maximum lag 2..128 and entries 1..65536")
        if threshold and (not args.enable_value_prediction or not 1 <= threshold <= 512):
            m5.util.fatal("Context requires --enable-value-prediction and threshold 1..512")
        classes = getattr(args, "oracle_lvp_classes", None)
        if classes is not None and (not getattr(args, "oracle_lvp", False)
                                    or not classes.strip()):
            m5.util.fatal("--oracle-lvp-classes requires --oracle-lvp and a nonempty list")
        pc_windows = getattr(args, "oracle_lvp_pc_windows", None)
        stride = classes == "constant_stride"
        if pc_windows and not (
            (classes == "selective_constant" and args.oracle_lvp_window_size == 512)
            or (stride and args.oracle_lvp_window_size == 0)
        ):
            m5.util.fatal("PC maps require selective_constant W512 or constant_stride W0")
        deferred = getattr(args, "oracle_lvp_pc_after_warmup", False)
        if deferred and (stride or not pc_windows or not args.warmup_insts_no_switch
                         or args.warmup_insts_no_switch < 0):
            m5.util.fatal("Deferred PC windows need a PC map and positive warmup length")
        periodic = classes in ("period_pattern", "period_perfect", "period_change")
        matches = getattr(args, "oracle_lvp_period_matches", 32)
        if periodic and (matches < 1 or not 2 <= args.oracle_lvp_window_size <= 128):
            m5.util.fatal("Period Oracle needs positive matches and maximum lag 2..128")
        if periodic or stride or classes in ("perfect_stride", "perfect_context", "context_change"):
            deferred = bool(args.warmup_insts_no_switch and args.warmup_insts_no_switch > 0)
        shadow = getattr(args, "lvp_period_shadow", False)
        perfect = getattr(args, "lvp_period_perfect", False)
        path_threshold = getattr(args, "lvp_path_threshold", 0)
        associative = getattr(args, "lvp_path_associative", False)
        if associative and not path_threshold:
            m5.util.fatal("Associative load paths require a positive path threshold")
        if path_threshold and (not period or not 1 <= path_threshold <= 65535 or
                               shadow or perfect or args.oracle_lvp or args.oracle_lvp_sample):
            m5.util.fatal("Load path prediction requires finite Periodic alone")
        if shadow or perfect:
            if ((shadow and perfect) or (perfect and not period) or
                    not args.enable_value_prediction or threshold or penalty):
                m5.util.fatal("Choose one shadow mode with Constant or finite Periodic")
            if (args.num_cpus != 1 or args.smt or args.enable_spmt or
                    args.enable_h_gcpt or not args.enable_difftest or args.oracle_lvp or
                    args.oracle_lvp_sample):
                m5.util.fatal("Shadow execution requires single-hart DiffTest")
            cpu.valuePred = OracleLVP(passThrough=shadow, periodSource=IdealConstantLVP(
                periodThreshold=period, periodEntries=entries, periodMax=max_lag))
        elif getattr(args, "oracle_lvp_sample", False):
            if (args.num_cpus != 1 or args.smt or args.enable_spmt or
                    args.enable_h_gcpt or args.oracle_lvp_window_size < 4):
                m5.util.fatal("LVP sampling requires one normal hart and window >= 4")
            cpu.valuePred = OracleLVP(
                sample=True, windowSize=args.oracle_lvp_window_size,
                patternThreshold=args.oracle_lvp_threshold,
            )
        elif getattr(args, "oracle_lvp", False):
            if (args.num_cpus != 1 or args.smt or args.enable_spmt or
                    args.enable_h_gcpt or not args.enable_difftest):
                m5.util.fatal("--oracle-lvp requires normal single-hart NEMU DiffTest")
            pcs, windows = [], []
            if pc_windows:
                pcs, windows = _oracle_pc_windows(
                    pc_windows, args.generic_rv_cpt, per_slice=stride
                )
            cpu.valuePred = OracleLVP(
                classes=classes or "", periodMatches=matches, windowSize=args.oracle_lvp_window_size,
                windowPCs=pcs, pcWindows=windows,
                pcWindowWarmup=args.warmup_insts_no_switch if deferred else 0,
                patternThreshold=args.oracle_lvp_threshold,
            )
        elif args.enable_value_prediction:
            cpu.valuePred = CompositeValuePredictor(
                predictors=[IdealConstantLVP(
                    contextThreshold=threshold, periodThreshold=period,
                    periodPenalty=penalty, pathThreshold=path_threshold,
                    pathAssociative=associative,
                    periodEntries=entries, periodMax=max_lag,
                )],
                arb=CVPConfidenceArb(counterBits=6),
            )

        # lsu
        cpu.StoreWbStage = 4
        cpu.EnableLdMissReplay = True
        cpu.EnablePipeNukeCheck = True
        cpu.BankConflictCheck = True
        cpu.sbufferBankWriteAccurately = True
        cpu.vectorMemCompletionDelay = 3

        # lsq
        cpu.LQEntries = 120
        cpu.SQEntries = 64
        cpu.StoreQueueMultiple = 2
        cpu.RARQEntries = 96
        cpu.RAWQEntries = 56
        cpu.LoadCompletionWidth = 8
        cpu.StoreCompletionWidth = 4
        cpu.RARDequeuePerCycle = 4
        cpu.RAWDequeuePerCycle = 4
        cpu.SbufferEntries = 16
        if args.enable_spmt:
            cpu.SbufferEvictThreshold = 3
        else:
            cpu.SbufferEvictThreshold = 8
        cpu.store_prefetch_train = False

        # branch predictor
        if args.bp_type == 'DecoupledBPUWithBTB':
            cpu.branchPred.ftq_size = 64
            cpu.branchPred.fsq_size = 64

            cpu.branchPred.enable_h2p_table = True

            if args.btb_tage_upper_bound:
                cpu.branchPred.tage = BTBTAGEUpperBound(
                    usePathHashHistory=True)

            cpu.branchPred.mbtb.trainingStage = "Resolve"
            cpu.branchPred.tage.trainingStage = "Resolve"
            cpu.branchPred.ittage.trainingStage = "Resolve"

            cpu.branchPred.ubtb.enabled = True
            cpu.branchPred.abtb.enabled = True
            cpu.branchPred.microtage.enabled = True
            cpu.branchPred.microtage.trainingStage = "Resolve"
            cpu.branchPred.microtage.usingS3Pred = False
            cpu.branchPred.mbtb.enabled = True
            cpu.branchPred.tage.enabled = True
            cpu.branchPred.ittage.enabled = True
            cpu.branchPred.mgsc.enabled = True
            cpu.branchPred.ras.enabled = True

            if getattr(args, 'standalone_sc', False):
                cpu.branchPred.microtage.enabled = False
                cpu.branchPred.tage.enabled = False

                cpu.branchPred.mgsc.forceUseSC = True
                cpu.branchPred.mgsc.allowMissingTageInfo = True

        # l1 cache per core
        if args.caches:
            cpu.icache.size = '64kB'
            cpu.icache.icache_data_bank_bytes = 8
            cpu.dcache.size = '64kB'
            cpu.dcache.tag_load_read_ports = 100
            cpu.dcache.mshrs = 16
            # Let the cache distinguish read hits from blocked read misses.
            cpu.EnableLdHitUnderCacheBlock = True
            cpu.dcache.hit_under_block = True
            cpu.dcache.do_fast_writeline = True
            cpu.dcache.simulate_dcache_refill = True
            cpu.dcache.prefetch_can_offload = False
            set_lsq_bank_conflict_cache_params(cpu, system)
            prefetcher = cpu.dcache.prefetcher
            if isinstance(prefetcher, XSCompositePrefetcher):
                stream = prefetcher.xsstream
                if args.l3cache:
                    stream.enable_l3_stream_pre = True
                    stream.xs_stream_l3_depth = 960

    # l2 caches
    if args.l2cache:
        for i in range(args.num_cpus):
            if args.classic_l2:
                system.l2_caches[i].slice_num = 4
                system.l2_caches[i].wpu = NULL
                system.l2_caches[i].do_fast_writeline = True
                system.l2_caches[i].prefetch_can_offload = False
                # Configure XSDRRIP replacement policy (DRRIP mode)
                # L2: 2MB, 8-way, 64B line → 4096 sets
                system.l2_caches[i].replacement_policy = XSDRRIPRP(mode=2, num_sets=4096)
            else:
                l2_wrapper = system.l2_wrappers[i]
                l2_wrapper.data_sram_banks = 2
                l2_wrapper.dir_sram_banks = 2
                l2_wrapper.pipe_dir_write_stage = 3
                l2_wrapper.dir_read_bypass = False
                for j in range(args.l2_slices):
                    l2_wrapper.slices[j].inner_cache.wpu = NULL
                    l2_wrapper.slices[j].inner_cache.do_fast_writeline = True
                    l2_wrapper.slices[j].inner_cache.prefetch_can_offload = False
                    # Configure XSDRRIP replacement policy (DRRIP mode)
                    # Each slice: 2MB/4 = 512KB, 8-way, 64B line → 1024 sets
                    l2_wrapper.slices[j].inner_cache.replacement_policy = XSDRRIPRP(mode=2, num_sets=1024)
            system.tol2bus_list[i].forward_latency = 0
            system.tol2bus_list[i].response_latency = 1
            system.tol2bus_list[i].hint_wakeup_ahead_cycles = 1

            # Enable dual-port for DCache → L2 communication
            # ReqLayer[0]: ICache+DCache+ITB+DTB → L2, allow 2 requests per cycle
            # RespLayer[1]: L2 → DCache, allow 2 responses per cycle
            system.tol2bus_list[i].layer_bandwidth_configs = [
                LayerBandwidthConfig(direction="req", port_index=0, max_per_cycle=2),
                LayerBandwidthConfig(direction="resp", port_index=1, max_per_cycle=2),
            ]

    # l3 cache
    if args.l3cache:
        system.l3.mshrs = 64
        system.l3.do_fast_writeline = True
        system.l3.prefetch_can_offload = False
        system.l3.num_slices = 4


def main(set_params=setKmhV3Params):
    FutureClass = None

    args = xiangshan_system_init()

    assert not args.external_memory_system

    # Set default bp_type based on ideal_kmhv3 flag
    # If user didn't specify bp_type, set default based on ideal_kmhv3
    args.bp_type = 'DecoupledBPUWithBTB'
    args.l2_size = '2MB'
    args.l3_size = '32MB'
    args.kmh_align = True   # align prefetcher in RTL, spec06 decrease 1 score
    args.l2_wrapper_prefetch_train = True
    args.cdp_use_dynamic_degree = False
    args.cdp_accuracy_threshold = 0.05
    args.cdp_use_accuracy_dependent_alignment = False
    args.cdp_use_sv48 = True

    # Match the memories with the CPUs, based on the options for the test system
    TestMemClass = Simulation.setMemClass(args)

    test_sys = build_xiangshan_system(args)
    if args.raw_cpt and args.generic_rv_cpt and os.path.basename(args.generic_rv_cpt) == "linux.bin":
        configure_xiangshan_linux_workload(test_sys, args)
    set_params(args, test_sys)

    root = Root(full_system=True, system=test_sys)
    if maybe_handle_solver_runtime(root, args):
        sys.exit(0)

    Simulation.run_vanilla(args, root, test_sys, FutureClass)
    # Keep the configured system accessible in the gem5 -i console.
    return args, root, test_sys


if __name__ == '__m5_main__':
    args, root, test_sys = main()
