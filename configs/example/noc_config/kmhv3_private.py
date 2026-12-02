# SPDX-License-Identifier: BSD-3-Clause
"""Place each core's L1I, L1D and private L2 on the same CHI RNF router.

For the KMHV3 single-core calibration with SimpleNetwork, use
--topology=CustomMesh --chi-config=configs/example/noc_config/kmhv3_private.py.

CustomMesh adds a private RNF router off mesh router 1. L1 to L2 stays
on that router. Both L2 to LLC and LLC to memory cross two internal links.
SimpleNetwork charges link traversal but no extra routing cycle on outputs
from the private router to controllers, including incoming replies and snoops.

    LLC (0) --- (1) --- (2) memory and I/O
                 |
                RNF
"""
from ruby import CHI_config


class NoC_Params(CHI_config.NoC_Params):
    num_rows = 1
    num_cols = 3
    rnf_ext_routing_latency = 0


class CHI_RNF(CHI_config.CHI_RNF):
    class NoC_Params(CHI_config.CHI_RNF.NoC_Params):
        router_list = [1]


class CHI_HNF(CHI_config.CHI_HNF):
    class NoC_Params(CHI_config.CHI_HNF.NoC_Params):
        router_list = [0]


class CHI_MN(CHI_config.CHI_MN):
    class NoC_Params(CHI_config.CHI_MN.NoC_Params):
        router_list = [1]


class CHI_SNF_MainMem(CHI_config.CHI_SNF_MainMem):
    class NoC_Params(CHI_config.CHI_SNF_MainMem.NoC_Params):
        router_list = [2]


class CHI_SNF_BootMem(CHI_config.CHI_SNF_BootMem):
    class NoC_Params(CHI_config.CHI_SNF_BootMem.NoC_Params):
        router_list = [2]


class CHI_RNI_DMA(CHI_config.CHI_RNI_DMA):
    class NoC_Params(CHI_config.CHI_RNI_DMA.NoC_Params):
        router_list = [2]


class CHI_RNI_IO(CHI_config.CHI_RNI_IO):
    class NoC_Params(CHI_config.CHI_RNI_IO.NoC_Params):
        router_list = [2]
