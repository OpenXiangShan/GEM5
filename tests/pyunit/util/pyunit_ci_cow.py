"""Keep SPEC single-core scheduling independent of the tested revision."""

from argparse import Namespace
from pathlib import Path
from tempfile import TemporaryDirectory
from unittest import TestCase, mock

from util.xs_scripts.ci import benchmarks, run_perf_ci


class SpecCowTest(TestCase):
    def test_reject_unverified_legacy_layout(self):
        with (
            mock.patch.object(Path, "read_bytes", return_value=b"unknown"),
            self.assertRaisesRegex(ValueError, "Unverified legacy REF"),
        ):
            run_perf_ci.legacy_ref()

    def setUp(self):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.repo = Path(tmp.name)
        (self.repo / "kmhv3.py").touch()
        self.args = Namespace(
            repo=self.repo,
            config_path="kmhv3.py",
            benchmark_type="spec17-1.0c",
            checkpoint_path="",
            json_path="",
            specific_benchmarks="",
            workload_list=None,
            build_type="fast",
            extra_args="--pf-matrix-shadow --l1d-enable-tp",
            gcbv_ref_so="",
            local_jobs=63,
            distributed_servers="",
            distributed_jobs_per_server=32,
            enable_dip=False,
            enable_tea=False,
            enable_bpu_profiler=False,
            report_simulator_speed=False,
            dry_run=False,
            check_result=True,
        )

    def test_original_and_gcc16_are_distinct(self):
        orig = benchmarks.resolve_benchmark("spec17-1.0c")
        gcc16 = benchmarks.resolve_benchmark("gcc16-spec17-1.0c")
        self.assertEqual(orig.listing.name, "checkpoint.lst")
        self.assertEqual(orig.weights.name, "cluster-0-0.json")
        self.assertEqual(gcc16.weights.name, "checkpoints_all.json")
        self.assertNotEqual(orig.root, gcc16.root)
        self.assertEqual(orig.score_script, gcc16.score_script)

    def test_default_pool_budget_and_cow(self):
        resolver = self.repo / "util/nemu_ref/resolve.py"
        resolver.parent.mkdir(parents=True)
        resolver.touch()
        ref = self.repo / "ref.so"
        ref.touch()
        w = benchmarks.Workload("mcf_2", self.repo / "test.zstd", "mcf_2 mcf/2")
        for suite in (
            "spec06-rva23-novec-gcc16-1.0c",
            "spec17-1.0c",
            "gcc16-spec17-1.0c",
            "gcc15-spec26-1.0c",
        ):
            self.args.benchmark_type = suite
            with (
                mock.patch.object(
                    run_perf_ci.subprocess, "check_output", return_value=str(ref)
                ) as resolve,
                mock.patch.object(run_perf_ci, "workloads", return_value=[w]),
                mock.patch.object(
                    run_perf_ci, "create_archive", return_value=self.repo
                ),
                mock.patch.object(run_perf_ci, "run_jobs", return_value=[]) as launch,
                mock.patch.object(run_perf_ci, "verify_results", return_value=0),
            ):
                self.assertEqual(run_perf_ci.run(self.args), 0)
            self.assertEqual(resolve.call_args.args[0][-2:], [resolver, "normal-dedup"])
            jobs, config, _ = launch.call_args.args
            self.assertNotIn("local", config.names())
            self.assertEqual(config.jobs_per_server, 16)
            self.assertEqual(config.require_idle_cpus, 1)
            self.assertGreater(config.probe_interval, 0)
            self.assertEqual(launch.call_args.kwargs["fallback_to_local"], 0)
            self.assertEqual(jobs[0].host_memory_gib, 12)
            self.assertEqual(jobs[0].env["GCBV_REF_SO"], str(ref))
            for opt in ("--l1d-enable-tp", "--pf-matrix-shadow", "--enable-mem-dedup"):
                self.assertEqual(jobs[0].command.count(opt), 1)

    def test_legacy_ref_and_override_rejection(self):
        profile = benchmarks.resolve_benchmark("spec17-1.0c")
        with (
            mock.patch.object(Path, "is_file", side_effect=[True, False, True]),
            mock.patch.object(
                run_perf_ci,
                "legacy_ref",
                return_value=Path("/legacy/notama-tvalref-so"),
            ),
        ):
            _, extra, env, _ = run_perf_ci.prepare_command(
                self.repo, profile, self.args
            )
        self.assertNotIn("--enable-mem-dedup", extra)
        self.assertIn("notama-tvalref-so", env["GCBV_REF_SO"])
        for opt in (
            "--enable-mem-dedup",
            "--mem-size=4GB",
            "--smt",
            "--disable-difftest",
        ):
            self.args.extra_args = opt
            with self.assertRaisesRegex(ValueError, "fixed single-core"):
                run_perf_ci.prepare_command(self.repo, profile, self.args)
