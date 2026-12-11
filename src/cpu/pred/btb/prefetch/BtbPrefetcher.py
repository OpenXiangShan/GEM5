from m5.objects.ClockedObject import ClockedObject
from m5.params import *
from m5.proxy import Parent


class BaseBtbPrefetcher(ClockedObject):
    type = "BaseBtbPrefetcher"
    abstract = True
    cxx_class = "gem5::branch_prediction::btb_pred::BaseBtbPrefetcher"
    cxx_header = "cpu/pred/btb/prefetch/btb_prefetcher_base.hh"

    def needs_active_l1i(self):
        return False


class BaseSpatialBtbPrefetcher(BaseBtbPrefetcher):
    type = "BaseSpatialBtbPrefetcher"
    abstract = True
    cxx_class = "gem5::branch_prediction::btb_pred::BaseSpatialBtbPrefetcher"
    cxx_header = "cpu/pred/btb/prefetch/btb_prefetcher_base.hh"

    predecode_rvc_sync = Param.Bool(True, "Synchronize RVC line phase")
    trace_predecode_mode = Param.String(
        "static_prescan",
        "Trace predecode mode (static_prescan or online_seen)"
    )
    trace_prescan_max_insts = Param.UInt64(
        120000000, "Maximum trace instructions to prescan (0 for entire trace)"
    )
