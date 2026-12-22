

from m5.SimObject import SimObject
from m5.defines import buildEnv
from m5.params import *
from m5.objects.FuncUnit import *
from m5.objects.FuncUnitConfig import *
from m5.objects.FuncScheduler import *

#  must be consistent with issue_queue.cc
maxTotalRFPorts = (1 << 6) - 1
# portid, priority
# smaller value get higher priority
def IntRD(id, p):
    # [7:6] [5:2] [1:0]
    assert id < 16
    assert p < 4
    ret = (0 << 6) | (id << 2) | (p)
    return ret

def FpRD(id, p):
    # [7:6] [5:2] [1:0]
    assert id < 16
    assert p < 4
    ret = (1 << 6) | (id << 2) | (p)
    return ret

def IntWR(id, p):
    # [8] [7:6] [5:2] [1:0]
    assert id < 16
    assert p < 4
    ret = (1 << 8) | (0 << 6) | (id << 2) | (p)
    return ret

class ECoreScheduler(Scheduler):
    IQs = [
        IssueQue(name='intIQ0' , inports=2, size=2*12, oports=[
            IssuePort(fu=[IntALU(), IntBJU()]),
            IssuePort(fu=[IntALU(), IntBJU()])
        ]),
        IssueQue(name='intIQ1' , inports=2, size=2*12, oports=[
            IssuePort(fu=[IntALU(), IntBJU()]),
            IssuePort(fu=[IntALU(), IntBJU()])
        ]),
        IssueQue(name='intIQ2' , inports=2, size=2*12, oports=[
            IssuePort(fu=[IntMult(), IntDiv(), IntMisc()])
        ]),
        IssueQue(name='memIQ0' , inports=2, size=2*16, oports=[
            IssuePort(fu=[ReadPort()])
        ]),
        IssueQue(name='memIQ1' , inports=2, size=2*16, oports=[
            IssuePort(fu=[RdWrPort()])
        ]),
        IssueQue(name='fpIQ0' , inports=2, size=18, oports=[
            IssuePort(fu=[FP_ALU(), FP_MAC()]),
            IssuePort(fu=[FP_ALU(), FP_MAC()])
        ], scheduleToExecDelay=3),
        IssueQue(name='fpIQ1' , inports=2, size=18, oports=[
            IssuePort(fu=[FP_MISC(), FP_SLOW()])
        ], scheduleToExecDelay=3),
        IssueQue(name='vecIQ0' , inports=2, size=16, oports=[
            IssuePort(fu=[SIMD_Unit()]),
            IssuePort(fu=[SIMD_Unit()])
        ], scheduleToExecDelay=3),
    ]
    xbarWakeup = True

class ECore2ReadScheduler(Scheduler):
    IQs = [
        IssueQue(name='intIQ0' , inports=2, size=2*12, oports=[
            IssuePort(fu=[IntALU(), IntBJU()]),
            IssuePort(fu=[IntALU(), IntBJU()])
        ]),
        IssueQue(name='intIQ1' , inports=2, size=2*12, oports=[
            IssuePort(fu=[IntALU(), IntBJU()]),
            IssuePort(fu=[IntALU(), IntBJU()])
        ]),
        IssueQue(name='intIQ2' , inports=2, size=2*12, oports=[
            IssuePort(fu=[IntMult(), IntDiv(), IntMisc()])
        ]),
        IssueQue(name='memIQ0' , inports=2, size=2*16, oports=[
            IssuePort(fu=[ReadPort()]),
            IssuePort(fu=[ReadPort()])
        ]),
        IssueQue(name='memIQ1' , inports=2, size=2*16, oports=[
            IssuePort(fu=[WritePort()])
        ]),
        IssueQue(name='fpIQ0' , inports=2, size=18, oports=[
            IssuePort(fu=[FP_ALU(), FP_MAC()]),
            IssuePort(fu=[FP_ALU(), FP_MAC()])
        ], scheduleToExecDelay=3),
        IssueQue(name='fpIQ1' , inports=2, size=18, oports=[
            IssuePort(fu=[FP_MISC()])
        ], scheduleToExecDelay=3),
        IssueQue(name='fpIQ4' , inports=2, size=18, oports=[
            IssuePort(fu=[FP_SLOW()])
        ], scheduleToExecDelay=3),
        IssueQue(name='vecIQ0' , inports=2, size=16, oports=[
            IssuePort(fu=[SIMD_Unit()]),
            IssuePort(fu=[SIMD_Unit()])
        ], scheduleToExecDelay=3),
    ]
    xbarWakeup = True


class KunminghuScheduler(Scheduler):
    __intIQs = [
        IssueQue(name='intIQ0', inports=2, size=2*12, oports=[
            IssuePort(fu=[IntALU(), IntMult()], rp=[IntRD(0, 0), IntRD(1, 0)]),
            IssuePort(fu=[IntBJU()], rp=[IntRD(6, 1), IntRD(7, 1)])
        ]),
        IssueQue(name='intIQ1', inports=2, size=2*12, oports=[
            IssuePort(fu=[IntALU(), IntMult()], rp=[IntRD(2, 0), IntRD(3, 0)]),
            IssuePort(fu=[IntBJU()], rp=[IntRD(4, 1), IntRD(5, 1)])
        ]),
        IssueQue(name='intIQ2', inports=2, size=2*12, oports=[
            IssuePort(fu=[IntALU(), IntCvt()], rp=[IntRD(4, 0), IntRD(5, 0)]),
            IssuePort(fu=[IntBJU(), IntMisc()], rp=[IntRD(2, 1), IntRD(3, 1)])
        ]),
        IssueQue(name='intIQ3', inports=2, size=2*12, oports=[
            IssuePort(fu=[IntALU()], rp=[IntRD(6, 0), IntRD(7, 0)]),
            IssuePort(fu=[IntDiv()], rp=[IntRD(0, 1), IntRD(1, 1)])
        ])
    ]
    __memIQs = [
        IssueQue(name='load0', inports=2, size=16, oports=[
            IssuePort(fu=[ReadPort()], rp=[IntRD(8, 0)])
        ]),
        IssueQue(name='load1', inports=2, size=16, oports=[
            IssuePort(fu=[ReadPort()], rp=[IntRD(9, 0)])
        ]),
        IssueQue(name='load2', inports=2, size=16, oports=[
            IssuePort(fu=[ReadPort()], rp=[IntRD(10, 0)])
        ]),
        IssueQue(name='store0', inports=2, size=16, oports=[
            IssuePort(fu=[WritePort()], rp=[IntRD(7, 2)])
        ]),
        IssueQue(name='store1', inports=2, size=16, oports=[
            IssuePort(fu=[WritePort()], rp=[IntRD(6, 2)])
        ]),
        IssueQue(name='std0', inports=2, size=16, oports=[
            IssuePort(fu=[StoreDataPort()], rp=[IntRD(5,2), FpRD(9,0)])
        ]),
        IssueQue(name='std1', inports=2, size=16, oports=[
            IssuePort(fu=[StoreDataPort()], rp=[IntRD(3,2), FpRD(10,0)])
        ])
    ]
    __fpIQs = [
        IssueQue(name='fpIQ0', inports=2, size=18, oports=[
            IssuePort(fu=[FP_ALU(), FP_MISC(), FP_MAC()], rp=[FpRD(0,0), FpRD(1, 0), FpRD(2,0)]),
            IssuePort(fu=[FP_SLOW()], rp=[FpRD(2,1), FpRD(5,1)])
        ], scheduleToExecDelay=2),
        IssueQue(name='fpIQ1', inports=2, size=18, oports=[
            IssuePort(fu=[FP_ALU(), FP_MAC()], rp=[FpRD(3,0), FpRD(4,0), FpRD(5,0)]),
            IssuePort(fu=[FP_SLOW()], rp=[FpRD(8,1), FpRD(9,1)]),
        ], scheduleToExecDelay=2),
        IssueQue(name='fpIQ2', inports=2, size=18, oports=[
            IssuePort(fu=[FP_ALU(), FP_MAC()], rp=[FpRD(6,0), FpRD(7,0), FpRD(8,0)])
        ], scheduleToExecDelay=2),
        IssueQue(name='vecIQ0', inports=5, size=16+16+10, oports=[
            IssuePort(fu=[SIMD_Unit()]),
            IssuePort(fu=[SIMD_Unit()]),
            IssuePort(fu=[SIMD_Unit()]),
            IssuePort(fu=[SIMD_Unit()]),
            IssuePort(fu=[SIMD_Unit()])
        ], scheduleToExecDelay=3)
    ]
    IQs = __intIQs + __memIQs + __fpIQs

    __int_bank = [i.name for i in __intIQs]
    __mem_bank = [i.name for i in __memIQs]
    __fp_bank = [i.name for i in __fpIQs]
    specWakeupNetwork = [
        SpecWakeupChannel(srcs=__int_bank + __mem_bank, dsts=__int_bank + __mem_bank),
        SpecWakeupChannel(srcs=__fp_bank, dsts=__fp_bank)
    ]

    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        # self.disableAllRegArb()

    def disableAllRegArb(self):
        print("Disable regfile arbitration")
        for iq in self.IQs:
            for port in iq.oports:
                port.rp.clear()


def _kmhv3_scheduler_layout(*, extra_int=(), extra_load=(), extra_fp=()):
    """Build fresh queues and their wakeup channels for each scheduler."""
    # SSCHECK and the internal SSP operations share ALU0's issue slot.
    alu0 = IntALU()
    if buildEnv['GEM5_ENABLE_ZICFISS']:
        alu0 = IntALU(opList=[
            OpDesc(opClass='IntAlu'), OpDesc(opClass='SsCheck'),
            OpDesc(opClass='SsCsr')])
    # Increase IQ capacities to match the RTL.
    __intIQs = [
        IssueQue(name='intIQ0', inports=2, size=18, oports=[
            IssuePort(fu=[alu0],
                      rp=[IntRD(0, 0), IntRD(1, 0), IntWR(0, 0)]),
            IssuePort(fu=[IntBJU()],
                      rp=[IntRD(1, 1), IntRD(7, 2), IntWR(0, 1)])
        ]),
        IssueQue(name='intIQ1', inports=2, size=18, oports=[
            IssuePort(fu=[IntALU()],
                      rp=[IntRD(2, 0), IntRD(3, 0), IntWR(1, 0)]),
            IssuePort(fu=[IntBRU()],
                      rp=[IntRD(3, 1), IntRD(9, 2), IntWR(1, 1)])
        ]),
        IssueQue(name='intIQ2', inports=2, size=18, oports=[
            IssuePort(fu=[IntALU(), IntCvt()],
                      rp=[IntRD(4, 0), IntRD(5, 0), IntWR(2, 0)]),
            IssuePort(fu=[IntBRU()],
                      rp=[IntRD(5, 1), IntRD(11, 2), IntWR(2, 1)])
        ]),
        IssueQue(name='intIQ3', inports=2, size=20, oports=[
            IssuePort(fu=[IntALU(), IntMult()],
                      rp=[IntRD(6, 0), IntRD(7, 1)]),
        ]),
        IssueQue(name='intIQ4', inports=2, size=20, oports=[
            IssuePort(fu=[IntALU(), IntMult()],
                      rp=[IntRD(8, 0), IntRD(9, 1)]),
        ]),
        IssueQue(name='intIQ5', inports=2, size=20, oports=[
            IssuePort(fu=[IntALU(), IntDiv(), IntMisc()],
                      rp=[IntRD(10, 0), IntRD(11, 1)])
        ]),
        *extra_int,
    ]
    __memIQs = [
        IssueQue(name='ld0', inports=2, size=20, oports=[
            IssuePort(fu=[ReadPort()],
                      rp=[IntRD(7, 0)])]),
        IssueQue(name='ld1', inports=2, size=20, oports=[
            IssuePort(fu=[ReadPort()],
                      rp=[IntRD(9, 0)])]),
        IssueQue(name='ld2', inports=2, size=20, oports=[
            IssuePort(fu=[ReadPort()],
                      rp=[IntRD(11, 0)])]),
        *extra_load,
        IssueQue(name='sta0', inports=2, size=16, oports=[
            IssuePort(fu=[WritePort()],
                      rp=[IntRD(6, 1)])]),
        IssueQue(name='sta1', inports=2, size=16, oports=[
            IssuePort(fu=[WritePort()],
                      rp=[IntRD(8, 1)])]),
        IssueQue(name='std0', inports=2, size=16, oports=[
            IssuePort(fu=[StoreDataPort()],
                      rp=[IntRD(0, 1), FpRD(12, 0)])]),
        IssueQue(name='std1', inports=2, size=16, oports=[
            IssuePort(fu=[StoreDataPort()],
                      rp=[IntRD(2, 1), FpRD(13, 0)])]),
    ]
    __fpIQs = [
        IssueQue(name='fpIQ0', inports=2, size=20, oports=[
            IssuePort(fu=[FP_ALU(), FP_MISC(), FP_MAC()],
                      rp=[FpRD(0,0), FpRD(1, 0), FpRD(2,0)])
        ]),
        IssueQue(name='fpIQ1', inports=2, size=20, oports=[
            IssuePort(fu=[FP_ALU(), FP_MAC(), FP_SLOW()],
                      rp=[FpRD(3,0), FpRD(4,0), FpRD(5,0)])
        ]),
        IssueQue(name='fpIQ2', inports=2, size=20, oports=[
            IssuePort(fu=[FP_ALU(), FP_MAC(), FP_SLOW()],
                      rp=[FpRD(6,0), FpRD(7,0), FpRD(8,0)])
        ]),
        IssueQue(name='fpIQ3', inports=2, size=20, oports=[
            IssuePort(fu=[FP_ALU(), FP_MAC()],
                      rp=[FpRD(9,0), FpRD(10,0), FpRD(11,0)])
        ]),
        *extra_fp,
    ]
    __vecIQs = [
        IssueQue(name='vecIQ0', inports=2, size=16, oports=[
            IssuePort(fu=[VecIALU(), VecIMAC(), VecMOVE(), VecFCVT(), VecFMAC()])
        ], scheduleToExecDelay=3),
        IssueQue(name='vecIQ1', inports=2, size=16, oports=[
            IssuePort(fu=[VecIALU(), VecIDIV(), VecFMAC(), VecFDIV()])
        ], scheduleToExecDelay=3),
        IssueQue(name='vecIQ2', inports=2, size=16, oports=[
            IssuePort(fu=[VecIALU()])
        ], scheduleToExecDelay=3),
        IssueQue(name='vecIQ3', inports=2, size=16, oports=[
            IssuePort(fu=[VecIALU()])
        ], scheduleToExecDelay=3),
    ]

    IQs = __intIQs + __memIQs + __fpIQs + __vecIQs
    __int_bank = [i.name for i in __intIQs]
    __mem_bank = [i.name for i in __memIQs]
    __fp_bank = [i.name for i in __fpIQs]
    __vec_bank = [i.name for i in __vecIQs]
    specWakeupNetwork = [
        SpecWakeupChannel(srcs=__int_bank + __mem_bank + ['fpIQ0'], dsts=__int_bank + __mem_bank),
        SpecWakeupChannel(srcs=__mem_bank, dsts=__fp_bank + __vec_bank),
        SpecWakeupChannel(srcs=__fp_bank + __vec_bank,
                          dsts=__fp_bank + __vec_bank + ['std0', 'std1'])
    ]
    return IQs, specWakeupNetwork


class KMHV3Scheduler(Scheduler):
    intRegfileBanks = 2
    IQs, specWakeupNetwork = _kmhv3_scheduler_layout()
    enableMainRdpOpt = True  # TX dynamic read port optimization

    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        # self.disableAllRegArb()

    def disableAllRegArb(self):
        print("Disable regfile arbitration")
        for iq in self.IQs:
            for port in iq.oports:
                port.rp.clear()


class KMHV5ForwardScheduler(KMHV3Scheduler):
    IQs, specWakeupNetwork = _kmhv3_scheduler_layout(
        extra_int=[
            IssueQue(name=f'intIQ{i}', inports=2, size=20,
                     oports=[IssuePort(fu=[IntALU()])])
            for i in (6, 7)
        ],
        extra_load=[
            IssueQue(name='ld3', inports=2, size=20,
                     oports=[IssuePort(fu=[ReadPort()])]),
        ],
        extra_fp=[
            IssueQue(name=f'fpIQ{i}', inports=2, size=20,
                     oports=[IssuePort(fu=[FP_ALU(), FP_MAC()])])
            for i in (4, 5)
        ],
    )


class KMHV3SpMTScheduler(Scheduler):
    __intIQs = [
        IssueQue(name='intIQ0', inports=2, size=16, oports=[
            IssuePort(fu=[IntALU()],
                      rp=[IntRD(0, 0), IntRD(2, 0), IntWR(0, 0)]),
            IssuePort(fu=[IntBJU()],
                      rp=[IntRD(2, 1), IntRD(8, 2), IntWR(0, 1)])
        ]),
        IssueQue(name='intIQ1', inports=2, size=16, oports=[
            IssuePort(fu=[IntALU()],
                      rp=[IntRD(1, 0), IntRD(3, 0), IntWR(1, 0)]),
            IssuePort(fu=[IntBJU()],
                      rp=[IntRD(3, 1), IntRD(9, 2), IntWR(1, 1)])
        ]),
        IssueQue(name='intIQ2', inports=2, size=16, oports=[
            IssuePort(fu=[IntALU(), IntCvt()],
                      rp=[IntRD(4, 0), IntRD(6, 0), IntWR(2, 0)]),
            IssuePort(fu=[IntBRU()],
                      rp=[IntRD(6, 1), IntRD(10, 2), IntWR(2, 1)])
        ]),
        IssueQue(name='intIQ3', inports=2, size=16, oports=[
            IssuePort(fu=[IntALU(), IntCvt()],
                      rp=[IntRD(5, 0), IntRD(7, 0), IntWR(3, 0)]),
            IssuePort(fu=[IntBRU()],
                      rp=[IntRD(7, 1), IntRD(11, 2), IntWR(3, 1)])
        ]),
        IssueQue(name='intIQ4', inports=2, size=16, oports=[
            IssuePort(fu=[IntALU(), IntMult(), IntDiv(), IntMisc()],
                      rp=[IntRD(8, 1), IntRD(10, 1)]),
        ]),
        IssueQue(name='intIQ5', inports=2, size=16, oports=[
            IssuePort(fu=[IntALU(), IntMult(), IntDiv(), IntMisc()],
                      rp=[IntRD(9, 1), IntRD(11, 1)]),
        ]),
    ]
    __memIQs = [
        IssueQue(name='ld0', inports=2, size=16, oports=[
            IssuePort(fu=[ReadPort()],
                      rp=[IntRD(8, 0)])]),
        IssueQue(name='ld1', inports=2, size=16, oports=[
            IssuePort(fu=[ReadPort()],
                      rp=[IntRD(9, 0)])]),
        IssueQue(name='ld2', inports=2, size=16, oports=[
            IssuePort(fu=[ReadPort()],
                      rp=[IntRD(10, 0)])]),
        IssueQue(name='ld3', inports=2, size=16, oports=[
            IssuePort(fu=[ReadPort()],
                      rp=[IntRD(11, 0)])]),
        IssueQue(name='sta0', inports=2, size=16, oports=[
            IssuePort(fu=[WritePort()],
                      rp=[IntRD(4, 1)])]),
        IssueQue(name='sta1', inports=2, size=16, oports=[
            IssuePort(fu=[WritePort()],
                      rp=[IntRD(5, 1)])]),
        IssueQue(name='std0', inports=2, size=16, oports=[
            IssuePort(fu=[StoreDataPort()],
                      rp=[IntRD(0, 1), FpRD(12, 0)])]),
        IssueQue(name='std1', inports=2, size=16, oports=[
            IssuePort(fu=[StoreDataPort()],
                      rp=[IntRD(1, 1), FpRD(13, 0)])]),
    ]
    __fpIQs = [
        IssueQue(name='fpIQ0', inports=2, size=18, oports=[
            IssuePort(fu=[FP_ALU(), FP_MISC(), FP_MAC()],
                      rp=[FpRD(0,0), FpRD(2, 0), FpRD(4,0)])
        ]),
        IssueQue(name='fpIQ1', inports=2, size=18, oports=[
            IssuePort(fu=[FP_ALU(), FP_MISC(), FP_MAC()],
                      rp=[FpRD(1,0), FpRD(3,0), FpRD(5,0)])
        ]),
        IssueQue(name='fpIQ2', inports=2, size=18, oports=[
            IssuePort(fu=[FP_ALU(), FP_MAC(), FP_SLOW()],
                      rp=[FpRD(6,0), FpRD(8,0), FpRD(10,0)])
        ]),
        IssueQue(name='fpIQ3', inports=2, size=18, oports=[
            IssuePort(fu=[FP_ALU(), FP_MAC(), FP_SLOW()],
                      rp=[FpRD(7,0), FpRD(9,0), FpRD(11,0)])
        ]),
    ]
    __vecIQs = [
        IssueQue(name='vecIQ0', inports=2, size=16, oports=[
            IssuePort(fu=[VecIALU(), VecIMAC(), VecIDIV(), VecMOVE(), VecFCVT(), VecFMAC(), VecFDIV()])
        ], scheduleToExecDelay=3),
        IssueQue(name='vecIQ1', inports=2, size=16, oports=[
            IssuePort(fu=[VecIALU(), VecIMAC(), VecIDIV(), VecMOVE(), VecFCVT(), VecFMAC(), VecFDIV()])
        ], scheduleToExecDelay=3),
        IssueQue(name='vecIQ2', inports=2, size=16, oports=[
            IssuePort(fu=[VecIALU()])
        ], scheduleToExecDelay=3),
        IssueQue(name='vecIQ3', inports=2, size=16, oports=[
            IssuePort(fu=[VecIALU()])
        ], scheduleToExecDelay=3),
    ]

    intRegfileBanks = 2
    enableSpMT = True  # SpMT mode enabled by default

    IQs = __intIQs + __memIQs + __fpIQs + __vecIQs
    __int_bank = [i.name for i in __intIQs]
    __mem_bank = [i.name for i in __memIQs]
    __fp_bank = [i.name for i in __fpIQs]
    __vec_bank = [i.name for i in __vecIQs]
    specWakeupNetwork = [
        SpecWakeupChannel(srcs=__int_bank + __mem_bank + ['fpIQ0', 'fpIQ1'], dsts=__int_bank + __mem_bank),
        SpecWakeupChannel(srcs=__mem_bank, dsts=__fp_bank + __vec_bank),
        SpecWakeupChannel(srcs=__fp_bank + __vec_bank,
                          dsts=__fp_bank + __vec_bank + ['std0', 'std1'])
    ]

    enableMainRdpOpt = True  # TX dynamic read port optimization

    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        # self.disableAllRegArb()

    def disableAllRegArb(self):
        print("Disable regfile arbitration")
        for iq in self.IQs:
            for port in iq.oports:
                port.rp.clear()

class IdealScheduler(Scheduler):
    __intIQs = [
        IssueQue(name='intIQ0', inports=2, size=2*24, oports=[
            IssuePort(fu=[IntALU(), IntMult()]),
            IssuePort(fu=[IntBJU()])
        ]),
        IssueQue(name='intIQ1', inports=2, size=2*24, oports=[
            IssuePort(fu=[IntALU(), IntMult()]),
            IssuePort(fu=[IntBJU()])
        ]),
        IssueQue(name='intIQ2', inports=2, size=2*24, oports=[
            IssuePort(fu=[IntALU(), IntCvt()]),
            IssuePort(fu=[IntBJU(), IntMisc()])
        ]),
        IssueQue(name='intIQ3', inports=2, size=2*24, oports=[
            IssuePort(fu=[IntALU()]),
            IssuePort(fu=[IntDiv()])
        ])
    ]
    __memIQs = [
        IssueQue(name='load0', inports=6, size=3*32, oports=[
            IssuePort(fu=[ReadPort()]),
            IssuePort(fu=[ReadPort()]),
            IssuePort(fu=[ReadPort()])
        ]),
        IssueQue(name='store0', inports=4, size=2*32, oports=[
            IssuePort(fu=[WritePort()]),
            IssuePort(fu=[WritePort()])
        ]),
        IssueQue(name='std0', inports=4, size=2*32, oports=[
            IssuePort(fu=[StoreDataPort()]),
            IssuePort(fu=[StoreDataPort()])
        ])
    ]
    __fpIQs = [
        IssueQue(name='fpIQ0', inports=2, size=18, oports=[
            IssuePort(fu=[FP_ALU(), FP_MISC(), FP_MAC()])
        ], scheduleToExecDelay=3),
        IssueQue(name='fpIQ1', inports=2, size=18, oports=[
            IssuePort(fu=[FP_ALU(), FP_MAC()])
        ], scheduleToExecDelay=3),
        IssueQue(name='fpIQ2', inports=2, size=18, oports=[
            IssuePort(fu=[FP_ALU(), FP_MAC()])
        ], scheduleToExecDelay=3),
        IssueQue(name='fpIQ3', inports=2, size=18, oports=[
            IssuePort(fu=[FP_ALU(), FP_MAC()])
        ], scheduleToExecDelay=3),
        IssueQue(name='fpIQ4', inports=2, size=18, oports=[
            IssuePort(fu=[FP_SLOW()]),
            IssuePort(fu=[FP_SLOW()])
        ], scheduleToExecDelay=3),
        IssueQue(name='vecIQ0', inports=5, size=16+16+10, oports=[
            IssuePort(fu=[SIMD_Unit()]),
            IssuePort(fu=[SIMD_Unit()]),
            IssuePort(fu=[SIMD_Unit()]),
            IssuePort(fu=[SIMD_Unit()]),
            IssuePort(fu=[SIMD_Unit()])
        ], scheduleToExecDelay=3),
    ]
    IQs = __intIQs + __memIQs + __fpIQs
    __int_bank = [i.name for i in __intIQs]
    __mem_bank = [i.name for i in __memIQs]
    __fp_bank = [i.name for i in __fpIQs]
    specWakeupNetwork = [
        SpecWakeupChannel(srcs=__int_bank + __mem_bank, dsts=__int_bank + __mem_bank),
        SpecWakeupChannel(srcs=__fp_bank, dsts=__fp_bank)
    ]

    useOldDisp = True


DefaultScheduler = KunminghuScheduler
