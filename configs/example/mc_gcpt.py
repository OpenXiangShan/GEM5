"""Restore one XiangShan SMT core. Use cumulative -I unless a cycle window is set."""

from pathlib import Path

import m5
from m5.objects import Root
from m5.util import addToPath, fatal

addToPath('../')
from common import Simulation
from common.xiangshan import build_xiangshan_system, xiangshan_system_init
from idealkmhv3 import setKmhV3IdealParams


def build_system(args):
    args.bp_type = 'DecoupledBPUWithBTB'
    args.no_pf = True
    args.l2_size = '2MB'
    args.l3_size = '32MB'
    if args.dramsim3_ini is None:
        configs = Path(__file__).resolve().parents[2] / 'ext/dramsim3/xiangshan_configs'
        args.dramsim3_ini = str(configs / 'xiangshan_DDR4_8Gb_x8_3200_8ch.ini')
    system = build_xiangshan_system(args)
    setKmhV3IdealParams(args, system)
    cpu = system.cpu[0]
    cpu.numROBEntries = 512
    cpu.fetchQueueSize = cpu.fetchWidth = 8
    cpu.decodeWidth = cpu.renameWidth = 4
    cpu.smtDecodePolicy = 'RoundRobin'
    cpu.numPhysIntRegs = cpu.numPhysFloatRegs = 512
    cpu.numPhysRMiscRegs = 1024
    cpu.branchPred.ftq_size = cpu.branchPred.fsq_size = 4
    return system


def run_window(root, args):
    root.apply_config(args.param)
    cpu = root.system.cpu[0]
    # Instruction stops on any one thread would truncate the shared window.
    cpu.max_insts_any_thread = cpu.max_insts_all_threads = 0
    cpu.warmupInstCount = 0
    m5.instantiate()
    period = cpu.clk_domain.clock[0].getValue()

    def run_cycles(cycles):
        end = m5.curTick() + cycles * period
        event = m5.simulate(cycles * period)
        if (event.getCode() or event.getCause() != 'simulate() limit reached'
                or m5.curTick() != end):
            fatal(f'Expected tick {end}, stopped at {m5.curTick()} ({event.getCause()})')
        m5.stats.dump()

    run_cycles(args.mc_warmup_cycles)
    m5.stats.reset()
    run_cycles(args.mc_roi_cycles)


if __name__ == '__m5_main__':
    args = xiangshan_system_init(smt=True, mc_gcpt=True)
    if args.num_cpus != 1 or not args.generic_rv_cpt or args.raw_cpt:
        fatal('Expected one SMT CPU and a GCPT checkpoint')
    warmup, roi = args.mc_warmup_cycles, args.mc_roi_cycles
    if (warmup is None) != (roi is None) or (roi is not None and min(warmup, roi) <= 0):
        fatal('Specify positive --mc-warmup-cycles and --mc-roi-cycles together')
    system = build_system(args)
    root = Root(full_system=True, system=system)
    if roi is None:
        Simulation.run_vanilla(args, root, system, None)
    else:
        run_window(root, args)
