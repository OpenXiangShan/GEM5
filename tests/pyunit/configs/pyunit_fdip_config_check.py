import argparse
import contextlib
import importlib
import io
from pathlib import Path
import runpy
import sys
import types
import unittest
from unittest.mock import patch


REPO_ROOT = Path(__file__).resolve().parents[3]
CONFIGS_DIR = REPO_ROOT / "configs"


class _DummySimObjectClass:
    abstract = False

    def __init__(self, **kwargs):
        self.attrs = kwargs
        for k, v in kwargs.items():
            setattr(self, k, v)


class _DummyBasePrefetcher(_DummySimObjectClass):
    abstract = True

    def registerTLB(self, *args):
        self.registered_tlb = args


class _DummyFDIPPrefetcher(_DummyBasePrefetcher):
    abstract = False


class _DummyTaggedPrefetcher(_DummyBasePrefetcher):
    abstract = False


class _DummyQueuedPrefetcher(_DummyBasePrefetcher):
    abstract = True


class _DummyMultiPrefetcher(_DummyBasePrefetcher):
    abstract = False


class _DummyXSCompositePrefetcher(_DummyBasePrefetcher):
    abstract = False


class _DummyL2CompositeWithWorkerPrefetcher(_DummyBasePrefetcher):
    abstract = False


class _DummyPrefetcherForwarder(_DummyBasePrefetcher):
    abstract = False


class _DummyWorkerPrefetcher(_DummyBasePrefetcher):
    abstract = False


class _DummyLLDPrefetcher(_DummyBasePrefetcher):
    abstract = False


class _DummyBranchPredictor(_DummySimObjectClass):
    abstract = True


class _DummyDecoupledBPUWithBTB(_DummyBranchPredictor):
    abstract = False


class _DummyBaseCPU(_DummySimObjectClass):
    abstract = True


class _DummyRiscvO3CPU(_DummyBaseCPU):
    abstract = False


class _DummyProxy:
    def __getattr__(self, name):
        return _DummyProxy()


_NULL = object()


class _DummyBaseCache(_DummySimObjectClass):
    prefetcher = _NULL
    mshrs = 4
    demand_fetch_mshrs = 0
    inst_prefetch_mshrs = 0
    tag_load_read_ports = 3
    assoc = 4
    size = "64kB"


class _DummyCache(_DummyBaseCache):
    pass


class _DummyL1ICache(_DummyBaseCache):
    def __init__(self, **kwargs):
        super().__init__(**kwargs)
        self.mshrs = 4
        self.demand_fetch_mshrs = 0
        self.inst_prefetch_mshrs = 0
        self.tag_load_read_ports = 3
        if "prefetcher" not in kwargs:
            self.prefetcher = _NULL


class _DummyL1DCache(_DummyBaseCache):
    def __init__(self, **kwargs):
        super().__init__(**kwargs)
        if "prefetcher" not in kwargs:
            self.prefetcher = _NULL


class _DummyL2Cache(_DummyBaseCache):
    def __init__(self, **kwargs):
        super().__init__(**kwargs)
        self.mshrs = 64
        self.size = 2 * 1024 * 1024
        self.assoc = 8
        self.tags = types.SimpleNamespace(
            indexing_policy=types.SimpleNamespace()
        )
        self.replacement_policy = None
        if "prefetcher" not in kwargs:
            self.prefetcher = _NULL


class _DummyL3Cache(_DummyBaseCache):
    def __init__(self, **kwargs):
        super().__init__(**kwargs)
        if "prefetcher" not in kwargs:
            self.prefetcher = _NULL


class _DummyL2CacheWrapper(_DummySimObjectClass):
    def __init__(self, **kwargs):
        super().__init__(**kwargs)
        self.prefetcher = _NULL

    def addCacheAccessor(self, *args):
        pass

    def addSliceAccessor(self, *args):
        pass


class _DummyL2CacheSlice(_DummySimObjectClass):
    def setCacheAccessor(self, *args):
        pass


def _build_stub_modules():
    m5_mod = types.ModuleType("m5")
    m5_mod.__path__ = []
    m5_mod.MaxTick = 2**64 - 1

    defines_mod = types.ModuleType("m5.defines")
    defines_mod.buildEnv = {"TARGET_ISA": "riscv", "PROTOCOL": "CHI"}
    m5_mod.defines = defines_mod

    util_mod = types.ModuleType("m5.util")
    util_mod.__path__ = []
    util_mod.addToPath = lambda p: None

    def _fatal(msg):
        raise RuntimeError(msg)

    util_mod.fatal = _fatal
    util_mod.warn = lambda msg: None
    convert_mod = types.ModuleType("m5.util.convert")
    convert_mod.toMemorySize = lambda s: 65536
    util_mod.convert = convert_mod
    m5_mod.util = util_mod
    m5_mod.fatal = _fatal
    m5_mod.warn = util_mod.warn

    fdthelper_mod = types.ModuleType("m5.util.fdthelper")
    util_mod.fdthelper = fdthelper_mod

    internal_mod = types.ModuleType("m5.internal")
    internal_mod.__path__ = []
    params_mod = types.ModuleType("m5.internal.params")
    params_mod.enum_AddrMap = type(
        "enum_AddrMap", (), {"__members__": {}}
    )
    internal_mod.params = params_mod
    m5_mod.internal = internal_mod

    class _DynamicObjectsMod(types.ModuleType):
        def __getattr__(self, name):
            if name.startswith("__"):
                raise AttributeError(name)
            return _DummySimObjectClass

    objects_mod = _DynamicObjectsMod("m5.objects")
    objects_mod.__path__ = []
    m5_mod.objects = objects_mod
    objects_mod.NULL = _NULL
    objects_mod.Parent = _DummyProxy()
    objects_mod.Cache = _DummyCache
    objects_mod.TreePLRURP = _DummySimObjectClass
    objects_mod.MMRUWpu = _DummySimObjectClass
    objects_mod.VIPTSetAssoc = _DummySimObjectClass
    objects_mod.VIPTSetAssociative = _DummySimObjectClass
    objects_mod.UTagWpu = _DummySimObjectClass
    objects_mod.BasePrefetcher = _DummyBasePrefetcher
    objects_mod.QueuedPrefetcher = _DummyQueuedPrefetcher
    objects_mod.MultiPrefetcher = _DummyMultiPrefetcher
    objects_mod.FDIPPrefetcher = _DummyFDIPPrefetcher
    objects_mod.TaggedPrefetcher = _DummyTaggedPrefetcher
    objects_mod.XSCompositePrefetcher = _DummyXSCompositePrefetcher
    objects_mod.L2CompositeWithWorkerPrefetcher = (
        _DummyL2CompositeWithWorkerPrefetcher
    )
    objects_mod.PrefetcherForwarder = _DummyPrefetcherForwarder
    objects_mod.WorkerPrefetcher = _DummyWorkerPrefetcher
    objects_mod.LLDPrefetcher = _DummyLLDPrefetcher
    objects_mod.BranchPredictor = _DummyBranchPredictor
    objects_mod.DecoupledBPUWithBTB = _DummyDecoupledBPUWithBTB
    objects_mod.BaseCPU = _DummyBaseCPU
    objects_mod.DerivO3CPU = _DummyRiscvO3CPU
    objects_mod.RiscvO3CPU = _DummyRiscvO3CPU
    objects_mod.CheckerCPU = type("CheckerCPU", (), {})
    objects_mod.BaseReplacementPolicy = _DummySimObjectClass
    objects_mod.IndirectPredictor = _DummySimObjectClass
    objects_mod.AbstractMemory = _DummySimObjectClass
    objects_mod.Platform = _DummySimObjectClass
    objects_mod.SimpleMemory = _DummySimObjectClass
    objects_mod.DRAMsim3 = _DummySimObjectClass
    objects_mod.L1_ICache = _DummyL1ICache
    objects_mod.L1_DCache = _DummyL1DCache
    objects_mod.L2Cache = _DummyL2Cache
    objects_mod.L3Cache = _DummyL3Cache
    objects_mod.L2CacheWrapper = _DummyL2CacheWrapper
    objects_mod.L2CacheSlice = _DummyL2CacheSlice
    objects_mod.PageTableWalkerCache = _DummyBaseCache
    objects_mod.L1ToL2Bus = _DummySimObjectClass
    objects_mod.L2ToL3Bus = lambda **kw: _DummySimObjectClass(
        response_latency=10, snoop_filter=_DummySimObjectClass(), **kw
    )
    objects_mod.CoherentXBar = _DummySimObjectClass
    objects_mod.SnoopFilter = _DummySimObjectClass
    objects_mod.ExternalSlave = _DummySimObjectClass
    objects_mod.AllMemory = _DummySimObjectClass
    objects_mod.IdeDisk = _DummySimObjectClass
    objects_mod.CowDiskImage = _DummySimObjectClass
    objects_mod.RawDiskImage = _DummySimObjectClass
    objects_mod.BadAddr = _DummySimObjectClass
    objects_mod.Self = _DummyProxy()
    objects_mod.MemChecker = _DummySimObjectClass
    objects_mod.MemCheckerMonitor = _DummySimObjectClass
    objects_mod.PerfRecord = types.SimpleNamespace(vals=["atFetch"])
    objects_mod.Root = _DummySimObjectClass
    objects_mod.KunminghuScheduler = _DummySimObjectClass
    objects_mod.ECoreScheduler = _DummySimObjectClass
    objects_mod.LayerBandwidthConfig = _DummySimObjectClass
    objects_mod.DRRIPRP = _DummySimObjectClass
    objects_mod.XSDRRIPRP = _DummySimObjectClass
    objects_mod.BTBTAGEUpperBound = _DummySimObjectClass
    objects_mod.CompositeValuePredictor = _DummySimObjectClass
    objects_mod.IdealConstantLVP = _DummySimObjectClass
    objects_mod.CVPConfidenceArb = _DummySimObjectClass
    objects_mod.EStride = _DummySimObjectClass
    objects_mod.Scheduler = _DummySimObjectClass
    objects_mod.IssueQue = _DummySimObjectClass
    objects_mod.IssuePort = _DummySimObjectClass
    objects_mod.SpecWakeupChannel = _DummySimObjectClass
    objects_mod.IntRD = lambda *a: 0
    objects_mod.FpRD = lambda *a: 0
    objects_mod.IntWR = lambda *a: 0

    simobj_mod = types.ModuleType("m5.SimObject")
    simobj_mod.SimObject = _DummySimObjectClass
    m5_mod.SimObject = simobj_mod

    params_py_mod = types.ModuleType("m5.params")
    m5_mod.params = params_py_mod

    fu_mod = _DynamicObjectsMod("m5.objects.FuncUnit")
    fu_cfg_mod = _DynamicObjectsMod("m5.objects.FuncUnitConfig")
    fu_sched_mod = _DynamicObjectsMod("m5.objects.FuncScheduler")
    for _name in (
        "AllRegArb", "FP_ALU", "FP_MAC", "FP_MISC", "FP_SLOW",
        "IntALU", "IntBJU", "IntBRU", "IntCvt", "IntDiv", "IntMisc",
        "IntMult", "IssuePort", "IssueQue", "RdWrPort", "ReadPort",
        "SIMD_Unit", "Scheduler", "SpecWakeupChannel", "StoreDataPort",
        "VecFCVT", "VecFDIV", "VecFMAC", "VecIALU", "VecIDIV", "VecIMAC",
        "VecMOVE", "WritePort",
    ):
        setattr(fu_sched_mod, _name, _DummySimObjectClass)
    objects_mod.FuncUnit = fu_mod
    objects_mod.FuncUnitConfig = fu_cfg_mod
    objects_mod.FuncScheduler = fu_sched_mod

    prefetcher_mod = types.ModuleType("m5.objects.Prefetcher")
    prefetcher_mod.XSPhysicalSmallBOP = _DummySimObjectClass
    prefetcher_mod.XSVirtualLargeBOP = _DummySimObjectClass
    objects_mod.Prefetcher = prefetcher_mod

    vp_mod = types.ModuleType("m5.objects.ValuePredictor")
    vp_mod.CompositeValuePredictor = _DummySimObjectClass
    vp_mod.IdealConstantLVP = _DummySimObjectClass
    vp_mod.CVPConfidenceArb = _DummySimObjectClass
    vp_mod.EStride = _DummySimObjectClass
    objects_mod.ValuePredictor = vp_mod

    stub_common = {
        "m5": m5_mod,
        "m5.SimObject": simobj_mod,
        "m5.params": params_py_mod,
        "m5.defines": defines_mod,
        "m5.util": util_mod,
        "m5.util.convert": convert_mod,
        "m5.util.fdthelper": fdthelper_mod,
        "m5.internal": internal_mod,
        "m5.internal.params": params_mod,
        "m5.objects": objects_mod,
        "m5.objects.FuncUnit": fu_mod,
        "m5.objects.FuncUnitConfig": fu_cfg_mod,
        "m5.objects.FuncScheduler": fu_sched_mod,
        "m5.objects.Prefetcher": prefetcher_mod,
        "m5.objects.ValuePredictor": vp_mod,
    }

    ruby_pkg = types.ModuleType("ruby")
    ruby_pkg.__path__ = []
    ruby_mod = types.ModuleType("ruby.Ruby")
    ruby_mod.define_options = lambda p: None
    ruby_pkg.Ruby = ruby_mod

    return stub_common, {
        **stub_common,
        "ruby": ruby_pkg,
        "ruby.Ruby": ruby_mod,
    }


def _import_fresh_common(stub_modules):
    for name in list(sys.modules):
        if name == "common" or name.startswith("common."):
            del sys.modules[name]
    sys.modules.update(stub_modules)
    options_mod = importlib.import_module("common.Options")
    pf_mod = importlib.import_module("common.PrefetcherConfig")
    cache_mod = importlib.import_module("common.CacheConfig")
    xs_mod = importlib.import_module("common.xiangshan")
    return options_mod, pf_mod, cache_mod, xs_mod


class FdipConfigTest(unittest.TestCase):
    def setUp(self):
        self._orig_path = list(sys.path)
        self._orig_modules = dict(sys.modules)
        for p in (str(REPO_ROOT), str(CONFIGS_DIR)):
            if p not in sys.path:
                sys.path.insert(0, p)
        _, self._all_stubs = _build_stub_modules()

        def _restore_sys():
            sys.path[:] = self._orig_path
            sys.modules.clear()
            sys.modules.update(self._orig_modules)

        self.addCleanup(_restore_sys)

    def _parse_options(self, argv):
        with patch.dict(sys.modules, self._all_stubs, clear=False):
            options_mod, pf_mod, cache_mod, _ = _import_fresh_common(
                self._all_stubs
            )
            parser = argparse.ArgumentParser()
            options_mod.addCommonOptions(parser, configure_xiangshan=True)
            options_mod.addXiangshanFSOptions(parser)
            options_mod.addXiangshanTraceOptions(parser)
            args = parser.parse_args(argv)
            return args, pf_mod, cache_mod

    def test_cli_flags_and_escape_hatch(self):
        args, _, _ = self._parse_options(["--generic-rv-cpt=cpt.bin"])
        self.assertIsNone(args.enable_fdip)
        self.assertIsNone(args.l1i_hwp_type)

        args, _, _ = self._parse_options(
            ["--generic-rv-cpt=cpt.bin", "--disable-fdip"]
        )
        self.assertIs(args.enable_fdip, False)

        args, _, _ = self._parse_options(
            ["--generic-rv-cpt=cpt.bin", "--enable-fdip", "--disable-fdip"]
        )
        self.assertIs(args.enable_fdip, False)

        args, _, _ = self._parse_options(
            ["--generic-rv-cpt=cpt.bin", "--disable-fdip", "--enable-fdip"]
        )
        self.assertIs(args.enable_fdip, True)

        args, _, _ = self._parse_options(
            ["--generic-rv-cpt=cpt.bin", "--l1i-hwp-type=None"]
        )
        self.assertEqual(args.l1i_hwp_type, "None")

    def test_policy_and_conflict_validation(self):
        # Default policy enables FDIP when not overridden
        args, pf_mod, _ = self._parse_options(["--generic-rv-cpt=cpt.bin"])
        self.assertTrue(pf_mod.apply_default_fdip_policy(args))
        self.assertIs(args.enable_fdip, True)
        args.caches = True
        self.assertTrue(pf_mod.validate_fdip_options(args, require_caches=True))

        # --disable-fdip keeps FDIP off
        args, pf_mod, _ = self._parse_options(
            ["--generic-rv-cpt=cpt.bin", "--disable-fdip"]
        )
        self.assertFalse(pf_mod.apply_default_fdip_policy(args))
        self.assertIs(args.enable_fdip, False)
        self.assertFalse(pf_mod.validate_fdip_options(args))

        # --no-pf prevents auto-enabling FDIP without raising an error
        args, pf_mod, _ = self._parse_options(
            ["--generic-rv-cpt=cpt.bin", "--no-pf"]
        )
        self.assertFalse(pf_mod.apply_default_fdip_policy(args))
        self.assertFalse(pf_mod.validate_fdip_options(args))

        # Explicit --enable-fdip + --no-pf is rejected
        args, pf_mod, _ = self._parse_options(
            ["--generic-rv-cpt=cpt.bin", "--enable-fdip", "--no-pf"]
        )
        with self.assertRaisesRegex(RuntimeError, "--no-pf"):
            pf_mod.validate_fdip_options(args, error_fn=self._raise_err)

        # --l1i-hwp-type=None prevents auto-enable and maps to NULL
        args, pf_mod, _ = self._parse_options(
            ["--generic-rv-cpt=cpt.bin", "--l1i-hwp-type=None"]
        )
        self.assertFalse(pf_mod.apply_default_fdip_policy(args))
        self.assertFalse(pf_mod.validate_fdip_options(args))
        self.assertIs(pf_mod._get_hwp("None"), _NULL)

        # Explicit --enable-fdip + --l1i-hwp-type=None is rejected
        args, pf_mod, _ = self._parse_options(
            ["--generic-rv-cpt=cpt.bin", "--enable-fdip",
             "--l1i-hwp-type=None"]
        )
        with self.assertRaisesRegex(RuntimeError, "conflicts"):
            pf_mod.validate_fdip_options(args, error_fn=self._raise_err)

        # Explicit --l1i-hwp-type=TaggedPrefetcher suppresses default FDIP
        args, pf_mod, _ = self._parse_options(
            ["--generic-rv-cpt=cpt.bin",
             "--l1i-hwp-type=TaggedPrefetcher"]
        )
        self.assertFalse(pf_mod.apply_default_fdip_policy(args))
        self.assertFalse(pf_mod.validate_fdip_options(args))

        # Explicit --disable-fdip + --l1i-hwp-type=FDIPPrefetcher conflicts
        args, pf_mod, _ = self._parse_options(
            ["--generic-rv-cpt=cpt.bin", "--disable-fdip",
             "--l1i-hwp-type=FDIPPrefetcher"]
        )
        with self.assertRaisesRegex(RuntimeError, "--disable-fdip conflicts"):
            pf_mod.validate_fdip_options(args, error_fn=self._raise_err)

        # Ruby suppresses default FDIP, while explicit --enable-fdip + ruby errors
        args, pf_mod, _ = self._parse_options(["--generic-rv-cpt=cpt.bin"])
        args.ruby = True
        self.assertFalse(pf_mod.apply_default_fdip_policy(args))
        args.enable_fdip = True
        with self.assertRaisesRegex(RuntimeError, "--ruby"):
            pf_mod.validate_fdip_options(args, error_fn=self._raise_err)

    @staticmethod
    def _raise_err(msg):
        raise RuntimeError(msg)

    def test_cache_config_wiring_enabled_vs_disabled(self):
        def _run_cache_config(argv):
            args, pf_mod, cache_mod = self._parse_options(argv)
            pf_mod.apply_default_fdip_policy(args)
            args.caches = True
            args.l2cache = False
            args.l3cache = False
            args.num_cpus = 1
            args.cpu_type = "DerivO3CPU"
            args.bp_type = "DecoupledBPUWithBTB"
            args.external_memory_system = False
            args.memchecker = False
            args.ideal_cache = False
            args.kmh_align = True
            args.l1_to_l2_pf_hint = False
            args.l2_to_l3_pf_hint = False

            added_fdip = []
            cpu = types.SimpleNamespace(
                mmu=types.SimpleNamespace(
                    itb=object(), dtb=object(), functional=True, ptb=_NULL
                ),
                branchPred=_DummyDecoupledBPUWithBTB(),
                add_fdip_prefetcher=lambda p: added_fdip.append(p),
                add_pf_downstream=lambda p: None,
                createInterruptController=lambda: None,
                connectBus=lambda *a: None,
            )

            def _attach_l1(ic, dc, *rest):
                cpu.icache = ic
                cpu.dcache = dc

            cpu.addPrivateSplitL1Caches = _attach_l1
            system = types.SimpleNamespace(
                cpu=[cpu],
                l2_wrappers=[types.SimpleNamespace(prefetcher=_NULL)],
                membus=types.SimpleNamespace(cpu_side_ports=object()),
                cpu_clk_domain=object(),
            )
            cache_mod.config_cache(args, system)
            return cpu.icache, added_fdip

        icache_on, added_on = _run_cache_config(["--generic-rv-cpt=cpt.bin"])
        self.assertIsInstance(icache_on.prefetcher, _DummyFDIPPrefetcher)
        self.assertEqual(icache_on.mshrs, 14)
        self.assertEqual(icache_on.demand_fetch_mshrs, 4)
        self.assertEqual(icache_on.inst_prefetch_mshrs, 10)
        self.assertEqual(icache_on.tag_load_read_ports, 4)
        self.assertEqual(len(added_on), 1)

        for off_flag in (
            "--disable-fdip", "--no-pf", "--l1i-hwp-type=None",
            "--l1i-hwp-type=TaggedPrefetcher",
        ):
            with self.subTest(off_flag=off_flag):
                icache_off, added_off = _run_cache_config(
                    ["--generic-rv-cpt=cpt.bin", off_flag]
                )
                if off_flag == "--l1i-hwp-type=TaggedPrefetcher":
                    self.assertIsInstance(
                        icache_off.prefetcher, _DummyTaggedPrefetcher
                    )
                else:
                    self.assertIs(icache_off.prefetcher, _NULL)
                self.assertEqual(icache_off.mshrs, 4)
                self.assertEqual(added_off, [])

    def _run_example_config(self, rel_path, argv):
        captured = {}
        with patch.dict(sys.modules, self._all_stubs, clear=False):
            _, _, _, xs_mod = _import_fresh_common(self._all_stubs)
            sim_mod = importlib.import_module("common.Simulation")
            solver_mod = types.ModuleType("util.solver.runtime.integration")
            solver_mod.maybe_handle_solver_runtime = lambda root, args: False
            sys.modules["util.solver.runtime.integration"] = solver_mod

            example_dir = str(CONFIGS_DIR / "example")
            if example_dir not in sys.path:
                sys.path.insert(0, example_dir)

            def _fake_build(args):
                captured["args"] = args
                return types.SimpleNamespace(cpu=[])

            with patch.object(
                xs_mod, "build_xiangshan_system", side_effect=_fake_build
            ), patch.object(
                sim_mod, "setMemClass", return_value=object()
            ), patch.object(
                sim_mod, "run_vanilla", return_value=None
            ), patch.object(
                sys, "argv", [str(CONFIGS_DIR / rel_path)] + argv
            ):
                ns = runpy.run_path(
                    str(CONFIGS_DIR / rel_path),
                    init_globals={},
                    run_name="__m5_main__",
                )
        return captured["args"], ns

    def test_example_configs_fdip_defaults(self):
        # kmhv3.py defaults FDIP ON (checkpoint and trace mode)
        args, _ = self._run_example_config(
            "example/kmhv3.py", ["--generic-rv-cpt=cpt.bin"]
        )
        self.assertIs(args.enable_fdip, True)

        args, _ = self._run_example_config(
            "example/kmhv3.py",
            ["--generic-rv-cpt=cpt.bin", "--enable-trace-mode"],
        )
        self.assertIs(args.enable_fdip, True)

        for off_flag in (
            "--disable-fdip", "--no-pf", "--l1i-hwp-type=None",
            "--l1i-hwp-type=TaggedPrefetcher", "--ruby",
        ):
            with self.subTest(script="kmhv3.py", off_flag=off_flag):
                args, _ = self._run_example_config(
                    "example/kmhv3.py", ["--generic-rv-cpt=cpt.bin", off_flag]
                )
                self.assertNotEqual(args.enable_fdip, True)

        for conflict_argv in (
            ["--generic-rv-cpt=cpt.bin", "--no-pf", "--enable-fdip"],
            ["--generic-rv-cpt=cpt.bin", "--disable-fdip",
             "--l1i-hwp-type=FDIPPrefetcher"],
            ["--generic-rv-cpt=cpt.bin", "--enable-fdip",
             "--l1i-hwp-type=None"],
            ["--generic-rv-cpt=cpt.bin", "--ruby", "--enable-fdip"],
        ):
            with self.subTest(conflict_argv=conflict_argv):
                with contextlib.redirect_stderr(io.StringIO()):
                    with self.assertRaises(SystemExit):
                        self._run_example_config(
                            "example/kmhv3.py", conflict_argv
                        )

        # smt_idealkmhv3.py defaults FDIP ON (matching 947-run SMT eval)
        args, _ = self._run_example_config(
            "example/smt_idealkmhv3.py", ["--generic-rv-cpt=cpt.bin"]
        )
        self.assertIs(args.enable_fdip, True)
        self.assertTrue(args.smt)

        for off_flag in (
            "--disable-fdip", "--no-pf", "--l1i-hwp-type=None", "--ruby"
        ):
            with self.subTest(script="smt_idealkmhv3.py", off_flag=off_flag):
                args, _ = self._run_example_config(
                    "example/smt_idealkmhv3.py",
                    ["--generic-rv-cpt=cpt.bin", off_flag],
                )
                self.assertNotEqual(args.enable_fdip, True)

        # idealkmhv3.py stays default OFF unless --enable-fdip is requested
        args, _ = self._run_example_config(
            "example/idealkmhv3.py", ["--generic-rv-cpt=cpt.bin"]
        )
        self.assertIsNone(args.enable_fdip)

        args, _ = self._run_example_config(
            "example/idealkmhv3.py",
            ["--generic-rv-cpt=cpt.bin", "--enable-fdip"],
        )
        self.assertIs(args.enable_fdip, True)


if __name__ == "__main__":
    unittest.main()
elif __name__ == "__m5_main__":
    res = unittest.TextTestRunner(verbosity=2).run(
        unittest.defaultTestLoader.loadTestsFromTestCase(FdipConfigTest)
    )
    sys.exit(0 if res.wasSuccessful() else 1)
