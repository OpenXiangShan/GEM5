from m5.objects.SimObject import SimObject
from m5.params import Param, RequestPort
from m5.proxy import Parent


class BaiyangTest(SimObject):
    type = "BaiyangTest"
    cxx_header = "directed/baiyang_test.hh"
    cxx_class = "gem5::BaiyangTest"

    system = Param.System(Parent.any, "Requestor system")
    port = RequestPort("Connect directly to the memory response port")
    base = Param.Addr(0x80000000, "Start address of the test memory window")
    restore = Param.Bool(False, "Verify restored bytes before starting traffic")
