# Copyright (c) 2026 Beijing Institute of Open Source Chip
# SPDX-License-Identifier: BSD-3-Clause

import m5.objects as objects
from m5.params import Bool, CheckedInt, NULL, String
from m5.util import fatal


_ALGORITHMS = {}
_CPU_GROUPS = ("cpu", "switch_cpus", "switch_cpus_1", "repeat_switch_cpus")
_TRACE_MODES = ("static_prescan", "online_seen")
_PARAMETER_CHOICES = {}


def apply_fdip_l1i_partition(icache):
    icache.mshrs = 14
    icache.demand_fetch_mshrs = 4
    icache.inst_prefetch_mshrs = 10
    icache.tag_load_read_ports = 4


def addBtbPrefetchOptions(parser):
    parser.add_argument(
        "--btb-prefetcher", default="disabled",
        choices=("disabled", *_ALGORITHMS, *_ALGORITHMS.values()),
        help="BTB prefetcher",
    )
    parser.add_argument(
        "--btb-prefetcher-param", action="append", default=[],
        metavar="KEY=VALUE", help="Override a BTB prefetcher parameter",
    )
    for flag in (
        "btb-predecode-rvc-sync",
        "btb-prefetcher-l1i-partition",
    ):
        group = parser.add_mutually_exclusive_group()
        dest = flag.replace("-", "_")
        group.add_argument("--" + flag, action="store_true", default=None)
        group.add_argument("--no-" + flag, action="store_false", dest=dest,
                           default=None)
    parser.add_argument("--btb-predecode-trace-mode", choices=_TRACE_MODES,
                        default=None)


def _prefetcher_parameters(options, cls, algorithm):
    overrides = {}
    choices = {
        "trace_predecode_mode": _TRACE_MODES,
        **_PARAMETER_CHOICES.get(algorithm, {}),
    }
    for option, key in (
        ("btb_predecode_rvc_sync", "predecode_rvc_sync"),
        ("btb_predecode_trace_mode", "trace_predecode_mode"),
    ):
        value = getattr(options, option, None)
        if value is not None:
            overrides[key] = value

    for override in getattr(options, "btb_prefetcher_param", ()):
        key, separator, raw = override.partition("=")
        if not separator or key not in cls._params:
            fatal("Invalid parameter %r for %s", override, cls.__name__)
        param = cls._params[key]
        try:
            if issubclass(param.ptype, Bool):
                value = raw.lower()
                if value not in ("true", "false", "1", "0"):
                    raise ValueError("expected true, false, 1 or 0")
                value = value in ("true", "1")
            elif issubclass(param.ptype, CheckedInt):
                try:
                    value = int(raw, 0)
                except ValueError:
                    value = int(raw, 10)
            elif issubclass(param.ptype, String):
                value = raw
            else:
                raise TypeError("expected a boolean, integer or string")
            allowed = choices.get(key)
            if allowed is not None and value not in allowed:
                if isinstance(allowed, range):
                    raise ValueError(f"expected [{allowed[0]}, {allowed[-1]}]")
                raise ValueError(f"expected one of {', '.join(allowed)}")
            overrides[key] = param.convert(value)
        except (TypeError, ValueError) as error:
            fatal("Invalid parameter %r for %s (%s)",
                  override, cls.__name__, error)

    for key in overrides:
        if key not in cls._params:
            fatal("Parameter %s does not apply to %s", key, cls.__name__)
    return overrides


def _validate_active_requirements(options, class_name):
    l1i_type = getattr(options, "l1i_hwp_type", None)
    if getattr(options, "no_pf", False) or l1i_type not in (
        None, "FDIPPrefetcher"
    ):
        fatal("%s requires an FDIP-capable L1I prefetcher", class_name)
    if (
        not getattr(options, "caches", False) or
        getattr(options, "ruby", False)
    ):
        fatal("%s requires a classic L1 instruction cache", class_name)


def _configure_l1i(options, cpu, icache, needs_active):
    engine = getattr(icache, "prefetcher", NULL)
    if not isinstance(engine, objects.FDIPPrefetcher):
        if not needs_active:
            return
        if icache is NULL:
            fatal("Active BTB prefetch requires a classic L1I cache")
        engine = objects.FDIPPrefetcher(
            enable_fdip_ftq=False,
            drop_stale_refill=getattr(options, "fdip_drop_stale_refill", True),
        )
        icache.prefetcher = engine
        partition = getattr(options, "btb_prefetcher_l1i_partition", None)
        if partition is not False:
            apply_fdip_l1i_partition(icache)

    if getattr(cpu, "_fdip_prefetcher", None) is not engine:
        cpu.add_fdip_prefetcher(engine)
    if not engine._tlbs:
        # regProbeListeners wires addTLB after C++ objects are created.
        engine.registerTLB(cpu.mmu.itb, functional=cpu.mmu.functional)


def _configure_switch_cpus(system):
    for index, initial in enumerate(system.cpu):
        l1d_prefetcher = getattr(initial, "_switch_l1d_prefetcher", None)
        if l1d_prefetcher is None:
            continue
        for group in _CPU_GROUPS[1:]:
            cpus = getattr(system, group, ())
            if index >= len(cpus):
                continue
            cpu = cpus[index]
            if isinstance(cpu, objects.BaseO3CPU) and not cpu._downstream_pf:
                cpu.add_pf_downstream(l1d_prefetcher)


def configure_btb_prefetcher(options, system, *, final=False):
    """Call again after root.apply_config(...) to honor parameter overrides."""
    requested = getattr(options, "btb_prefetcher", "disabled")
    if requested == "disabled":
        if getattr(options, "btb_prefetcher_param", ()):
            fatal("--btb-prefetcher-param requires an enabled BTB prefetcher")
        for flag in (
            "btb-predecode-rvc-sync",
            "btb-predecode-trace-mode", "btb-prefetcher-l1i-partition",
        ):
            if getattr(options, flag.replace("-", "_"), None) is not None:
                fatal("--%s requires an enabled BTB prefetcher", flag)
        return
    if final:
        _configure_switch_cpus(system)

    class_name = _ALGORITHMS.get(requested, requested)
    cls = getattr(objects, class_name, None)
    if class_name not in _ALGORITHMS.values() or cls is None:
        fatal("Unavailable BTB prefetcher %s", requested)
    algorithm = next(
        key for key, name in _ALGORITHMS.items() if name == class_name
    )
    params = _prefetcher_parameters(options, cls, algorithm)

    seen = set()
    for group in _CPU_GROUPS:
        for index, cpu in enumerate(getattr(system, group, ())):
            if not isinstance(cpu, objects.BaseO3CPU):
                continue
            bpu = cpu.branchPred
            if not isinstance(bpu, objects.DecoupledBPUWithBTB):
                if final:
                    fatal("%s requires --bp-type=DecoupledBPUWithBTB",
                          class_name)
                continue

            first_bpu_visit = id(bpu) not in seen
            if first_bpu_visit:
                if bpu.btbPrefetcher is NULL:
                    bpu.btbPrefetcher = cls(**params)
                elif not isinstance(bpu.btbPrefetcher, cls):
                    fatal("Conflicting BTB prefetcher on %s", bpu.path())
            plugin = bpu.btbPrefetcher

            cpu_needs_active = plugin.needs_active_l1i()
            if cpu_needs_active:
                _validate_active_requirements(options, class_name)

            # Switching CPUs take over the initial CPU's cache ports.
            icache = getattr(system.cpu[index], "icache", NULL)
            _configure_l1i(options, cpu, icache, cpu_needs_active)
            seen.add(id(bpu))

    if final and not seen:
        fatal("%s requires an O3 CPU with DecoupledBPUWithBTB", class_name)
