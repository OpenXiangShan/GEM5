from m5.SimObject import PyBindMethod
from m5.objects.AbstractMemory import AbstractMemory
from m5.params import Param, ResponsePort


class Baiyang(AbstractMemory):
    type = "Baiyang"
    cxx_header = "mem/baiyang/baiyang.hh"
    cxx_class = "gem5::memory::Baiyang"

    cxx_exports = [PyBindMethod("dataDrained")]
    port = ResponsePort("Memory request port")
    queue_size = Param.Unsigned(64, "Maximum pending Packets and responses")
    atomic_latency = Param.Latency("50ns", "Latency in gem5 atomic mode")
    # Match the XiangShan OpenLLC memory bridge (OpenNCB outstandingDepth).
    axi_outstanding = Param.Unsigned(64, "Maximum simultaneous AXI bursts")
