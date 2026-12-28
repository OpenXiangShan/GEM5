"""Explore a 10-wide core on the KMHv3 system and memory hierarchy."""

from m5.util import addToPath

addToPath('../')

from common.FUScheduler import KMHV5ForwardScheduler
from kmhv3 import main, setKmhV3Params


def setKmhV5ForwardParams(args, system):
    args.enable_value_prediction = True
    setKmhV3Params(args, system, scheduler_cls=KMHV5ForwardScheduler)

    for cpu in system.cpu:
        if args.bp_type == "DecoupledBPUWithBTB":
            cpu.branchPred.pairtage.enabled = True
            cpu.branchPred.pairtage.enableTwoTaken = True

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


if __name__ == '__m5_main__':
    args, root, test_sys = main(setKmhV5ForwardParams)
