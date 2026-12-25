from m5.objects.CacheWrapper import CacheWrapper


class OpenLLC(CacheWrapper):
    type = "OpenLLC"
    cxx_header = "mem/cache/openllc/openllc.hh"
    cxx_class = "gem5::OpenLLC"
