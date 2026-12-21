"""Run a performance profile and publish its verified scoring inputs."""
import argparse
from dataclasses import replace
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys

from .perf_archive import ARCHIVES, create_archive, verify_results
from .benchmarks import (
    CHECKPOINT_MODES,
    GAP_MAX_INSTS,
    GAP_WARMUP,
    resolve_benchmark,
    workloads,
)
from .gap_refs import archive_gap_refs, resolve_gap_refs
from .hosts import parse_server_list
from .legacy_ref import legacy_ref
from .runner import (
    CHECKPOINT_ENV,
    Job,
    RunnerConfig,
    cancellation_signals,
    run_jobs,
    simulation_env,
)

# Guest RAM (GiB) -> host budget per gem5 process including DiffTest.
GAP_HOST_GIB = {4: 7, 8: 12}
GAP_MAX_JOBS_PER_NODE = 16
GAP_SERVERS = "node004-node009,node020-node028,node036-node040"


def runner_config(args, profile):
    if min(args.distributed_jobs_per_server, args.local_jobs) < 1:
        raise ValueError("parallelism must be positive")
    servers = args.distributed_servers.strip()
    slots = args.distributed_jobs_per_server
    if profile.mode == "gap":
        if servers in ("", "default"):
            servers = GAP_SERVERS
        elif not set(parse_server_list(servers)).issubset(
            parse_server_list(GAP_SERVERS)
        ):
            raise ValueError(f"GAP servers must be within {GAP_SERVERS}")
        return RunnerConfig(
            servers=servers,
            jobs_per_server=min(slots, GAP_MAX_JOBS_PER_NODE),
            # Start with any idle physical core and grow up to the cap.
            require_idle_cpus=1,
        )
    return RunnerConfig(
        servers=servers,
        jobs_per_server=slots if servers else args.local_jobs,
        probe_interval=0,
    )


def run(args):
    repo = args.repo.resolve()
    profile = resolve_benchmark(
        args.benchmark_type, args.checkpoint_path, args.json_path
    )
    is_gap = profile.mode == "gap"
    config = runner_config(args, profile)
    if args.workload_list:
        if is_gap:
            raise ValueError("GAP requires the profile's own point list")
        profile = replace(profile, listing=args.workload_list)
    selected = list(workloads(profile, args.specific_benchmarks))
    cmd, extra, env, ref = prepare_command(repo, profile, args)
    if args.report_simulator_speed:
        # The last argument is the gem5 configuration script.
        cmd.insert(-1, str(Path(__file__).resolve().with_name("perf_stat.py")))
    slots = config.jobs_per_server
    guests = {}
    refs = {}
    if is_gap:
        weights = json.loads(profile.weights.read_text())
        for w in selected:
            key = w.name.rsplit("_", 1)[0]
            guest = weights[key].get("guest_ram_gib")
            if type(guest) is not int or guest not in GAP_HOST_GIB:
                raise ValueError(f"Invalid guest_ram_gib for {key}: {guest}")
            guests[w.name] = guest
        refs, cow = resolve_gap_refs(repo, set(guests.values()), ref, args.gcbv_ref_so)
        if cow:
            extra.append("--enable-mem-dedup")
        # A mixed run has no single reference. Retain a manifest per size.
        unique = set(refs.values())
        ref = next(iter(unique)) if len(unique) == 1 else None

    def job_spec(w):
        options = w.arguments(profile.trace_format)
        if not is_gap:
            return cmd + options + extra, env, 0
        guest = guests[w.name]
        options += [
            f"--mem-size={guest}GB",
            f"--warmup-insts-no-switch={GAP_WARMUP}",
            f"--maxinsts={GAP_MAX_INSTS}",
        ]
        job_env = dict(env, GCBV_REF_SO=str(refs[guest]))
        return cmd + extra + options, job_env, GAP_HOST_GIB[guest]

    nodes = config.names()
    if args.dry_run:
        print(
            f"{profile.benchmark_type}: {len(selected)} workloads; hosts={','.join(nodes)}"
        )
        examples = {}
        for w in selected:
            examples.setdefault(guests.get(w.name), w)
        for guest, example in examples.items():
            command, job_env, host_gib = job_spec(example)
            if is_gap:
                print(
                    f"Max jobs/node={slots}, host budget={host_gib} GiB, "
                    f"guest={guest} GiB, REF={job_env['GCBV_REF_SO']}"
                )
            print(shlex.join(command))
        return 0

    directory = create_archive(
        args, repo, profile, selected, extra, ref, nodes
    )
    if is_gap:
        archive_gap_refs(directory, refs)
    jobs = []
    for w in selected:
        command, job_env, host_gib = job_spec(w)
        jobs.append(
            Job(
                "",
                w.name,
                w.image,
                directory / "spec_all" / w.name,
                command,
                job_env,
                host_memory_gib=host_gib,
            )
        )
    config = replace(
        config,
        ssh_options=(
            "StrictHostKeyChecking=accept-new",
            f"UserKnownHostsFile={directory}/known_hosts",
            "ConnectTimeout=10",
        ),
    )
    with cancellation_signals() as event, (directory / "launcher.log").open(
        "w", buffering=1
    ) as launcher:

        def log(line):
            print(line, flush=True)
            print(line, file=launcher)

        results = run_jobs(
            jobs,
            config,
            slots * len(nodes),
            fallback_to_local=0 if is_gap else args.local_jobs,
            cancelled=event.is_set,
            log=log,
        )
    if event.is_set():
        return 130
    return verify_results(
        directory, results, profile.trace_format, args.check_result
    )


def prepare_command(repo, profile, args):
    config = Path(args.config_path)
    if config.is_absolute() or ".." in config.parts or config.suffix != ".py":
        raise ValueError(f"expected repo-relative Python config: {config}")
    config = repo / config
    if not config.is_file():
        raise FileNotFoundError(config)
    extra = [
        a.replace("${GEM5_HOME}", str(repo)).replace("$GEM5_HOME", str(repo))
        for a in shlex.split(args.extra_args)
    ]
    smt = (
        profile.mode == "smt"
        or config.name == "smt_idealkmhv3.py"
        or "--smt" in extra
    )
    if profile.mode == "gap":
        fixed = {
            "--mem-size",
            "--num-cpus",
            "--smt",
            "--enable-mem-dedup",
            "--generic-rv-cpt",
            "--maxinsts",
            "--warmup-insts",
            "--warmup-insts-no-switch",
            "--disable-difftest",
            "--difftest-ref-so",
            "--enable-trace-mode",
        }
        if smt or any(
            a.startswith(("-I", "-n", "-W")) or a.split("=", 1)[0] in fixed
            for a in extra
        ):
            raise ValueError("GAP requires fixed single-core replay settings")
    ruby = "--ruby" in extra
    for flag, enabled, supported in (
        ("--enable-dip", args.enable_dip, not smt and not ruby),
        ("--enable-tea", args.enable_tea, not ruby),
        ("--enable-bpu-profiler", args.enable_bpu_profiler, True),
    ):
        if not enabled or flag in extra:
            continue
        if supported:
            extra.append(flag)
        else:
            reason = "Ruby" if ruby else "SMT"
            print(f"::warning::Skipping {flag} for {reason}", file=sys.stderr)

    env = simulation_env()
    env.update(GEM5_HOME=str(repo), GEM5_BUILD_TYPE=args.build_type)
    for key in CHECKPOINT_ENV:
        env.pop(key, None)
    binary = repo / "build/RISCV" / f"gem5.{args.build_type}"
    cmd = [str(binary)]
    if profile.trace_format:
        cmd.extend(["--outdir=.", "--stats-file=stats.txt"])
        return cmd + [str(config)], extra, env, None
    mode_name = profile.mode
    if config.name == "smt_idealkmhv3.py":
        if mode_name in ("h", "single-32g"):
            raise ValueError(
                f"{profile.benchmark_type} requires a single-thread configuration"
            )
        mode_name = "smt"
    mode = CHECKPOINT_MODES[mode_name]
    custom_ref = mode.ref_env == "GCBV_REF_SO" and args.gcbv_ref_so
    if custom_ref:
        ref = Path(args.gcbv_ref_so)
    elif mode_name == "gap" and not (repo / "util/nemu_ref/resolve.py").is_file():
        ref = legacy_ref()
        print("Using the legacy GAP REF without COW", flush=True)
    elif isinstance(mode.reference, Path):
        ref = mode.reference
    else:
        resolver = repo / "util/nemu_ref/resolve.py"
        output = subprocess.check_output(
            [sys.executable, resolver, mode.reference], text=True
        )
        ref = Path(output.strip())
    if not ref.is_absolute() or not ref.is_file():
        raise ValueError(f"unreadable reference: {ref}")
    env[mode.ref_env] = str(ref)
    if mode_name == "smt":
        # Multi-context configs require the key even for an embedded restorer.
        env["GCB_MULTI_CORE_RESTORER"] = ""
    extra.extend(
        arg.format(ref=ref, repo=repo)
        for arg in mode.extra_args
        if not (custom_ref and arg == "--enable-mem-dedup")
    )
    return cmd + [str(config)], extra, env, ref


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for flag in (
        "benchmark-type",
        "config-path",
        "checkpoint-path",
        "json-path",
        "specific-benchmarks",
        "extra-args",
        "gcbv-ref-so",
        "distributed-servers",
    ):
        parser.add_argument("--" + flag, default="")
    for flag in ("--enable-dip", "--enable-tea", "--enable-bpu-profiler"):
        parser.add_argument(flag, action="store_true")
    parser.add_argument(
        "--check-result", action=argparse.BooleanOptionalAction, default=True
    )
    parser.add_argument("--distributed-jobs-per-server", type=int, default=32)
    parser.add_argument(
        "--local-jobs",
        type=int,
        default=int(os.getenv("xsgem5_para_jobs", "63")),
    )
    parser.add_argument("--repo", type=Path, default=Path.cwd())
    parser.add_argument(
        "--workload-list",
        type=Path,
        help="Run the exact rows in this workload list",
    )
    parser.add_argument("--archive-root", type=Path, default=ARCHIVES)
    parser.add_argument("--build-type", default="fast")
    parser.add_argument("--report-simulator-speed", action="store_true")
    parser.add_argument("--dry-run", action="store_true")
    parser.set_defaults(**json.loads(os.getenv("PERF_INPUTS", "{}")))
    return run(parser.parse_args())


if __name__ == "__main__":
    sys.exit(main())
