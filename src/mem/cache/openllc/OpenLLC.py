from m5.objects.CacheWrapper import CacheWrapper
from m5.params import Param


class OpenLLC(CacheWrapper):
    type = "OpenLLC"
    cxx_header = "mem/cache/openllc/openllc.hh"
    cxx_class = "gem5::OpenLLC"

    cache = Param.BaseCache("Classic cache used for non-mutating tag probes")
    conflict_sets = Param.Unsigned(
        2048, "Sets compared for hazards (KMHv3 default for standalone replay)")
    copyback_delay = Param.Cycles(5, "S1 to first possible TXDAT beat")
