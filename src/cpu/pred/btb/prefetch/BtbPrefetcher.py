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


class SkiaBtbPrefetcher(BaseSpatialBtbPrefetcher):
    type = "SkiaBtbPrefetcher"
    cxx_class = "gem5::branch_prediction::btb_pred::SkiaBtbPrefetcher"
    cxx_header = "cpu/pred/btb/prefetch/skia.hh"

    mode = Param.String("both", "Mode")
    u_sbb_sets = Param.Unsigned(192, "U sbb sets")
    u_sbb_ways = Param.Unsigned(4, "U sbb ways")
    r_sbb_sets = Param.Unsigned(506, "R sbb sets")
    r_sbb_ways = Param.Unsigned(4, "R sbb ways")
    tag_bits = Param.Unsigned(10, "Tag bits")
    suppress_mbtb_alloc = Param.Bool(False, "Suppress mbtb alloc")
    strict_tag_match = Param.Bool(True, "Strict tag match")
    bypass_early_fast_train = Param.Bool(True, "Bypass early fast train")


class SmartScoutBtbPrefetcher(BaseSpatialBtbPrefetcher):
    type = "SmartScoutBtbPrefetcher"
    cxx_class = "gem5::branch_prediction::btb_pred::SmartScoutBtbPrefetcher"
    cxx_header = "cpu/pred/btb/prefetch/smartscout.hh"

    enable_filter = Param.Bool(True, "Enable filter")
    enable_ftq_rescue = Param.Bool(True, "Enable ftq rescue")
    predecode_cycles = Param.Unsigned(2, "Predecode cycles")
    dc_filter_entries = Param.Unsigned(16384, "Dc filter entries")
    bloom_hashes = Param.Unsigned(3, "Bloom hashes")
    bloom_reset_commits = Param.Unsigned(0, "Bloom reset commits")
    udb_sets = Param.Unsigned(256, "Udb sets")
    udb_ways = Param.Unsigned(4, "Udb ways")
    rib_sets = Param.Unsigned(512, "Rib sets")
    rib_ways = Param.Unsigned(4, "Rib ways")


class BoomerangBtbPrefetcher(BaseSpatialBtbPrefetcher):
    type = "BoomerangBtbPrefetcher"
    cxx_class = "gem5::branch_prediction::btb_pred::BoomerangBtbPrefetcher"
    cxx_header = "cpu/pred/btb/prefetch/boomerang.hh"

    mode = Param.String("full_probe", "Mode")
    pb_entries = Param.Unsigned(32, "Pb entries")
    next_blocks = Param.Unsigned(2, "Next blocks")
    max_walk_lines = Param.Unsigned(8, "Max walk lines")

    def needs_active_l1i(self):
        return str(self.mode) == "full_probe"


class DivConqBtbPrefetcher(BaseSpatialBtbPrefetcher):
    type = "DivConqBtbPrefetcher"
    cxx_class = "gem5::branch_prediction::btb_pred::DivConqBtbPrefetcher"
    cxx_header = "cpu/pred/btb/prefetch/divconq.hh"

    seq_entries = Param.Unsigned(16384, "Seq entries")
    dis_entries = Param.Unsigned(4096, "Dis entries")
    btb_pb_sets = Param.Unsigned(16, "Btb pb sets")
    btb_pb_ways = Param.Unsigned(2, "Btb pb ways")
    max_depth = Param.Unsigned(4, "Max depth")
    rlu_entries = Param.Unsigned(8, "Rlu entries")
    l1i_lines = Param.Unsigned(1024, "L1i lines")

    def needs_active_l1i(self):
        return True


class FerretBtbPrefetcher(BaseBtbPrefetcher):
    type = "FerretBtbPrefetcher"
    cxx_class = "gem5::branch_prediction::btb_pred::FerretBtbPrefetcher"
    cxx_header = "cpu/pred/btb/prefetch/ferret.hh"

    pb_entries = Param.Unsigned(32, "Pb entries")
    pfq_entries = Param.Unsigned(8, "Pfq entries")
    chain_entries = Param.Unsigned(8, "Chain entries")
    max_chain_len = Param.Unsigned(14, "Max chain len")
    sec_tag_bits = Param.Unsigned(12, "Sec tag bits")
    l1_shadow_entries = Param.Unsigned(32, "L1 shadow entries")
    mbtb_latency_cycles = Param.Unsigned(3, "Mbtb latency cycles")


class MarkovBtbPrefetcher(BaseBtbPrefetcher):
    type = "MarkovBtbPrefetcher"
    cxx_class = "gem5::branch_prediction::btb_pred::MarkovBtbPrefetcher"
    cxx_header = "cpu/pred/btb/prefetch/ferret.hh"

    sets = Param.Unsigned(512, "Sets")
    ways = Param.Unsigned(4, "Ways")
    successors = Param.Unsigned(2, "Successors")
    lookback = Param.Unsigned(4, "Lookback")
    target_level = Param.String("ubtb", "Target level")
    pb_entries = Param.Unsigned(32, "Pb entries")
    pfq_entries = Param.Unsigned(8, "Pfq entries")
    sec_tag_bits = Param.Unsigned(12, "Sec tag bits")
    l1_shadow_entries = Param.Unsigned(32, "L1 shadow entries")
    mbtb_latency_cycles = Param.Unsigned(3, "Mbtb latency cycles")


class PhantomBtbPrefetcher(BaseBtbPrefetcher):
    type = "PhantomBtbPrefetcher"
    cxx_class = "gem5::branch_prediction::btb_pred::PhantomBtbPrefetcher"
    cxx_header = "cpu/pred/btb/prefetch/phantom.hh"

    group_size = Param.Unsigned(6, "Group size")
    virtual_groups = Param.Unsigned(4096, "Virtual groups")
    region_shift = Param.Unsigned(7, "Region shift")
    pb_entries = Param.Unsigned(64, "Pb entries")
    mshr_entries = Param.Unsigned(16, "Mshr entries")
    l2_latency_cycles = Param.Unsigned(12, "L2 latency cycles")
    use_real_l2 = Param.Bool(True, "Use real l2")
    system = Param.System(Parent.any, "System for L2 backing storage")
    l2_port = VectorRequestPort(
        "Optional shared L2 sideband backing-store port (0 or 1 connection)"
    )
