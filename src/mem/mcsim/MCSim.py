# SPDX-License-Identifier: BSD-3-Clause

from m5.objects.AbstractMemory import AbstractMemory
from m5.params import Param, ResponsePort


class MCSim(AbstractMemory):
    type = "MCSim"
    cxx_header = "mem/mcsim/mcsim.hh"
    cxx_class = "gem5::memory::MCSim"

    port = ResponsePort("Memory request port")
    cpu_freq_mhz = Param.Unsigned(3000, "MCSim front-end clock in MHz")
    queue_size = Param.Unsigned(64, "Maximum pending packets and responses")
    atomic_latency = Param.Latency("50ns", "Latency in gem5 atomic mode")
