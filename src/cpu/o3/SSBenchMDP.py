from m5.params import Param
from m5.SimObject import SimObject
from m5.proxy import Parent


class SSBenchMDP(SimObject):
    type = "SSBenchMDP"
    cxx_class = "gem5::o3::SSBenchMDP"
    cxx_header = "cpu/o3/ssbench_mdp.hh"

    cpu = Param.BaseO3CPU(Parent.any, "CPU whose MDP is replaced")
    variant = Param.String("intel_ls", "SSBench Table II or XS pair profile")
