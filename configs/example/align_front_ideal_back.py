"""KMHv3 through Decode with the Ideal KMHv3 backend and shared caches.

PairTAGE, 2 Taken, and TwoFetch keep their KMHv3 defaults. Use --param
for A/B runs without changing the backend or memory hierarchy.
"""

from m5.objects import Root
from m5.util import addToPath

addToPath("../")
addToPath("../../")

from common import Simulation
from common.xiangshan import build_xiangshan_system, xiangshan_system_init
from idealkmhv3 import setKmhV3IdealBackendParams, setKmhV3IdealSystemDefaults
from kmhv3 import setKmhV3FrontendParams
from util.solver.runtime.integration import maybe_handle_solver_runtime


if __name__ == "__m5_main__":
    args = xiangshan_system_init()
    assert not args.external_memory_system

    setKmhV3IdealSystemDefaults(args)
    system = build_xiangshan_system(args)
    setKmhV3FrontendParams(args, system)
    setKmhV3IdealBackendParams(args, system)

    root = Root(full_system=True, system=system)
    if not maybe_handle_solver_runtime(root, args):
        Simulation.run_vanilla(args, root, system, None)
