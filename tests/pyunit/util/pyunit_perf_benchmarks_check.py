import json
from argparse import Namespace
from dataclasses import replace
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch
import time


sys.path.insert(
    0, str(Path(__file__).resolve().parents[3] / "util/xs_scripts")
)
from ci import benchmarks as MODULE
from ci import run_perf_ci
from ci.perf_analysis import comparison_args
from ci.run_perf_ci import prepare_command
from ci.perf_archive import (
    complete_stats,
    verify_results,
    prune,
)
from ci.runner import (
    CHECKPOINT_ENV,
    Job,
    Result,
    RunnerConfig,
    _fallback_remotes,
    run_jobs,
    start,
    stop,
)


class CustomBenchmarkTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.base = Path(self.temp.name)
        self.profile = self.base / "spec17_example"
        self.root = self.profile / "checkpoint"
        image_dir = self.root / "gcc_input" / "42"
        image_dir.mkdir(parents=True)
        self.image = image_dir / "test.zstd"
        self.image.touch()
        self.cluster = self.profile / "json" / "checkpoints_all.json"
        self.cluster.parent.mkdir()
        self.cluster.write_text(
            json.dumps(
                {"gcc_input": {"insts": "123456", "points": {"42": "1.0"}}}
            )
        )

    def resolve(self, kind="custom", root=None, cluster=""):
        return MODULE.resolve_custom_benchmark(
            kind, str(root or self.profile), str(cluster)
        )

    def test_profile_and_checkpoint_root(self):
        config = self.resolve()
        self.assertEqual(config.archive_subdir, "custom/spec17_example")
        self.assertEqual(config, self.resolve(root=self.root))
        self.assertEqual(config.score_script, "gem5-score-ci-17.sh")
        self.assertEqual(
            list(MODULE.workloads(config))[0].row + "\n",
            "gcc_input_42 gcc_input/42 0 0 20 20\n",
        )

    def test_explicit_suite_and_json(self):
        for suite, script in [
            ("06", "gem5-score-ci.sh"),
            ("17", "gem5-score-ci-17.sh"),
            ("26", "gem5-score-ci-26.sh"),
        ]:
            config = self.resolve(f"custom-spec{suite}", cluster=self.cluster)
            self.assertEqual(config.score_script, script)

    def test_legacy_layout(self):
        legacy = self.profile / "checkpoint-0-0-0"
        self.root.rename(legacy)
        self.cluster.rename(legacy / "cluster-0-0.json")
        self.assertEqual(self.resolve().root, legacy)

    def test_missing_or_ambiguous_image(self):
        self.image.with_suffix(".bin").touch()
        self.assertEqual(
            list(MODULE.workloads(self.resolve()))[0].image, self.image
        )
        self.image.unlink()
        with self.assertRaisesRegex(
            ValueError, "expected one checkpoint image"
        ):
            list(MODULE.workloads(self.resolve()))
        self.image.touch()
        self.image.with_suffix(".gz").touch()
        with self.assertRaisesRegex(
            ValueError, "expected one checkpoint image"
        ):
            list(MODULE.workloads(self.resolve()))

    def test_no_implicit_weights_fallback(self):
        self.cluster.unlink()
        with self.assertRaisesRegex(ValueError, "full-coverage JSON"):
            self.resolve()

    def test_ambiguous_json_requires_override(self):
        (self.root / "cluster-0-0.json").write_text(self.cluster.read_text())
        with self.assertRaisesRegex(ValueError, "full-coverage JSON"):
            self.resolve()
        self.resolve(cluster=self.cluster)

    def test_unknown_suite_requires_override(self):
        renamed = self.base / "new_profile"
        self.profile.rename(renamed)
        with self.assertRaisesRegex(ValueError, "cannot infer SPEC suite"):
            self.resolve(root=renamed)
        self.resolve("custom-spec17", root=renamed)

    def test_invalid_metadata(self):
        for profile in [
            {},
            {"gcc_input": {"insts": 1, "points": {}}},
            {"gcc_input": {"insts": 0, "points": {"42": 1}}},
            {"gcc_input": {"insts": 1, "points": {"42": "nan"}}},
        ]:
            self.cluster.write_text(json.dumps(profile))
            with self.assertRaises(ValueError):
                list(MODULE.workloads(self.resolve()))

    def test_perf_parallelism_reserves_only_recoverable_slots(self):
        args = Namespace(
            repo=self.base,
            benchmark_type="custom-spec17",
            checkpoint_path=str(self.root),
            json_path="",
            workload_list=None,
            specific_benchmarks="",
            report_simulator_speed=False,
            distributed_jobs_per_server=32,
            local_jobs=63,
            dry_run=False,
            check_result=True,
        )
        with patch.object(
            run_perf_ci, "prepare_command", return_value=([], [], {}, None)
        ), patch.object(
            run_perf_ci, "create_archive", return_value=self.base
        ), patch.object(
            run_perf_ci, "verify_results", return_value=0
        ), patch.object(
            run_perf_ci, "run_jobs"
        ) as run:
            for servers, limit in (
                ("", 63),
                ("a", 95),
                ("a,b", 127),
                ("a,b,c,d", 128),
            ):
                with self.subTest(servers=servers):
                    args.distributed_servers = servers
                    self.assertEqual(run_perf_ci.run(args), 0)
                    self.assertEqual(run.call_args.args[2], limit)
                    self.assertEqual(run.call_args.args[1].probe_interval, 0)

    def test_cli_publishes_verified_inputs_for_yaml(self):
        repo = self.base / "gem5"
        binary = repo / "build/RISCV/gem5.fast"
        binary.parent.mkdir(parents=True)
        binary.write_text(
            "#!/bin/sh\nmkdir m5out\necho 'End Simulation Statistics' > m5out/stats.txt\n"
        )
        binary.chmod(0o755)
        (repo / "kmhv3.py").touch()
        subprocess.run(["git", "init", "-q", repo], check=True)
        subprocess.run(
            [
                "git",
                "-C",
                repo,
                "-c",
                "user.name=Test",
                "-c",
                "user.email=test@example.org",
                "-c",
                "commit.gpgsign=false",
                "commit",
                "-qm",
                "fixture",
                "--allow-empty",
            ],
            check=True,
        )
        inputs = dict(
            benchmark_type="custom-spec17",
            checkpoint_path=str(self.root),
            config_path="kmhv3.py",
            gcbv_ref_so=str(self.image),
            enable_dip=True,
            enable_tea=False,
            enable_bpu_profiler=True,
            extra_args="--enable-dip --enable-dynamic-pf=True",
        )
        outputs = self.base / "outputs"
        stdout = subprocess.check_output(
            [
                "python3",
                "-m",
                "util.xs_scripts.ci.run_perf_ci",
                "--repo",
                str(repo),
                "--archive-root",
                str(self.base / "archives"),
            ],
            cwd=Path(__file__).resolve().parents[3],
            env={
                **os.environ,
                "PERF_INPUTS": json.dumps(inputs),
                "GITHUB_OUTPUT": str(outputs),
                "GITHUB_STEP_SUMMARY": str(self.base / "summary"),
                "GITHUB_RUN_NUMBER": "42",
            },
            text=True,
        )
        fields = dict(
            line.split("=", 1) for line in outputs.read_text().splitlines()
        )
        directory = Path(fields.pop("archive"))
        self.assertEqual(
            fields,
            dict(
                artifact_name="score-custom-spec17",
                score_script="gem5-score-ci-17.sh",
                trace_format="",
                benchmark_type=self.resolve().benchmark_type,
                score_ready="true",
                partial="",
            ),
        )
        self.assertIn(f"Archiving performance data to {directory}", stdout)
        self.assertTrue(directory.name.endswith("_kmhv3_run42"))
        self.assertIn(
            "extra_args: --enable-dip --enable-dynamic-pf=True "
            "--enable-bpu-profiler\n",
            (directory / "metadata.txt").read_text(),
        )
        self.assertEqual(
            (directory / "passed.lst").read_text(), "gcc_input_42\n"
        )
        self.assertEqual(
            (directory / "cluster.json").read_bytes(),
            self.cluster.read_bytes(),
        )
        self.assertFalse((directory / "score.txt").exists())

    def test_gcc12_catalog(self):
        self.assertNotIn("gcc12-spec06-0.3c", MODULE.CATALOG)
        self.assertIn("gcc12-spec06-smt-0.3c", MODULE.CATALOG)
        self.assertEqual(
            MODULE.resolve_benchmark("gcc12-spec06-1.0c").weights,
            MODULE.resolve_benchmark("gcc12-spec06-smt-1.0c").weights,
        )

    def test_filter_and_trace_windows(self):
        (self.base / "a.trace.zstd").touch()
        rows = ["slice1 a.trace 0 1 2 4", "slice2 missing 0 1 2 4"]
        (w,) = MODULE.select_workloads(rows, self.base, "SLICE1", "tracertl")
        exact = self.base / "a.trace"
        exact.touch()
        (match,) = MODULE.select_workloads(
            rows, self.base, "SLICE1", "tracertl"
        )
        self.assertEqual(match.image, exact)
        self.assertIn("--maxinsts=7", w.arguments("tracertl"))
        self.assertIn("--warmup-insts-no-switch=3", w.arguments("tracertl"))
        with self.assertRaisesRegex(ValueError, "no workloads"):
            list(MODULE.select_workloads(rows, self.base, "not-found"))


class RunnerTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        memory = patch("ci.hosts.probe_memory", return_value=(True, ""))
        self.addCleanup(memory.stop)
        memory.start()

    def job(self, name, code):
        return Job(
            "", name, self.root, self.root / name, ["python3", "-c", code], {}
        )

    def test_initial_fallback_and_results(self):
        jobs = [self.job("a", "pass"), self.job("b", "raise SystemExit(23)")]
        with patch("ci.hosts.probe_idle_cpus", return_value=(0, "busy")):
            results = run_jobs(
                jobs,
                RunnerConfig(servers="node037"),
                1,
                fallback_to_local=2,
                log=lambda _: None,
            )
        self.assertEqual(
            {r.job.workload_name: r.return_code for r in results},
            {"a": 0, "b": 23},
        )
        self.assertTrue((self.root / "a/completed").is_file())
        self.assertTrue((self.root / "b/abort").is_file())
        self.assertFalse(list(self.root.glob("*/running")))

    def test_deadline_stops_running_and_pending(self):
        jobs = [
            self.job(str(i), "import time;time.sleep(60)") for i in range(2)
        ]
        results = run_jobs(
            jobs,
            RunnerConfig(),
            1,
            deadline=time.monotonic() + 0.5,
            log=lambda _: None,
        )
        self.assertEqual([r.status for r in results], ["timeout", "timeout"])
        self.assertEqual(len(list(self.root.glob("*/abort"))), 2)

    def test_stop_during_remote_probe(self):
        for stopped in ("cancelled", "timeout"):
            with self.subTest(stopped=stopped):
                now = [0]

                def probe(*args):
                    now[0] = 2
                    return 1, ""

                with patch(
                    "ci.hosts.probe_idle_cpus", side_effect=probe
                ), patch(
                    "ci.runner.time.monotonic", side_effect=lambda: now[0]
                ), patch(
                    "ci.runner.start"
                ) as launch:
                    (result,) = run_jobs(
                        [self.job("queued", "pass")],
                        RunnerConfig(servers="node037"),
                        1,
                        deadline=1 if stopped == "timeout" else None,
                        cancelled=lambda: stopped == "cancelled"
                        and now[0] > 0,
                    )
                launch.assert_not_called()
                self.assertEqual(result.status, stopped)

    def test_archive_timeout_reports_missing_stats(self):
        cfg = RunnerConfig(launch_interval=0)
        jobs = [self.job("visible", "pass"), self.job("missing", "pass")]
        results = run_jobs(jobs, cfg, 1)
        stats = jobs[0].work_dir / "m5out/stats.txt"
        stats.parent.mkdir()
        stats.write_text("---------- End Simulation Statistics ----------\n")
        with patch.dict(
            os.environ, GITHUB_STEP_SUMMARY=str(self.root / "summary")
        ):
            rc = verify_results(self.root, results, "", True, timeout=0)
        self.assertEqual((self.root / "passed.lst").read_text(), "visible\n")
        self.assertEqual(rc, 1)
        self.assertIn("Scorable 1/2", (self.root / "summary").read_text())
        self.assertIn(
            "missing: exit=0 on local, archive stats missing",
            (self.root / "metadata.txt").read_text(),
        )
        self.assertTrue((jobs[1].work_dir / "completed").exists())
        self.assertFalse((jobs[1].work_dir / "abort").exists())

    def test_trace_uses_verified_set_even_with_old_archive_markers(self):
        name = "example"
        job = self.job(name, "pass")
        job = replace(job, work_dir=self.root / "spec_all" / name)
        job.work_dir.mkdir(parents=True)
        (job.work_dir / "abort").touch()
        (job.work_dir / "stats.txt").write_text(
            "---------- Begin Simulation Statistics ----------\n"
            "simInsts 20\nsystem.cpu.numCycles 10\n"
            "system.cpu.commit.branchMispredicts 1\n"
            "---------- End Simulation Statistics ----------\n"
        )
        result = Result(job, "completed", 0, "local", 0, 1)
        self.assertEqual(
            verify_results(self.root, [result], "tracertl", True), 0
        )
        output = subprocess.check_output(
            [
                "python3",
                "-m",
                "util.xs_scripts.ci.trace_report",
                "trace-cbp-0.3c",
                str(self.root),
            ],
            cwd=Path(__file__).resolve().parents[3],
            text=True,
        )
        self.assertIn("Overall IPC (equal trace weights): 2.000000", output)

    def test_partial_spec_score_preserves_strict_exit_status(self):
        results = [
            Result(self.job(n, "pass"), status, rc, "local", 0, 1)
            for n, status, rc in [
                ("ok", "completed", 0),
                ("failed", "failed", 23),
            ]
        ]
        directory = self.root / "ok/m5out"
        directory.mkdir(parents=True)
        footer = "---------- End Simulation Statistics ----------\n"
        (directory / "stats.txt").write_text(footer)
        (directory.parent / "stats.txt").write_text(footer)
        outputs = self.root / "outputs"
        with patch.dict(
            os.environ,
            GITHUB_OUTPUT=str(outputs),
            GITHUB_STEP_SUMMARY=str(self.root / "summary"),
        ):
            for strict, expected_exit in [(True, 1), (False, 0)]:
                with self.subTest(strict=strict):
                    outputs.write_text("")
                    rc = verify_results(self.root, results, "", strict)
                    self.assertEqual(rc, expected_exit)
                    self.assertEqual(
                        outputs.read_text(),
                        "score_ready=true\n"
                        "partial=Partial score. Scorable 1/2 selected workloads.\n",
                    )
                    self.assertEqual(
                        (self.root / "passed.lst").read_text(), "ok\n"
                    )
            self.assertIn("exit=23", (self.root / "summary").read_text())

            outputs.write_text("")
            self.assertEqual(
                verify_results(self.root, results, "tracertl", False), 1
            )
            self.assertEqual(outputs.read_text(), "score_ready=false\npartial=\n")

            outputs.write_text("")
            self.assertEqual(
                verify_results(self.root, results[1:], "", False), 1
            )
            self.assertEqual(outputs.read_text(), "score_ready=false\npartial=\n")

    def test_busy_host_is_probed_again(self):
        config = RunnerConfig(
            servers="node037", jobs_per_server=1, probe_interval=0.2
        )
        with patch(
            "ci.hosts.probe_idle_cpus", side_effect=[(0, ""), (1, "")]
        ), patch(
            "ci.runner.start",
            side_effect=lambda job, _, cfg, attempt: start(
                job, "local", cfg, attempt
            ),
        ):
            (result,) = run_jobs(
                [self.job("queued", "pass")],
                config,
                1,
                deadline=time.monotonic() + 5,
                log=lambda _: None,
            )
        self.assertEqual(result.status, "completed")
        self.assertEqual(result.server_name, "node037")

    def test_cancel_before_launch(self):
        (result,) = run_jobs(
            [self.job("a", "pass")],
            RunnerConfig(),
            1,
            cancelled=lambda: True,
            log=lambda _: None,
        )
        self.assertEqual(result.status, "cancelled")
        self.assertFalse((self.root / "a/log.txt").exists())

    def test_fixed_pool_probes_once(self):
        cfg = RunnerConfig(
            servers="node037",
            jobs_per_server=1,
            probe_interval=0,
            launch_interval=0,
        )
        with patch(
            "ci.hosts.probe_idle_cpus", return_value=(1, "")
        ) as probe, patch(
            "ci.runner.start", return_value=Mock(stdin=None, poll=lambda: 0)
        ):
            results = run_jobs(
                [self.job(n, "pass") for n in ("a", "b")], cfg, 2
            )
        self.assertEqual([r.status for r in results], ["completed"] * 2)
        probe.assert_called_once()

    def run_perf_pool(
        self,
        idle,
        memory,
        count=6,
        expand=True,
        config=None,
        parallelism=4,
        start_job=None,
        hostname="launcher",
        **kwargs,
    ):
        self.now = 0

        def advance(_):
            self.now += 30

        def launch(*args):
            return Mock(
                stdin=None, poll=lambda: 0 if self.now >= 1500 else None
            )

        cfg = config or RunnerConfig(
            servers="node001-node004",
            jobs_per_server=1,
            probe_interval=0,
            launch_interval=0,
        )
        with patch(
            "ci.runner.socket.gethostname", return_value=hostname
        ), patch("ci.runner.time") as clock, patch(
            "ci.runner.random.uniform", return_value=300
        ), patch(
            "ci.runner.random.shuffle"
        ), patch(
            "ci.hosts.probe_idle_cpus", side_effect=idle
        ), patch(
            "ci.hosts.probe_memory", side_effect=memory
        ), patch(
            "ci.runner.start", side_effect=start_job or launch
        ), patch(
            "ci.runner.stop"
        ):
            clock.monotonic.side_effect = lambda: self.now
            clock.sleep.side_effect = advance
            return run_jobs(
                [self.job(str(i), "pass") for i in range(count)],
                cfg,
                parallelism,
                expand_single_host=expand,
                deadline=2400,
                log=lambda _: None,
                **kwargs,
            )

    def test_local_fallback_keeps_running_and_adds_two_remotes(self):
        probes = []

        def idle(node, *_):
            if self.now:
                probes.append((self.now, node))
            return int(self.now > 0), ""

        memory = Mock(return_value=(True, ""))
        results = self.run_perf_pool(
            idle, memory, count=9, parallelism=6, fallback_to_local=2
        )
        self.assertEqual(probes, [(300, "node001"), (600, "node002")])
        # No job finishes until 1500. Both locals must survive expansion.
        self.assertEqual(
            sorted(
                (r.started_at, r.server_name, r.finished_at)
                for r in results
                if r.started_at < 1500
            ),
            [
                (0, "local", 1500),
                (0, "local", 1500),
                (300, "node001", 1500),
                (600, "node002", 1500),
            ],
        )
        self.assertTrue(
            any(
                r.server_name == "local" and r.started_at >= 1500
                for r in results
            )
        )
        self.assertEqual(len(results), 9)
        self.assertEqual(len({r.job.workload_name for r in results}), 9)
        self.assertTrue(all(r.status == "completed" for r in results))
        self.assertEqual(
            memory.call_count, sum(r.server_name != "local" for r in results)
        )

    def test_local_fallback_respects_memory_cooldown_and_aliases(self):
        config = RunnerConfig(
            servers="runner,runner.test,a,a.test",
            server_domain="test",
            jobs_per_server=1,
            probe_interval=0,
            launch_interval=0,
        )
        probes = []

        def idle(node, *_):
            probes.append((self.now, node))
            return int(self.now > 0), ""

        def memory(node, *_):
            self.assertEqual(node, "a.test")
            return self.now > 300, "low memory"

        # Make the cooldown outlast one expansion interval.
        with patch("ci.runner.MEMORY_RETRY_DELAY", 400):
            results = self.run_perf_pool(
                idle,
                memory,
                config=config,
                hostname="runner",
                fallback_to_local=2,
            )
        self.assertCountEqual(
            probes,
            [
                (0, "runner.test"),
                (0, "a.test"),
                (300, "a.test"),
                (900, "a.test"),
            ],
        )
        self.assertEqual(
            min(r.started_at for r in results if r.server_name != "local"), 900
        )
        self.assertTrue(all(r.status == "completed" for r in results))

    def test_local_fallback_skips_launcher_fqdn_and_short_aliases(self):
        config = RunnerConfig(
            servers="node038,node038.test,a,a.test,b",
            jobs_per_server=1,
            probe_interval=0,
        )
        results = self.run_perf_pool(
            lambda *_: (int(self.now > 0), ""),
            lambda *_: (True, ""),
            config=config,
            hostname="node038.test",
            fallback_to_local=1,
        )
        self.assertEqual({r.server_name for r in results}, {"local", "a", "b"})

    def test_fallback_remotes_filter_aliases_and_keep_distinct_ips(self):
        nodes = [
            "ci@runner",
            "localhost",
            "127.0.1.1",
            "::1",
            "ci@A.test",
            "a",
            "10.0.0.1",
            "10.0.0.2",
        ]
        with patch("ci.runner.socket.gethostname", return_value="RUNNER.test"):
            self.assertEqual(
                list(_fallback_remotes(nodes)),
                ["ci@A.test", "10.0.0.1", "10.0.0.2"],
            )

    def test_local_fallback_keeps_remote_cpu_and_memory_limits(self):
        config = RunnerConfig(
            servers="a,b", jobs_per_server=2, probe_interval=0
        )
        checks = []

        def memory(node, *_):
            checks.append((self.now, node))
            if len(checks) == 2:
                self.now += 10
                return False, "timeout"
            return True, ""

        results = self.run_perf_pool(
            lambda node, *_: (
                0 if not self.now else 1 if node == "a" else 8,
                "",
            ),
            memory,
            config=config,
            fallback_to_local=1,
        )
        # One idle CPU on a is insufficient. b must wait 60s from the
        # end of the failed check before filling its second slot.
        self.assertEqual(checks[:3], [(600, "b"), (630, "b"), (700, "b")])
        self.assertEqual(
            [
                r.started_at
                for r in results
                if r.server_name == "b" and r.started_at < 1500
            ],
            [600, 700],
        )
        self.assertTrue(all(r.status == "completed" for r in results))

    def test_local_fallback_needs_opt_in_backlog_and_global_room(self):
        for expand, count, parallelism, probes in (
            (False, 8, 4, 0),
            (True, 3, 4, 0),  # One queued job equals the remote slot count.
            (True, 4, 4, 1),
            (True, 8, 3, 1),  # Two locals and one remote fill the limit.
        ):
            with self.subTest(expand=expand, count=count, limit=parallelism):
                idle = Mock(side_effect=lambda *_: (int(self.now > 0), ""))
                results = self.run_perf_pool(
                    idle,
                    lambda *_: (True, ""),
                    count,
                    expand,
                    parallelism=parallelism,
                    fallback_to_local=2,
                )
                self.assertEqual(idle.call_count, 4 + probes)
                self.assertEqual(
                    len({r.server_name for r in results}), 1 + probes
                )
                self.assertTrue(all(r.status == "completed" for r in results))

    def test_local_fallback_counts_draining_host_after_ssh_failure(self):
        config = RunnerConfig(
            servers="a,b,c",
            jobs_per_server=2,
            probe_interval=0,
            launch_interval=0,
        )
        launches = []

        def launch(job, node, *_):
            launches.append(node)
            if node == "b" and launches.count("b") == 2:
                return Mock(stdin=None, poll=lambda: 255)
            return Mock(
                stdin=None, poll=lambda: 0 if self.now >= 1500 else None
            )

        results = self.run_perf_pool(
            lambda *_: (2 if self.now else 0, ""),
            lambda *_: (True, ""),
            count=10,
            config=config,
            parallelism=6,
            fallback_to_local=1,
            start_job=launch,
        )
        # b still runs its first job, so c must not become a third host.
        self.assertNotIn("c", launches)
        self.assertEqual(len(launches), 11)
        self.assertEqual(len({r.job.workload_name for r in results}), 10)
        self.assertTrue(all(r.status == "completed" for r in results))

    def test_late_ssh_failure_after_dispatch_keeps_fallback_local(self):
        def launch(job, node, *_):
            if node == "local":
                return Mock(
                    stdin=None, poll=lambda: 0 if self.now >= 900 else None
                )
            # Lose the first launch, then the second after fallback at 60s.
            end = 30 if job.workload_name == "0" else 90
            return Mock(
                stdin=None, poll=lambda: 255 if self.now >= end else None
            )

        idle = Mock(side_effect=lambda *_: (2 if not self.now else 0, ""))
        results = self.run_perf_pool(
            idle,
            lambda *_: (True, ""),
            config=RunnerConfig(
                servers="a",
                jobs_per_server=2,
                probe_interval=0,
                launch_interval=0,
            ),
            fallback_to_local=2,
            start_job=launch,
        )
        self.assertEqual(idle.call_count, 2)
        self.assertEqual(len(results), 6)
        self.assertEqual({r.server_name for r in results}, {"local"})
        self.assertTrue(all(r.status == "completed" for r in results))

    def test_expansion_skips_draining_host_until_it_finishes(self):
        probes = []

        def idle(node, *_):
            if self.now:
                probes.append((self.now, node))
            return (2 if self.now and node == "a" else 0), ""

        def launch(job, node, config, attempt):
            if node == "a" and job.workload_name == "2" and not attempt:
                return Mock(stdin=None, poll=lambda: 255)
            end = 750 if node == "a" else 1500
            return Mock(
                stdin=None, poll=lambda: 0 if self.now >= end else None
            )

        for servers, expected in (
            ("a,b", [(300, "a"), (600, "b"), (900, "a")]),
            ("a", [(300, "a"), (750, "a")]),
        ):
            with self.subTest(servers=servers):
                probes.clear()
                results = self.run_perf_pool(
                    idle,
                    lambda *_: (True, ""),
                    config=RunnerConfig(
                        servers=servers,
                        jobs_per_server=2,
                        probe_interval=0,
                        launch_interval=0,
                    ),
                    fallback_to_local=1,
                    start_job=launch,
                )
                self.assertEqual(probes[: len(expected)], expected)
                self.assertTrue(all(r.status == "completed" for r in results))

    def test_single_host_expansion_checks_one_alternate_at_a_time(self):
        probes = []

        def idle(node, *args):
            if not self.now:
                return int(node == "node001"), ""
            probes.append((self.now, node))
            return (None, "timeout") if node == "node002" else (1, "")

        def memory(node, *args):
            return node != "node003", "low memory"

        results = self.run_perf_pool(idle, memory)
        self.assertEqual(
            probes, [(300, "node002"), (600, "node003"), (900, "node004")]
        )
        self.assertEqual(
            {r.server_name for r in results}, {"node001", "node004"}
        )
        self.assertEqual(len({r.job.workload_name for r in results}), 6)
        self.assertTrue(all(r.status == "completed" for r in results))

    def test_no_alternate_after_server_domain_expansion(self):
        config = RunnerConfig(
            servers="a,a.test",
            server_domain="test",
            jobs_per_server=1,
            probe_interval=0,
            launch_interval=0,
        )
        results = self.run_perf_pool(
            lambda *_: (1, ""), lambda *_: (True, ""), config=config
        )
        self.assertEqual([r.server_name for r in results], ["a.test"] * 6)
        self.assertTrue(all(r.status == "completed" for r in results))

    def test_single_host_memory_cooldown_allows_expansion(self):
        retries = []

        def idle(node, *args):
            return int(node == "node001" or self.now > 0), ""

        def memory(node, *args):
            if node == "node001":
                retries.append(self.now)
                self.now += 10
                return False, "timeout"
            return True, ""

        results = self.run_perf_pool(idle, memory, fallback_to_local=2)
        self.assertTrue(all(r.server_name == "node002" for r in results))
        self.assertTrue(all(r.status == "completed" for r in results))
        self.assertEqual(retries[:4], [0, 70, 140, 210])
        self.assertTrue(all(b - a >= 70 for a, b in zip(retries, retries[1:])))

    def test_no_expansion_for_fixed_pool_healthy_pool_or_short_tail(self):
        for hosts, count, expand in (
            (1, 6, False),
            (2, 6, True),
            (1, 2, True),
        ):
            with self.subTest(hosts=hosts, count=count, expand=expand):
                idle = Mock(
                    side_effect=lambda n, *_: (int(n[-1]) <= hosts, "")
                )
                results = self.run_perf_pool(
                    idle, lambda *_: (True, ""), count, expand
                )
                self.assertEqual(idle.call_count, 4)
                self.assertTrue(all(r.status == "completed" for r in results))

    def test_cancel_during_expansion_does_not_launch(self):
        def idle(node, *args):
            if self.now:
                self.now += 1
                return 1, ""
            return int(node == "node001"), ""

        memory = Mock(return_value=(True, ""))
        results = self.run_perf_pool(
            idle, memory, cancelled=lambda: self.now > 300
        )
        memory.assert_called_once()
        self.assertTrue(all(r.status == "cancelled" for r in results))

    def test_refresh_counts_occupied_slots(self):
        cfg = RunnerConfig(
            servers="node037",
            jobs_per_server=2,
            probe_interval=0.01,
            launch_interval=0,
        )
        jobs = [self.job(n, "pass") for n in ("a", "b", "c")]
        started = []

        def launch(job, *args):
            started.append(job.workload_name)

            def poll():
                if job is jobs[0] and probe.call_count < 2:
                    return None
                if job is jobs[1] and len(started) < 3:
                    return None
                return 0

            return Mock(stdin=None, poll=poll)

        # The first two jobs fill the host. A reprobe sees zero idle cores.
        with patch("ci.hosts.probe_idle_cpus") as probe, patch(
            "ci.runner.start", side_effect=launch
        ), patch("ci.runner.stop"):
            probe.side_effect = lambda *args: (2 if not started else 0, "")
            results = run_jobs(jobs, cfg, 3, deadline=time.monotonic() + 3)
        self.assertEqual([r.status for r in results], ["completed"] * 3)

    def test_ssh_launch_failure_moves_pending_jobs_to_healthy_host(self):
        cfg = RunnerConfig(
            servers="node036,node037",
            require_idle_cpus=0,
            jobs_per_server=1,
            probe_interval=0,
            retry_delay=0.1,
            launch_interval=0,
        )

        def launch(job, node, *args):
            return Mock(
                stdin=None, poll=lambda: 255 if node == "node036" else 0
            )

        with patch("ci.runner.start", side_effect=launch) as started:
            results = run_jobs(
                [self.job(n, "pass") for n in ("a", "b")], cfg, 1
            )
        self.assertEqual(
            [c.args[1] for c in started.call_args_list],
            ["node036", "node037", "node037"],
        )
        self.assertTrue(all(r.status == "completed" for r in results))

    def test_last_failed_host_can_recover(self):
        cfg = RunnerConfig(
            servers="node037",
            jobs_per_server=1,
            probe_interval=0,
            retry_delay=0.1,
            launch_interval=0,
        )
        with patch(
            "ci.hosts.probe_idle_cpus", return_value=(1, "")
        ) as probe, patch(
            "ci.runner.start",
            side_effect=[
                Mock(stdin=None, poll=lambda: 255),
                Mock(stdin=None, poll=lambda: 0),
            ],
        ):
            (result,) = run_jobs(
                [self.job("a", "pass")], cfg, 1, deadline=time.monotonic() + 3
            )
        self.assertEqual(probe.call_count, 2)
        self.assertEqual(result.status, "completed")

    def test_late_stats_release_slot_and_rejoin_scoring(self):
        cfg = RunnerConfig(
            servers="node037",
            jobs_per_server=1,
            require_idle_cpus=0,
            launch_interval=0,
        )
        with patch(
            "ci.runner.start",
            side_effect=lambda job, node, cfg, attempt: start(
                job, "local", cfg, attempt
            ),
        ) as launch:
            results = run_jobs(
                [self.job(n, "pass") for n in ("late", "ready")], cfg, 1
            )
        self.assertEqual(launch.call_count, 2)
        now = [0]

        def advance(seconds):
            now[0] += seconds

        def state(path):
            return path.parent.name == "ready" or now[0] >= 11

        with patch(
            "ci.perf_archive.time.monotonic", side_effect=lambda: now[0]
        ), patch("ci.perf_archive.time.sleep", side_effect=advance), patch(
            "ci.perf_archive.complete_stats", side_effect=state
        ) as read:
            self.assertEqual(
                verify_results(self.root, results, "trace", True), 0
            )
        self.assertEqual(
            (self.root / "passed.lst").read_text(), "late\nready\n"
        )
        self.assertEqual(now[0], 11)
        self.assertEqual(
            sum(
                call.args[0].parent.name == "ready"
                for call in read.call_args_list
            ),
            1,
        )

    def test_stop_if_process_exits_during_escalation(self):
        proc = Mock(stdin=None, pid=123, poll=lambda: None)
        proc.wait.side_effect = [subprocess.TimeoutExpired("gem5", 3), 0]
        with patch(
            "ci.runner.os.killpg", side_effect=[None, ProcessLookupError]
        ):
            stop(proc)
        self.assertEqual(proc.wait.call_count, 2)

    def test_perf_builds_only_active_checkpoint_environment(self):
        config = self.root / "kmhv3.py"
        config.touch()
        ref = self.root / "ref.so"
        ref.touch()
        args = Namespace(
            config_path=config.name,
            build_type="fast",
            gcbv_ref_so="",
            extra_args="",
            enable_dip=False,
            enable_tea=False,
            enable_bpu_profiler=False,
        )
        with patch.dict(
            os.environ, dict.fromkeys(CHECKPOINT_ENV, "stale")
        ), patch(
            "ci.run_perf_ci.subprocess.check_output", return_value=str(ref)
        ):
            (self.root / "smt_idealkmhv3.py").touch()
            multi = {
                "GCBV_MULTI_CORE_REF_SO": str(ref),
                "GCB_MULTI_CORE_RESTORER": "",
            }
            for profile, config_name, extra, active in [
                (
                    "gcc12-spec06-1.0c",
                    config.name,
                    "--smt",
                    {"GCBV_REF_SO": str(ref)},
                ),
                (
                    "spec06-gcc16-rv64gcb-h-0.3c",
                    config.name,
                    "",
                    {"GCBH_REF_SO": str(ref)},
                ),
                (
                    "spec06-gcc16-rv64gcb-h-1.0c",
                    config.name,
                    "",
                    {"GCBH_REF_SO": str(ref)},
                ),
                ("gcc12-spec06-smt-0.3c", config.name, "", multi),
                ("gcc12-spec06-1.0c", "smt_idealkmhv3.py", "", multi),
            ]:
                args.config_path = config_name
                args.extra_args = extra
                _, flags, env, _ = prepare_command(
                    self.root, MODULE.resolve_benchmark(profile), args
                )
                self.assertEqual(
                    {k: env[k] for k in CHECKPOINT_ENV if k in env}, active
                )
                if "GCBH_REF_SO" in active:
                    self.assertIn("--mem-size=16GB", flags)
                    self.assertFalse(
                        any(f.startswith("--gcpt-restorer") for f in flags)
                    )

    def test_profiler_switches_respect_smt_and_ruby(self):
        ref = self.root / "ref.so"
        ref.touch()
        args = Namespace(
            build_type="fast",
            gcbv_ref_so="",
            enable_dip=True,
            enable_tea=True,
            enable_bpu_profiler=True,
        )
        single = MODULE.resolve_benchmark("gcc12-spec06-1.0c")
        smt = MODULE.resolve_benchmark("gcc12-spec06-smt-1.0c")
        with patch(
            "ci.run_perf_ci.subprocess.check_output", return_value=str(ref)
        ), patch("sys.stderr") as warnings:
            for profile, config, extra in (
                (smt, "smt_idealkmhv3.py", ""),
                (single, "smt_idealkmhv3.py", ""),
                (single, "kmhv3.py", "--smt"),
                (single, "kmhv3.py", "--ruby"),
            ):
                with self.subTest(config=config, extra=extra):
                    (self.root / config).touch()
                    args.config_path = config
                    args.extra_args = extra
                    _, flags, _, _ = prepare_command(self.root, profile, args)
                    self.assertNotIn("--enable-dip", flags)
                    self.assertEqual("--enable-tea" in flags, extra != "--ruby")
                    self.assertIn("--enable-bpu-profiler", flags)
                    warnings.write.assert_any_call(
                        "::warning::Skipping --enable-dip for "
                        + ("Ruby" if extra == "--ruby" else "SMT")
                    )
                    warnings.reset_mock()

    def test_weekly_profiles_keep_ref_and_memory_paired(self):
        config = self.root / "kmhv3.py"
        config.touch()
        ref = self.root / "ref.so"
        ref.touch()
        args = Namespace(
            config_path=config.name,
            build_type="fast",
            gcbv_ref_so="",
            extra_args="",
            enable_dip=False,
            enable_tea=False,
            enable_bpu_profiler=False,
        )
        xscc = MODULE.resolve_benchmark("xscc-spec06-1.0c")
        mode = MODULE.CHECKPOINT_MODES[xscc.mode]
        self.assertEqual(mode.reference.parent.name, "normal-dedup-32g")
        with patch.dict(
            MODULE.CHECKPOINT_MODES, {xscc.mode: replace(mode, reference=ref)}
        ):
            _, extra, env, _ = prepare_command(self.root, xscc, args)
            self.assertEqual(env["GCBV_REF_SO"], str(ref))
            self.assertEqual(extra, ["--enable-mem-dedup", "--mem-size=32GB"])
        smt = MODULE.resolve_benchmark("gcc16-spec17-smt-1.0c")
        with patch(
            "ci.run_perf_ci.subprocess.check_output", return_value=str(ref)
        ) as resolve:
            _, extra, env, _ = prepare_command(self.root, smt, args)
        self.assertEqual(resolve.call_args.args[0][-1], "multi")
        self.assertEqual(env["GCBV_MULTI_CORE_REF_SO"], str(ref))
        self.assertEqual(extra, ["--mem-size=16GB"])
        self.assertEqual(smt.score_script, "gem5-score-ci-17.sh")

    def test_local_and_ssh_commands_clear_inactive_environment(self):
        with patch.dict(
            os.environ, dict.fromkeys(CHECKPOINT_ENV, "stale")
        ), patch(
            "ci.hosts.build_ssh_command",
            side_effect=lambda target, cmd, *args: cmd,
        ):
            for node in ("local", "node037"):
                job = replace(
                    self.job(
                        node,
                        "import os; assert 'GCBV_REF_SO' not in os.environ; "
                        "assert os.environ['GCBH_REF_SO'] == 'selected'",
                    ),
                    env={"GCBH_REF_SO": "selected"},
                )
                proc = start(job, node, RunnerConfig(), 0)
                try:
                    self.assertEqual(proc.wait(timeout=10), 0)
                finally:
                    stop(proc)


class ArchiveTest(unittest.TestCase):
    def test_h_comparison_uses_dram_settings_across_runners(self):
        with tempfile.TemporaryDirectory() as tmp:
            def args(runner, settings):
                ini = Path(tmp) / runner / "dram.ini"
                ini.parent.mkdir(exist_ok=True)
                ini.write_text(settings)
                return comparison_args(
                    f"--mem-size=16GB --dramsim3-ini='{ini}'"
                )

            baseline = args("runner A", "tCL=16")
            self.assertEqual(baseline, args("runner B", "tCL=16"))
            self.assertNotEqual(baseline, args("runner B", "tCL=18"))
            self.assertIn("--mem-size=16GB", baseline)

    def test_statistics_must_have_finished_dump(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "stats.txt"
            self.assertFalse(complete_stats(path))
            path.write_text("Begin Simulation Statistics")
            self.assertFalse(complete_stats(path))
            path.write_text(
                "---------- End Simulation Statistics   ----------\n"
            )
            self.assertTrue(complete_stats(path))
            with path.open("a") as out:
                out.write(
                    "---------- Begin Simulation Statistics ----------\n"
                )
            self.assertFalse(complete_stats(path))

    def test_retention_preserves_recent_and_unrelated_directories(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            runs = [
                root / f"20261101_000000_abc_x_run{i:03d}" for i in range(202)
            ]
            for run in runs:
                run.mkdir()
                os.utime(run, (0, 0))
            runs[0].touch()
            other = root / "notes"
            other.mkdir()
            prune(root)
            self.assertTrue(runs[0].exists())
            self.assertFalse(runs[1].exists())
            self.assertTrue(all(run.exists() for run in runs[2:]))
            self.assertTrue(other.exists())

    def test_baseline_retention_uses_directory_mtime(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # The oldest baseline has the largest SHA.
            baselines = [root / f"{i:040x}" for i in reversed(range(201))]
            now = int(time.time())
            for i, directory in enumerate(baselines):
                directory.mkdir()
                os.utime(directory, (now - 300 + i,) * 2)

            prune(root, baselines=True)
            self.assertTrue(all(p.is_dir() for p in baselines))

            for i, directory in enumerate(baselines):
                os.utime(directory, (now - 90000 + i,) * 2)
            notes = root / "notes"
            notes.mkdir()
            link = root / ("f" * 40)
            link.symlink_to(notes, target_is_directory=True)
            os.utime(notes, (0, 0))
            prune(root, baselines=True)
            self.assertFalse(baselines[0].exists())
            self.assertTrue(all(p.is_dir() for p in baselines[1:]))
            self.assertTrue(notes.is_dir())
            self.assertTrue(link.is_symlink())


if __name__ == "__main__":
    unittest.main()
