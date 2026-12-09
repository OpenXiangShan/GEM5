import sys

from m5.objects import *
from m5.objects.ValuePredictor import *
from m5.util import addToPath

addToPath('../')
addToPath('../../')

from ruby import Ruby
from common.LSQBankConflict import set_lsq_bank_conflict_cache_params

from common.FSConfig import *
from common.SysPaths import *
from common.Benchmarks import *
from common import PrefetcherConfig, Simulation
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


def setKmhV3IdealParams(args, system):
    """Apply the ideal KMH V3 CPU, predictor, and cache configuration."""
    for cpu in system.cpu:

        # fetch
        #cpu.mmu.itb.enable_l1_direct_compression = args.enable_l1_direct_compression
        #cpu.mmu.dtb.enable_l1_direct_compression = args.enable_l1_direct_compression
        setPtwLevelLimitParams(args, cpu.mmu.itb)
        setPtwLevelLimitParams(args, cpu.mmu.dtb)
        cpu.fetchWidth = 32
        cpu.iewToFetchDelay = 2 # for resolved update, should train branch after squash
        cpu.commitToFetchDelay = 4  # maybe we need to change iewToFetchDelay to 4, but now we use commit update bpu
        cpu.fetchQueueSize = 64
        cpu.enableTwoFetch = not args.smt
        cpu.idealTwoFetch = not args.smt

        # decode
        cpu.fetchToDecodeDelay = 3
        cpu.decodeWidth = 8
        cpu.enable_loadFusion = False
        cpu.enableConstantFolding = False
        cpu.enableDecodeFusionCompaction = True

        # rename
        cpu.renameWidth = 8
        cpu.numPhysIntRegs = 224
        cpu.numPhysFloatRegs = 256
        cpu.EnablePHASTMDP = True

        # dispatch
        cpu.enableDispatchStage = False
        cpu.numDQEntries = [8, 8, 8]
        cpu.dispWidth = [8, 8, 8]

        # scheduler
        if args.enable_spmt:
            cpu.scheduler = KMHV3SpMTScheduler()
        else:
            cpu.scheduler = KMHV3Scheduler()
        cpu.scheduler.enableFpDivSqrtPipelining = True

        # rob
        cpu.commitWidth = 8
        cpu.squashWidth = 8
        cpu.phyregReleaseWidth = 8
        configure_kmhv3_rob(cpu, args)
        cpu.numRABEntries = 352
        cpu.smtBorrowDonorReserveEntries = args.smt_rob_donor_entry
        cpu.smtBorrowBaseReserveEntries = args.smt_rob_base_entry
        cpu.smtBorrowDonorHoldCycles = args.smt_rob_donor_hold_cycles
        cpu.robWalkPolicy = 'NaiveCpt' # ideal core recovers via RAT checkpoints

        # lsu
        cpu.StoreWbStage = 4
        cpu.EnableLdMissReplay = True
        cpu.EnablePipeNukeCheck = True
        cpu.BankConflictCheck = True
        cpu.sbufferBankWriteAccurately = True
        cpu.DcacheSetDivNum = 2
        cpu.smtLQBorrowDonorReserveEntries = args.smt_lq_donor_entry
        cpu.smtLQBorrowBaseReserveEntries = args.smt_lq_base_entry
        cpu.smtSQBorrowDonorReserveEntries = args.smt_sq_donor_entry
        cpu.smtSQBorrowBaseReserveEntries = args.smt_sq_base_entry
        cpu.smtLQBorrowDonorHoldCycles = args.smt_lq_donor_hold_cycles
        cpu.smtSQBorrowDonorHoldCycles = args.smt_sq_donor_hold_cycles
        cpu.lsqBorrowDonorSkipRenameGate = not args.lsq_borrow_donor_enable_rename_gate

        # value predictor
        cpu.valuePred = CompositeValuePredictor(
                            predictors=[
                                IdealConstantLVP(),
                                # ExampleValuePredictor(),
                                EStride()
                                # EgDiff(),
                            ],
                            arb=CVPConfidenceArb(counterBits=6)
                        )

        # lsq
        cpu.LQEntries = args.lq_total_entry
        cpu.SQEntries = args.sq_total_entry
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
            # TAGE table sizes and numWays tunning
            cpu.branchPred.tage.tableSizes = [2048, 2048, 8192, 8192, 8192, 8192, 8192, 2048]
            cpu.branchPred.tage.numWays = [2, 2, 4, 2, 2, 2, 2, 2]
            cpu.branchPred.microtage.trainingStage = "Resolve"
            cpu.branchPred.microtage.usingS3Pred = False
            # Enable ideal 2-taken on ideal KMHv3 config (disable PairTAGE)
            cpu.branchPred.pairtage.enabled = False
            cpu.branchPred.pairtage.enableTwoTaken = False
            if not args.smt:
                cpu.branchPred.idealPredictionsPerCycle = 2

        # l1 cache per core
        if args.caches:
            cpu.icache.size = '64kB'
            cpu.icache.icache_data_bank_bytes = 8
            cpu.icache.tag_load_read_ports = 100
            cpu.dcache.size = '64kB'
            cpu.dcache.tag_load_read_ports = 100
            cpu.dcache.mshrs = 16
            cpu.dcache.simulate_dcache_refill = True
            if (cpu.dcache.prefetcher != NULL and
                    hasattr(cpu.dcache.prefetcher,
                            'enable_sms_dynamic_prefetch_level')):
                cpu.dcache.prefetcher.enable_sms_dynamic_prefetch_level = True
            set_lsq_bank_conflict_cache_params(cpu, system)

    # l2 caches
    if args.l2cache:
        for i in range(args.num_cpus):
            if args.classic_l2:
                system.l2_caches[i].wpu = NULL
                system.l2_caches[i].slice_num = 0 # 4 -> 0, no slice
                l2_prefetcher = system.l2_caches[i].prefetcher
            else:
                l2_wrapper = system.l2_wrappers[i]
                l2_wrapper.data_sram_banks = 2
                l2_wrapper.dir_sram_banks = 2
                l2_wrapper.pipe_dir_write_stage = 3
                l2_wrapper.dir_read_bypass = False
                for j in range(args.l2_slices):
                    l2_wrapper.slices[j].inner_cache.wpu = NULL
                    # Configure XSDRRIP replacement policy (DRRIP mode)
                    # Each slice: 2MB/4 = 512KB, 8-way, 64B line → 1024 sets
                    l2_wrapper.slices[j].inner_cache.replacement_policy = XSDRRIPRP(mode=2, num_sets=1024)
                l2_prefetcher = l2_wrapper.prefetcher
            if l2_prefetcher != NULL:
                PrefetcherConfig.configure_l2_teacher_student_bop(
                    l2_prefetcher)
                if hasattr(l2_prefetcher, 'offload_low_accuracy'):
                    l2_prefetcher.offload_low_accuracy = True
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
        system.l3.num_slices = 4

if __name__ == '__m5_main__':
    FutureClass = None

    args = xiangshan_system_init()

    assert not args.external_memory_system

    # Set default bp_type based on ideal_kmhv3 flag
    # If user didn't specify bp_type, set default based on ideal_kmhv3
    args.bp_type = 'DecoupledBPUWithBTB'
    args.l2_size = '2MB'
    args.l3_size = '32MB'
    args.l2_wrapper_prefetch_train = True
    args.l1d_enable_lldp = True
    args.l2_enable_lldp = True
    # Match the memories with the CPUs, based on the options for the test system
    TestMemClass = Simulation.setMemClass(args)

    test_sys = build_xiangshan_system(args)
    # Set ideal parameters here with the highest priority, over command-line arguments
    setKmhV3IdealParams(args, test_sys)

    root = Root(full_system=True, system=test_sys)
    if maybe_handle_solver_runtime(root, args):
        sys.exit(0)

    Simulation.run_vanilla(args, root, test_sys, FutureClass)
