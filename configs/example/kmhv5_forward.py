"""Explore a 10-wide core on the KMHv3 system with idealkmhv3 prefetchers and XSStream."""

import os
import sys

from m5.objects import *
from m5.util import addToPath

addToPath('../')
addToPath('../../')

from common import PrefetcherConfig, Simulation
from common.FUScheduler import KMHV5ForwardScheduler
from common.xiangshan import (
    build_xiangshan_system,
    configure_xiangshan_linux_workload,
    xiangshan_system_init,
)
from kmhv3 import setKmhV3Params
from util.solver.runtime.integration import maybe_handle_solver_runtime


def configureIdealPrefetchWithXsStream(args, system):
    """Apply idealkmhv3 prefetcher settings with ActivePage replaced by XSStream."""
    if args.caches:
        for cpu in system.cpu:
            # Preserve KMHv3/KMHv5 DCache pipeline latency while using the
            # idealkmhv3 prefetcher profile (args.kmh_align=False).
            cpu.dcache.pipe_latency = 3
            cpu.dcache.prefetch_can_offload = True

            prefetcher = cpu.dcache.prefetcher
            if isinstance(prefetcher, XSCompositePrefetcher):
                prefetcher.enable_activepage = False
                prefetcher.enable_xsstream = True
                prefetcher.enable_sms_dynamic_prefetch_level = True

                stream = prefetcher.xsstream
                stream.xs_stream_entries = "32"
                stream.xs_stream_depth = 32
                stream.enable_auto_depth = True
                stream.xs_stream_l2_depth = 0
                if args.l3cache:
                    stream.enable_l3_stream_pre = True
                    stream.xs_stream_l3_depth = 272

    if args.l2cache:
        for i in range(args.num_cpus):
            if args.classic_l2:
                system.l2_caches[i].prefetch_can_offload = True
                l2_prefetcher = system.l2_caches[i].prefetcher
            else:
                l2_wrapper = system.l2_wrappers[i]
                for j in range(args.l2_slices):
                    l2_wrapper.slices[j].inner_cache.prefetch_can_offload = True
                l2_prefetcher = l2_wrapper.prefetcher
            if l2_prefetcher != NULL:
                if hasattr(l2_prefetcher, 'bop_large') and hasattr(
                    l2_prefetcher, 'bop_small'
                ):
                    PrefetcherConfig.configure_l2_teacher_student_bop(
                        l2_prefetcher
                    )
                if hasattr(l2_prefetcher, 'offload_low_accuracy'):
                    l2_prefetcher.offload_low_accuracy = True

    if args.l3cache:
        system.l3.prefetch_can_offload = True


def setKmhV5ForwardParams(args, system):
    setKmhV3Params(args, system, scheduler_cls=KMHV5ForwardScheduler)
    configureIdealPrefetchWithXsStream(args, system)

    for cpu in system.cpu:
        cpu.decodeWidth = 10
        cpu.renameWidth = 10
        cpu.numPhysIntRegs = 272
        cpu.numPhysFloatRegs = 320
        cpu.numDQEntries = [10, 10, 10]
        cpu.dispWidth = [10, 10, 10]

        cpu.commitWidth = 10
        cpu.squashWidth = 10
        cpu.phyregReleaseWidth = 10
        cpu.RobCompressPolicy = 'none'
        cpu.CROB_instPerGroup = 1
        if args.rob_total_entry is None:
            cpu.numROBEntries = 512
        cpu.numRABEntries = 512


def main(set_params=setKmhV5ForwardParams):
    FutureClass = None

    args = xiangshan_system_init()

    assert not args.external_memory_system

    args.bp_type = 'DecoupledBPUWithBTB'
    args.l2_size = '2MB'
    args.l3_size = '32MB'
    args.kmh_align = False
    args.l2_wrapper_prefetch_train = True
    args.l1d_enable_lldp = True
    args.l2_enable_lldp = True

    TestMemClass = Simulation.setMemClass(args)

    test_sys = build_xiangshan_system(args)
    if (
        args.raw_cpt
        and args.generic_rv_cpt
        and os.path.basename(args.generic_rv_cpt) == "linux.bin"
    ):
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
