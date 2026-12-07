from m5.params import *
from m5.proxy import Parent
from m5.SimObject import SimObject


class Mascot(SimObject):
    type = "Mascot"
    cxx_class = "gem5::o3::Mascot"
    cxx_header = "cpu/o3/mascot.hh"

    cpu = Param.BaseO3CPU(Parent.any, "CPU using MASCOT MDP")
    compact = Param.Bool(False, "Use paper MASCOT-OPT sizes and tags minus four")
