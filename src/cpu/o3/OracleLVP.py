from m5.objects.ValuePredictor import ValuePredictor


class OracleLVP(ValuePredictor):
    """Single-hart RISC-V load value upper bound using a second NEMU."""

    type = "OracleLVP"
    cxx_class = "gem5::o3::OracleLVP"
    cxx_header = "cpu/o3/oracle_lvp.hh"
    abstract = False
