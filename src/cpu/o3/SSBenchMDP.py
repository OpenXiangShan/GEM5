from m5.params import Param
from m5.SimObject import SimObject
from m5.proxy import Parent


class SSBenchMDP(SimObject):
    type = "SSBenchMDP"
    cxx_class = "gem5::o3::SSBenchMDP"
    cxx_header = "cpu/o3/ssbench_mdp.hh"

    cpu = Param.BaseO3CPU(Parent.any, "CPU whose MDP is replaced")
    variant = Param.String("intel_ls", "SSBench Table II or XS pair profile")
    entries = Param.Unsigned(0, "Capacity override for controlled ablation")
    threshold = Param.Int(-1, "XS confidence threshold override")
    decay = Param.Bool(True, "Apply XS independent feedback decay")
    index_shift = Param.Unsigned(0, "Intel byte-IP shift for RISC-V ablation")
    ways = Param.Unsigned(0, "Associativity override for controlled pair-table study")
    delayed_only = Param.Bool(False, "Train pair feedback only on delayed stores")
    nearest_only = Param.Bool(False, "Wait for nearest same-PC store only")
    stateless = Param.Bool(False, "Keep learned pair overrides after independent feedback")
