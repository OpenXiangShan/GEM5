# Copyright (c) 2026 Beijing Institute of Open Source Chip
# SPDX-License-Identifier: BSD-3-Clause

import m5.objects as objects
from m5.params import Bool, CheckedInt, NULL, String
from m5.util import fatal, warn


_ALGORITHMS = {
    "skia": "SkiaBtbPrefetcher",
    "smartscout": "SmartScoutBtbPrefetcher",
    "boomerang": "BoomerangBtbPrefetcher",
    "divconq": "DivConqBtbPrefetcher",
    "ferret": "FerretBtbPrefetcher",
    "markov": "MarkovBtbPrefetcher",
    "phantom": "PhantomBtbPrefetcher",
}
_CPU_GROUPS = ("cpu", "switch_cpus", "switch_cpus_1", "repeat_switch_cpus")
_TRACE_MODES = ("static_prescan", "online_seen")
_PARAMETER_CHOICES = {
    "skia": {"mode": ("both", "head", "tail")},
    "boomerang": {
        "mode": ("full_probe", "fdip_return"),
        "next_blocks": range(0, 33),
        "max_walk_lines": range(1, 65),
    },
    "markov": {"target_level": ("ubtb", "mbtb")},
}


def apply_fdip_l1i_partition(icache):
    icache.mshrs = 14
    icache.demand_fetch_mshrs = 4
    icache.inst_prefetch_mshrs = 10
    icache.tag_load_read_ports = 4


def addBtbPrefetchOptions(parser):
    parser.add_argument(
        "--btb-prefetcher", default="disabled",
        choices=("disabled", *_ALGORITHMS, *_ALGORITHMS.values()),
        help="BTB prefetch algorithm",
    )
    parser.add_argument(
        "--btb-prefetcher-param", action="append", default=[],
        metavar="KEY=VALUE", help="Override a BTB prefetcher parameter",
    )
    for flag in (
        "btb-predecode-rvc-sync", "phantom-use-real-l2",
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
        ("phantom_use_real_l2", "use_real_l2"),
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
            "btb-predecode-rvc-sync", "phantom-use-real-l2",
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

    is_skia = class_name == _ALGORITHMS["skia"]
    if is_skia and getattr(options, "enable_trace_mode", False):
        fatal("SkiaBtbPrefetcher cannot run in trace mode because "
              "trace fetch does not provide FTQ FDIP line events")

    buses = getattr(system, "tol2bus_list", ())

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
            if final and is_skia:
                if bool(getattr(cpu, "enableTraceMode", False)):
                    fatal("SkiaBtbPrefetcher cannot run in trace mode because "
                          "trace fetch does not provide FTQ FDIP line events")
                engine = getattr(icache, "prefetcher", NULL)
                if (
                    not isinstance(engine, objects.FDIPPrefetcher) or
                    not bool(engine.enable_fdip_ftq) or
                    int(engine.lookahead_entries) <= 0 or
                    int(engine.queue_size) < 2 or
                    int(engine.max_prefetch_requests_with_pending_translation)
                    <= 0
                ):
                    fatal("SkiaBtbPrefetcher requires FTQ-driven FDIP "
                          "with queue_size >= 2 and nonzero lookahead and "
                          "pending translation capacity (--enable-fdip)")
            if not first_bpu_visit:
                continue
            seen.add(id(bpu))
            if (
                final and class_name == _ALGORITHMS["boomerang"]
                and str(plugin.mode) == "fdip_return"
                and not getattr(options, "enable_fdip", False)
                and getattr(options, "l1i_hwp_type", None) != "FDIPPrefetcher"
            ):
                warn("Boomerang fdip_return has no FDIP return events. "
                     "Enable FDIP with --enable-fdip.")
            real_l2 = (
                class_name == _ALGORITHMS["phantom"]
                and bool(plugin.use_real_l2)
            )
            if final and real_l2 and (
                not getattr(options, "l2cache", False) or not buses
            ):
                fatal("Phantom real L2 requires --l2cache and a private L2 bus")
            if final and real_l2 and not len(plugin.l2_port):
                if index >= len(buses):
                    fatal("Phantom real L2 requires a bus for CPU %d", index)
                plugin.l2_port = buses[index].cpu_side_ports

    if final and not seen:
        fatal("%s requires an O3 CPU with DecoupledBPUWithBTB", class_name)
