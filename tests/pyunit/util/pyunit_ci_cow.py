"""Check the actual jobs handed to the GAP scheduler, including mixed RAM."""

import json
from argparse import Namespace
from pathlib import Path
from tempfile import TemporaryDirectory
from unittest import TestCase, mock

from util.xs_scripts.ci import benchmarks, gap_refs, run_perf_ci


class GapCowTest(TestCase):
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
        self.resolver = self.repo / "util/nemu_ref/resolve.py"
        self.resolver.parent.mkdir(parents=True)
        self.resolver.touch()
        self.normal = self.reference("normal", 8)
        self.small = self.reference("normal-dedup-4g", 4)
        self.large = self.reference("normal-dedup", 8)
        self.args = Namespace(
            repo=self.repo,
            config_path="kmhv3.py",
            benchmark_type="gap-1.0c",
            checkpoint_path="",
            json_path="",
            specific_benchmarks="",
            workload_list=None,
            build_type="fast",
            extra_args="--pf-matrix-shadow",
            gcbv_ref_so="",
            local_jobs=1,
            distributed_servers="",
            distributed_jobs_per_server=32,
            enable_dip=False,
            enable_tea=False,
            enable_bpu_profiler=False,
            report_simulator_speed=False,
            dry_run=False,
            check_result=True,
        )
        (self.repo / "kmhv3.py").touch()

    def reference(self, name, ram):
        ref = self.repo / name / "ref.so"
        ref.parent.mkdir()
        ref.touch()
        Path(str(ref) + ".config").write_text(
            f"CONFIG_MSIZE={ram << 30:#x}\n"
            + ("CONFIG_ENABLE_MEM_DEDUP=y\n" if "dedup" in name else "")
        )
        (ref.parent / "manifest.json").write_text(
            json.dumps(
                {
                    "variant": name,
                    "commit": "fixed",
                    "dependencies": {},
                    "register_size": 1376,
                    "lock_sha256": "same",
                }
            )
        )
        return ref

    def test_mixed_jobs_and_archive(self):
        root = self.repo / "checkpoint"
        weights = self.repo / "weights.json"
        data = {}
        for name, size in (("bfs_a", 4), ("sssp_b", 8), ("bfs_c", 4)):
            data[name] = {"points": {"1": 1}, "guest_ram_gib": size, "insts": 100}
            image = root / name / "1" / "input.zstd"
            image.parent.mkdir(parents=True)
            image.touch()
        weights.write_text(json.dumps(data))
        profile = benchmarks.BenchmarkProfile("gap-1.0c", root, weights, mode="gap")
        with (
            mock.patch.dict("os.environ", GAP_4G_REF_ROOT=str(self.repo)),
            mock.patch.object(run_perf_ci, "resolve_benchmark", return_value=profile),
            mock.patch.object(
                run_perf_ci.subprocess,
                "check_output",
                side_effect=[str(self.normal), str(self.small), str(self.large)],
            ),
            mock.patch.object(
                run_perf_ci, "create_archive", return_value=self.repo
            ) as archive,
            mock.patch.object(run_perf_ci, "run_jobs", return_value=[]) as run_jobs,
            mock.patch.object(run_perf_ci, "verify_results", return_value=0),
        ):
            self.assertEqual(run_perf_ci.run(self.args), 0)
        self.assertIsNone(archive.call_args.args[5])
        self.assertEqual(run_jobs.call_args.kwargs["fallback_to_local"], 0)
        jobs, config, _ = run_jobs.call_args.args
        self.assertEqual(config.jobs_per_server, 16)
        self.assertEqual(len(jobs), 3)
        for job, ram, ref, budget in zip(
            jobs, (4, 8, 4), (self.small, self.large, self.small), (7, 12, 7)
        ):
            self.assertEqual(job.env["GCBV_REF_SO"], str(ref))
            self.assertEqual(job.host_memory_gib, budget)
            self.assertIn(f"--mem-size={ram}GB", job.command)
            self.assertIn("--warmup-insts-no-switch=20001024", job.command)
            self.assertIn("--maxinsts=40001152", job.command)
            self.assertEqual(job.command.count("--enable-mem-dedup"), 1)
            self.assertEqual(job.command.count("--pf-matrix-shadow"), 1)
            self.assertTrue((self.repo / f"ref-manifest-{ram}g.json").is_file())

    def test_wrong_window_or_mixed_release(self):
        with mock.patch.object(
            gap_refs.subprocess, "check_output", return_value=str(self.large)
        ):
            Path(str(self.large) + ".config").write_text(
                "CONFIG_ENABLE_MEM_DEDUP=y\nCONFIG_MSIZE=0x100000000\n"
            )
            with self.assertRaisesRegex(ValueError, "Incompatible"):
                gap_refs.resolve_gap_refs(self.repo, {8}, self.normal, "")
            manifest = self.large.parent / "manifest.json"
            data = json.loads(manifest.read_text())
            manifest.write_text(json.dumps({**data, "commit": "different"}))
            with self.assertRaisesRegex(ValueError, "commit"):
                gap_refs.resolve_gap_refs(self.repo, {8}, self.normal, "")

    def test_legacy_and_custom(self):
        self.resolver.unlink()
        refs, cow = gap_refs.resolve_gap_refs(self.repo, {4, 8}, self.normal, "")
        self.assertFalse(cow)
        self.assertEqual(refs, {4: self.normal, 8: self.normal})
        with self.assertRaisesRegex(ValueError, "private memory"):
            gap_refs.resolve_gap_refs(self.repo, {4, 8}, self.large, str(self.large))

    def test_reject_manual_overrides(self):
        profile = benchmarks.resolve_benchmark("gap-1.0c")
        for arg in (
            "--mem-size=8GB",
            "--enable-mem-dedup",
            "--difftest-ref-so=x",
            "--disable-difftest",
            "--smt",
            "--maxinsts=5",
        ):
            self.args.extra_args = arg
            with self.assertRaisesRegex(ValueError, "fixed single-core"):
                run_perf_ci.prepare_command(self.repo, profile, self.args)
