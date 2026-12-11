from m5.objects.ValuePredictor import ValuePredictor
from m5.params import Param, ScopedEnum


class MDPOracleMode(ScopedEnum):
    vals = ["no_mdp", "ss_oracle_filter", "oracle_wait", "oracle_smb"]


class OracleMDP(ValuePredictor):
    """Optional O3 MDP experiment using native late value prediction."""

    type = "OracleMDP"
    cxx_class = "gem5::o3::OracleMDP"
    cxx_header = "cpu/o3/mdp/oracle_mdp.hh"
    mode = Param.MDPOracleMode("oracle_wait", "Memory dependence oracle policy")
