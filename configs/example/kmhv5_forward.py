"""Explore a 10-wide KMHv5 forward frontend on the ideal KMHv3 backend."""

import os
import sys

from m5.objects import *
from m5.util import addToPath

addToPath('../')
addToPath('../../')

from common import Simulation
from common.FUScheduler import KMHV5ForwardScheduler
from common.xiangshan import (
    build_xiangshan_system,
    configure_xiangshan_linux_workload,
    xiangshan_system_init,
)
from idealkmhv3 import setKmhV3IdealParams
from util.solver.runtime.integration import maybe_handle_solver_runtime


def setKmhV5ForwardParams(args, system):
    setKmhV3IdealParams(args, system)

    for cpu in system.cpu:
        # 10-wide KMHv5 forward core width, window, and execution ports
        # while retaining ideal KMHv3 backend optimizations and prefetchers.
        cpu.decodeWidth = 10
        cpu.renameWidth = 10
        cpu.numPhysIntRegs = 272
        cpu.numPhysFloatRegs = 320
        cpu.numDQEntries = [10, 10, 10]
        cpu.dispWidth = [10, 10, 10]

        if not args.enable_spmt:
            cpu.scheduler = KMHV5ForwardScheduler()
            cpu.scheduler.enableFpDivSqrtPipelining = True

        cpu.commitWidth = 10
        cpu.squashWidth = 10
        cpu.phyregReleaseWidth = 10
        cpu.RobCompressPolicy = 'none'
        cpu.CROB_instPerGroup = 1
        if args.rob_total_entry is None:
            cpu.numROBEntries = 512
        cpu.numRABEntries = 512

        # KMHv5 forward (KMHv3-aligned) frontend with 2 Fetch enabled and
        # decode compaction disabled.
        predecode_enabled = not getattr(args, "enable_trace_mode", False)
        cpu.enablePredecode = predecode_enabled
        cpu.enableTwoFetch = not args.smt
        cpu.enableDecodeFusionCompaction = False

        if args.bp_type == 'DecoupledBPUWithBTB':
            cpu.branchPred.ftq_size = 64
            cpu.branchPred.fsq_size = 64
            cpu.branchPred.enable_h2p_table = True

            if args.btb_tage_upper_bound:
                cpu.branchPred.tage = BTBTAGEUpperBound(
                    usePathHashHistory=True)

            cpu.branchPred.tage.tableSizes = [2048] * 8
            cpu.branchPred.tage.numWays = [2] * 8

            cpu.branchPred.mbtb.trainingStage = "Resolve"
            cpu.branchPred.tage.trainingStage = "Resolve"
            cpu.branchPred.ittage.trainingStage = "Resolve"
            cpu.branchPred.microtage.trainingStage = "Resolve"
            cpu.branchPred.microtage.usingS3Pred = False

            cpu.branchPred.ubtb.enabled = True
            cpu.branchPred.abtb.enabled = True
            cpu.branchPred.microtage.enabled = True
            cpu.branchPred.mbtb.enabled = True
            cpu.branchPred.tage.enabled = True
            cpu.branchPred.ittage.enabled = True
            cpu.branchPred.mgsc.enabled = True
            cpu.branchPred.ras.enabled = True

            # Keep PairTAGE off by default so baseline / PT / PT+2T can be
            # controlled cleanly via --param overrides.
            cpu.branchPred.pairtage.enabled = False
            cpu.branchPred.pairtage.enableTwoTaken = False


def main(set_params=setKmhV5ForwardParams):
    FutureClass = None

    args = xiangshan_system_init()

    assert not args.external_memory_system

    args.bp_type = 'DecoupledBPUWithBTB'
    args.l2_size = '2MB'
    args.l3_size = '32MB'
    args.l2_wrapper_prefetch_train = True
    args.l1d_enable_lldp = True
    args.l2_enable_lldp = True

    TestMemClass = Simulation.setMemClass(args)

    test_sys = build_xiangshan_system(args)
    if args.raw_cpt and args.generic_rv_cpt and os.path.basename(args.generic_rv_cpt) == "linux.bin":
        configure_xiangshan_linux_workload(test_sys, args)
    set_params(args, test_sys)

    root = Root(full_system=True, system=test_sys)
    if maybe_handle_solver_runtime(root, args):
        sys.exit(0)

    Simulation.run_vanilla(args, root, test_sys, FutureClass)
    return args, root, test_sys


if __name__ == '__m5_main__':
    args, root, test_sys = main()
