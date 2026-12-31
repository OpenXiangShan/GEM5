from m5.params import NULL, Param, VectorParam
from m5.objects.ValuePredictor import ValuePredictor


class OracleLVP(ValuePredictor):
    """Single-hart RISC-V load value upper bound using a second NEMU."""

    type = "OracleLVP"
    cxx_class = "gem5::o3::OracleLVP"
    cxx_header = "cpu/o3/oracle_lvp.hh"
    abstract = False
    passThrough = Param.Bool(False, "Run shadow REF without filtering candidates")
    periodSource = Param.IdealConstantLVP(NULL, "Filter only finite periodic candidates")
    sample = Param.Bool(False, "Measure load patterns without a shadow REF")
    windowSize = Param.Unsigned(128, "Committed values per sampled PC")
    classes = Param.String("", "Enabled patterns, empty for full Oracle")
    patternThreshold = Param.Float(0.95, "Minimum score for a known pattern")
    windowPCs = VectorParam.Addr([], "PCs with a fixed constant-window override")
    pcWindows = VectorParam.Unsigned([], "Strict constant windows for windowPCs")
    pcWindowWarmup = Param.Counter(0, "Keep W512 through the warmup stats reset")
    periodMatches = Param.Unsigned(32, "Minimum consecutive matches for a shared period")
