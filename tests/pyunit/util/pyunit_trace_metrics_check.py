"""Test trace archive ROI parsing, aggregation, and CI summary export."""

import json
import math
import os
from pathlib import Path
import stat
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

try:
    import yaml
except ImportError:  # pragma: no cover
    yaml = None

sys.path.insert(
    0, str(Path(__file__).resolve().parents[3] / "util/xs_scripts")
)
from ci import trace_metrics as metrics  # noqa: E402
from ci import trace_report  # noqa: E402

REPO = Path(__file__).resolve().parents[3]
SUITE = "trace-cbp-0.3c"
GOOGLE_SUITE = "trace-google-0.3c"
BEGIN = "---------- Begin Simulation Statistics ----------\n"
END = "---------- End Simulation Statistics ----------\n"
CPU = "system.cpu."


def block(values):
    return (
        BEGIN
        + "".join(f"{key} {value} # stat\n" for key, value in values.items())
        + END
    )


class ArchiveFixture(unittest.TestCase):
    def setUp(self):
        temporary = TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)

    def archive(
        self,
        name,
        rows,
        *,
        parent=None,
        expected=None,
        commit="1234567890abcdef",
        timestamp="20261101_130000",
        branch="xs-dev",
        benchmark_type=SUITE,
        extra_args="",
    ):
        archive = (parent or self.root) / name
        archive.mkdir(parents=True)
        (archive / "metadata.txt").write_text(
            f"commit: {commit}\ncommit_short: {commit[:8]}\n"
            f"branch: {branch}\ntimestamp: {timestamp}\n"
            f"config_name: kmhv3\nbenchmark_type: {benchmark_type}\n"
            f"run_number: 42\nworkflow_run_id: 999\n"
            f"coverage: {len(rows)}/{len(rows)}\n"
            f"checkpoint_root: /nfs/private/checkpoints\n"
            f"distributed_servers: node001,node002\n"
            f"extra_args: {extra_args}\n- sample: ignored issue\n",
            encoding="utf-8",
        )
        expected = list(rows) if expected is None else expected
        (archive / "checkpoints.lst").write_text(
            "".join(f"{trace} sample.gz 0 50 50 1000\n" for trace in expected),
            encoding="utf-8",
        )
        (archive / "passed.lst").write_text(
            "\n".join(rows) + "\n", encoding="utf-8"
        )
        for trace, ipc in rows.items():
            path = archive / "spec_all" / trace / "stats.txt"
            path.parent.mkdir(parents=True)
            warmup_block = block(
                {
                    "simInsts": 100,
                    CPU + "numCycles": 100,
                    "hostSeconds": 1,
                    "simTicks": 100,
                    "finalTick": 100,
                }
            )
            roi_block = block(
                {
                    "simInsts": 1000,
                    CPU + "numCycles": 1000 / ipc,
                    "hostSeconds": 2,
                    "simTicks": 1000,
                    "finalTick": 1100,
                    CPU + "branchPred.branchClassCountsTotal": 10 * ipc,
                    CPU + "commit.branchMispredicts": 6 * ipc,
                    CPU + "branchPred.mbtb.allBranchMissTakens": 3 * ipc,
                    CPU + "fetch.nisnDist::mean": ipc,
                    CPU + "icache.demandMisses::total": 2 * ipc,
                    CPU + "dcache.demandMisses::total": 5 * ipc,
                    "system.l2.demandMisses::cpu.inst": ipc,
                    CPU + "iew.dispatchedInsts": 1200,
                    CPU + "fetch.fetchBubbles": 300,
                    CPU + "fetch.fetchBubbles_max": 20,
                    CPU + "commit.recovery_bubble": 40,
                    CPU + "scheduler.exec_stall_cycle": 80,
                    CPU + "scheduler.memstall_any_load": 25,
                    CPU + "scheduler.memstall_any_store": 5,
                }
            )
            path.write_text(warmup_block + roi_block, encoding="utf-8")
        return archive


class TraceMetricsTest(ArchiveFixture):
    def test_manifest_parsing_and_public_sanitization(self):
        archive = self.archive("window", {"int_a": 1, "int_b": 2})
        manifest = archive / "checkpoints.lst"
        manifest.write_text(
            "# window_cap: 130M instructions\n"
            "# generated_from: /nfs/private/source\n"
            "# policy: /nfs/private/policy.txt\n"
            "   #    \n"
            "int_a sample.gz 100 45 5 1000\n"
            "# policy: split the window between warmup and sample\n"
            "int_b sample.gz 0 40 10 1000\n"
            "missing_trace sample.gz 0 40 10 1000\n"
            "legacy sample.gz\n",
            encoding="utf-8",
        )
        (archive / "passed.lst").write_text(
            "int_a\nint_b\nmissing_trace\n", encoding="utf-8"
        )
        summary = metrics.export_archive_summary(archive)
        metrics.validate_public_summary(summary, require_scorable=True)
        self.assertEqual(
            summary["schema_version"], metrics.SUMMARY_SCHEMA_VERSION
        )
        self.assertEqual(summary["aggregation_mode"], "unweighted")
        self.assertNotIn("slices", summary)
        self.assertNotIn("traces", summary)
        self.assertEqual(
            summary["failed_traces"]["missing_trace"], "missing stats.txt"
        )
        self.assertEqual(
            summary["manifest"]["notes"],
            [
                "window_cap: 130M instructions",
                "policy: split the window between warmup and sample",
            ],
        )
        self.assertEqual(
            summary["manifest"]["window_stats"],
            {
                "min_warmup": 50,
                "max_warmup": 50,
                "min_sample": 1000,
                "max_sample": 1000,
                "min_total": 1050,
                "max_total": 1050,
            },
        )
        # No internal NFS paths, temp paths, hosts, CLI args, or cache fields.
        dumped = json.dumps(summary, allow_nan=False)
        for secret in (
            "/nfs/",
            str(self.root),
            "checkpoint_root",
            "distributed_servers",
            "extra_args",
            "cache_signature",
            "archive_dir",
        ):
            self.assertNotIn(secret, dumped)
        self.assertEqual(
            set(summary["run"]), set(metrics.PUBLIC_METADATA_KEYS)
        )
        self.assertNotIn("sample", summary["run"])
        self.assertAlmostEqual(
            summary["categories"]["int"]["ipc"], math.sqrt(2)
        )

    def test_final_complete_dump_and_sliced_l2(self):
        path = self.root / "stats.txt"
        roi = {
            "simInsts": 2000,
            CPU + "numCycles": 1000,
            "hostSeconds": 8,
            "simTicks": 2000,
            "finalTick": 2100,
            CPU + "branchPred.branchClassCountsTotal": 10,
            CPU + "commit.branchMispredicts": "nan",
            CPU + "fetch.icacheStallCycles": 100,
            CPU + "fetch.nisnDist::mean": "inf",
            CPU + "iew.dispatchedInsts": 2300,
            CPU + "fetch.fetchBubbles": 800,
            CPU + "fetch.fetchBubbles_max": 50,
            CPU + "commit.recovery_bubble": 100,
            CPU + "scheduler.exec_stall_cycle": 200,
            CPU + "scheduler.memstall_any_load": 70,
            CPU + "scheduler.memstall_any_store": 30,
            CPU + "traceReader.stats.bufferUnderruns": 0,
            "system.l2.demandMisses::cpu.inst": 900,
        }
        for index in range(4):
            prefix = f"system.l2_wrappers.slices{index}.inner_cache."
            roi[prefix + "demandMisses::cpu.inst"] = index + 1
            roi[prefix + "demandMisses::cpu.data"] = (index + 1) * 2
            roi[prefix + "demandMisses::total"] = (index + 1) * 3
        path.write_text(
            block({"hostSeconds": 2, "simTicks": 100, "finalTick": 100})
            + block(roi)
            + BEGIN
            + "simInsts 99\n",
            encoding="utf-8",
        )
        parsed = metrics.parse_trace_stats_file(path)
        self.assertEqual(set(parsed), {*metrics.METRIC_AGG, "num_dumps"})
        # Multi-dump without tick fields does not sum cumulative hostSeconds.
        no_tick = self.root / "no_tick_host.txt"
        no_tick.write_text(
            block({"hostSeconds": 5})
            + block(
                {"simInsts": 1000, CPU + "numCycles": 500, "hostSeconds": 9}
            ),
            encoding="utf-8",
        )
        self.assertIsNone(
            metrics.parse_trace_stats_file(no_tick)["total_host_seconds"]
        )
        expected = {
            "num_dumps": 2,
            "ipc": 2,
            "cpi": 0.5,
            "sim_insts": 2000,
            "num_cycles": 1000,
            "roi_host_seconds": 8,
            "total_host_seconds": 10,
            "host_kips": 0.25,
            "branch_mpki": 5,
            "commit_branch_mpki": None,
            "fetch_nisn_mean": None,
            "l1i_mpki": None,
            "l2_inst_mpki": 5,
            "l2_data_mpki": 10,
            "l2_total_mpki": 15,
            "td_retiring": 0.25,
            "td_frontend": 0.1,
            "td_frontend_latency": 0.05,
            "td_bad_spec": 0.05,
            "td_backend": 0.6,
            "td_core_bound": 0.3,
            "td_mem_bound": 0.3,
            "icache_stall_ratio": 0.1,
            "buffer_underruns": 0,
        }
        for key, value in expected.items():
            with self.subTest(metric=key):
                if value is None:
                    self.assertIsNone(parsed[key])
                else:
                    self.assertAlmostEqual(parsed[key], value)

    def test_l2_fallback_and_nonfinite_or_zero_inputs(self):
        path = self.root / "stats.txt"
        row = {
            "simInsts": 1000,
            CPU + "numCycles": 500,
            "hostSeconds": 0,
            "system.l2.demandMisses::cpu.inst": 8,
            "system.l2.demandMisses::cpu.data": "inf",
            "system.l2.demandMisses::total": 16,
            CPU + "committedInsts": "nan",
        }
        path.write_text(block({}) + block(row), encoding="utf-8")
        parsed = metrics.parse_trace_stats_file(path)
        self.assertEqual(parsed["l2_inst_mpki"], 8)
        self.assertEqual(parsed["l2_total_mpki"], 16)
        for key in (
            "l2_data_mpki",
            "host_kips",
            "total_host_seconds",
            "td_retiring",
        ):
            self.assertIsNone(parsed[key])
        # Classic single-core L2 hierarchy uses system.l2_caches.* stats.
        classic = self.root / "classic_l2.txt"
        classic.write_text(
            block(
                {
                    "simInsts": 1000,
                    CPU + "numCycles": 500,
                    "system.l2_caches.demandMisses::cpu.inst": 2,
                    "system.l2_caches.demandMisses::cpu.data": 5,
                    "system.l2_caches.demandMisses::total": 7,
                }
            ),
            encoding="utf-8",
        )
        classic_parsed = metrics.parse_trace_stats_file(classic)
        self.assertAlmostEqual(classic_parsed["l2_inst_mpki"], 2.0)
        self.assertAlmostEqual(classic_parsed["l2_data_mpki"], 5.0)
        self.assertAlmostEqual(classic_parsed["l2_total_mpki"], 7.0)
        # Single-slice aligned L2 uses unnumbered system.l2_wrappers.slices.*
        single_slice = self.root / "single_slice_l2.txt"
        single_slice.write_text(
            block(
                {
                    "simInsts": 1000,
                    CPU + "numCycles": 500,
                    "system.l2_wrappers.slices.inner_cache."
                    "demandMisses::cpu.inst": 3,
                    "system.l2_wrappers.slices.inner_cache."
                    "demandMisses::cpu.data": 4,
                    "system.l2_wrappers.slices.inner_cache."
                    "demandMisses::total": 7,
                }
            ),
            encoding="utf-8",
        )
        single_parsed = metrics.parse_trace_stats_file(single_slice)
        self.assertAlmostEqual(single_parsed["l2_inst_mpki"], 3.0)
        self.assertAlmostEqual(single_parsed["l2_data_mpki"], 4.0)
        self.assertAlmostEqual(single_parsed["l2_total_mpki"], 7.0)

    def test_rejects_incomplete_or_invalid_roi(self):
        path = self.root / "stats.txt"
        for contents in (
            BEGIN + "simInsts 1000\n",
            END,
            block({"simInsts": 0, CPU + "numCycles": 100}),
            block({"simInsts": 100, CPU + "numCycles": "nan"}),
            block({"simInsts": 100}),
        ):
            with self.subTest(contents=contents):
                path.write_text(contents, encoding="utf-8")
                with self.assertRaises(ValueError):
                    metrics.parse_trace_stats_file(path)

    def test_weighted_aggregation_ci_score_and_slices(self):
        archive = self.archive(
            "weighted",
            {"a1": 1, "a2": 4, "b1": 7},
            benchmark_type=GOOGLE_SUITE,
        )
        weights = {
            "workloads": {
                "a": {
                    "a1": {"rv64_weight": 0.2},
                    "a2": {"rv64_weight": 0.6},
                    "a3": {"rv64_weight": 0.2},
                },
                "b": {"b1": {"rv64_weight": 1.0}},
                "c": {"c1": {"rv64_weight": 1.0}},
            },
        }
        (archive / "cluster.json").write_text(
            json.dumps(weights), encoding="utf-8"
        )
        path = archive / "spec_all/a1/stats.txt"
        path.write_text(
            path.read_text(encoding="utf-8").replace(
                CPU + "icache.demandMisses::total 2", "unused"
            ),
            encoding="utf-8",
        )
        summary = metrics.export_archive_summary(archive)
        metrics.validate_public_summary(summary, require_scorable=True)
        hand_a = 0.8 / (0.2 / 1 + 0.6 / 4)
        self.assertEqual(summary["aggregation_mode"], "weighted")
        self.assertTrue(summary["complete"])
        self.assertEqual(summary["scorable_count"], 3)
        self.assertEqual(summary["categories"], {})
        self.assertEqual(set(summary["slices"]), {"a1", "a2", "b1"})
        self.assertEqual(summary["slices"]["a1"]["workload"], "a")
        self.assertAlmostEqual(summary["slices"]["a1"]["rv64_weight"], 0.2)
        self.assertNotIn("a3", summary["slices"])
        self.assertNotIn("c", summary["workloads"])
        a = summary["workloads"]["a"]
        self.assertAlmostEqual(a["ipc"], hand_a)
        self.assertAlmostEqual(a["cpi"], (0.2 + 0.6 / 4) / 0.8)
        self.assertAlmostEqual(a["weight_coverage"], 0.8)
        self.assertAlmostEqual(a["selected_weight"], 0.8)
        self.assertAlmostEqual(a["total_weight"], 1.0)
        self.assertAlmostEqual(a["branch_mpki"], (0.2 * 10 + 0.6 * 40) / 0.8)
        self.assertAlmostEqual(a["l1i_mpki"], 8)
        self.assertEqual(a["sim_insts"], 2000)
        self.assertEqual(summary["overall"]["sim_insts"], 3000)
        self.assertAlmostEqual(
            summary["overall"]["num_cycles"], 1250 + 1000 / 7
        )
        # Slot-weighted workload td_frontend: (0.2*1*0.0375 + 0.6*0.25*0.15)
        # / (0.2*1 + 0.6*0.25) = 0.03 / 0.35
        self.assertAlmostEqual(a["td_frontend"], 0.03 / 0.35)
        # Cycle-weighted fetch_nisn_mean:
        # (0.2*1*1 + 0.6*0.25*4) / (0.2*1 + 0.6*0.25) = 0.8 / 0.35
        self.assertAlmostEqual(a["fetch_nisn_mean"], 0.8 / 0.35)
        self.assertAlmostEqual(
            summary["overall"]["ipc"], math.sqrt(hand_a * 7)
        )
        # Missing SimPoint weights on a known weighted suite raises ValueError.
        no_w_arch = self.archive(
            "missing_weights", {"a1": 2}, benchmark_type=GOOGLE_SUITE
        )
        with patch.object(
            metrics,
            "resolve_benchmark",
            return_value=type(
                "Profile", (), {"weights": self.root / "nonexistent.json"}
            )(),
        ):
            with self.assertRaisesRegex(
                ValueError, "missing SimPoint weights"
            ):
                metrics.export_archive_summary(no_w_arch)
        self.assertAlmostEqual(
            summary["overall"]["ipc_arith"], (hand_a + 7) / 2
        )
        # ci_score matches legacy trace_report.py score.txt formula exactly.
        expected_ci_ipc = (0.2 / 0.8 * 1 + 0.6 / 0.8 * 4 + 7) / 2
        expected_ci_br = (0.2 / 0.8 * 6 + 0.6 / 0.8 * 24 + 42) / 2
        self.assertAlmostEqual(summary["ci_score"]["ipc"], expected_ci_ipc)
        self.assertAlmostEqual(
            summary["ci_score"]["branch_mpki"], expected_ci_br
        )
        out = subprocess.check_output(
            [
                sys.executable,
                "-m",
                "util.xs_scripts.ci.trace_report",
                GOOGLE_SUITE,
                str(archive),
            ],
            cwd=REPO,
            text=True,
        )
        self.assertIn(f"{expected_ci_ipc:.6f}", out)
        self.assertIn(f"{expected_ci_br:.6f}", out)
        json.dumps(summary, allow_nan=False)

    def test_topdown_native_ops_width_and_zero_miss_recovery(self):
        cfg = self.root / "config.ini"
        cfg.write_text("[system.cpu]\ndecodeWidth=6\n", encoding="utf-8")
        path = self.root / "stats.txt"
        b0 = block(
            {
                "simInsts": 100,
                CPU + "numCycles": 100,
                "hostSeconds": 5,
                "simTicks": 100,
                "finalTick": 100,
            }
        )
        b1 = block(
            {
                "simInsts": 100,
                CPU + "numCycles": 100,
                "hostSeconds": 9,
                "simTicks": 200,
                "finalTick": 200,
            }
        )
        roi = block(
            {
                "simInsts": 600,
                CPU + "numCycles": 100,
                "hostSeconds": 4,
                "simTicks": 300,
                "finalTick": 500,
                CPU + "committedOps": 600,
                CPU + "committedInsts": 300,
                CPU + "iew.dispatchedOps": 500,
                CPU + "iew.dispatchedInsts": 900,
                CPU + "fetch.fetchBubbles": 60,
                CPU + "fetch.fetchBubbles_max": 20,
                CPU + "commit.recovery_bubble": 10,
                CPU + "scheduler.exec_stall_cycle": 0,
                CPU + "scheduler.memstall_any_load": 0,
                CPU + "scheduler.memstall_any_store": 0,
                CPU + "icache.demandAccesses::total": 500,
                CPU + "icache.demandHits::total": 500,
                "system.l2_wrappers.slices0.inner_cache.demandMisses::cpu.data": 12,
                "system.l2_wrappers.slices0.inner_cache.demandMisses::total": 12,
            }
        )
        path.write_text(b0 + b1 + roi, encoding="utf-8")
        parsed = metrics.parse_trace_stats_file(path)
        self.assertAlmostEqual(parsed["td_retiring"], 1.0)
        self.assertAlmostEqual(parsed["td_frontend"], 0.1)
        self.assertAlmostEqual(parsed["td_bad_spec"], 0.0)
        self.assertAlmostEqual(parsed["td_backend"], -0.1)
        self.assertIsNone(parsed["td_core_bound"])
        self.assertIsNone(parsed["td_mem_bound"])
        self.assertEqual(parsed["l1i_mpki"], 0.0)
        self.assertEqual(parsed["l2_inst_mpki"], 0.0)
        self.assertEqual(parsed["icache_stall_ratio"], 0.0)
        self.assertIsNone(parsed["l1d_mpki"])
        self.assertAlmostEqual(parsed["total_host_seconds"], 13.0)

        # Zero-omitted traceMetaCleanupSquash* recover when traceReader exists,
        # while explicit nan icacheStallCycles stays None.
        tr_path = self.root / "trace_zero_stats.txt"
        tr_path.write_text(
            block(
                {
                    "simInsts": 1000,
                    CPU + "numCycles": 500,
                    CPU + "fetch.cycles": 500,
                    CPU + "fetch.icacheStallCycles": "nan",
                    CPU + "traceReader.stats.bufferUnderruns": 0,
                }
            ),
            encoding="utf-8",
        )
        tr_parsed = metrics.parse_trace_stats_file(tr_path)
        self.assertIsNone(tr_parsed["icache_stall_ratio"])
        self.assertEqual(tr_parsed["trace_meta_cleanup_calls"], 0.0)
        self.assertEqual(tr_parsed["trace_meta_cleanup_entries"], 0.0)

        # Native Topdown fields take precedence over counters.
        native_path = self.root / "native_stats.txt"
        native_path.write_text(
            block(
                {
                    "simInsts": 1000,
                    CPU + "numCycles": 500,
                    CPU + "baseRetiring": 0.42,
                    CPU + "frontendBound": 0.18,
                    CPU + "frontendLatencyBound": 0.09,
                    CPU + "badSpecBound": 0.05,
                    CPU + "backendBound": 0.35,
                    CPU + "coreBound": 0.21,
                    CPU + "memoryBound": 0.14,
                }
            ),
            encoding="utf-8",
        )
        native = metrics.parse_trace_stats_file(native_path)
        self.assertAlmostEqual(native["td_retiring"], 0.42)
        self.assertAlmostEqual(native["td_core_bound"], 0.21)
        self.assertAlmostEqual(native["td_mem_bound"], 0.14)

    def test_roi_reset_bounds_markers_symlinks_and_atomic_write(self):
        archive = self.archive(
            "roi",
            {
                "warmup_only": 2,
                "unreset_cum": 2,
                "mid_roi_reset": 2,
                "silent_second_reset": 2,
                "missing_ticks": 2,
                "periodic_roi": 2,
                "early_eof": 2,
                "over_window": 2,
                "mild_eof": 2,
                "running_job": 2,
                "good": 2,
            },
        )
        (archive / "passed.lst").unlink()
        for name in (
            "warmup_only",
            "unreset_cum",
            "mid_roi_reset",
            "silent_second_reset",
            "missing_ticks",
            "periodic_roi",
            "early_eof",
            "over_window",
            "mild_eof",
            "good",
        ):
            (archive / "spec_all" / name / "completed").touch()
        (archive / "spec_all/running_job/running").touch()
        (archive / "spec_all/warmup_only/stats.txt").write_text(
            block({"simInsts": 100, CPU + "numCycles": 50}), encoding="utf-8"
        )
        # Two cumulative dumps from tick 0 without stats reset must fail.
        (archive / "spec_all/unreset_cum/stats.txt").write_text(
            block(
                {
                    "simInsts": 100,
                    CPU + "numCycles": 50,
                    "simTicks": 100,
                    "finalTick": 100,
                }
            )
            + block(
                {
                    "simInsts": 1000,
                    CPU + "numCycles": 500,
                    "simTicks": 1100,
                    "finalTick": 1100,
                }
            ),
            encoding="utf-8",
        )
        # A second reset inside the ROI (truncating to 995 insts) must fail.
        (archive / "spec_all/mid_roi_reset/stats.txt").write_text(
            block(
                {
                    "simInsts": 100,
                    CPU + "numCycles": 50,
                    "simTicks": 100,
                    "finalTick": 100,
                }
            )
            + block(
                {
                    "simInsts": 5,
                    CPU + "numCycles": 5,
                    "simTicks": 5,
                    "finalTick": 105,
                }
            )
            + block(
                {
                    "simInsts": 995,
                    CPU + "numCycles": 500,
                    "simTicks": 995,
                    "finalTick": 1100,
                }
            ),
            encoding="utf-8",
        )
        # Silent second reset 5 insts after warmup (no dump at tick 105) fails.
        (archive / "spec_all/silent_second_reset/stats.txt").write_text(
            block(
                {
                    "simInsts": 100,
                    CPU + "numCycles": 50,
                    "simTicks": 100,
                    "finalTick": 100,
                }
            )
            + block(
                {
                    "simInsts": 995,
                    CPU + "numCycles": 500,
                    "simTicks": 995,
                    "finalTick": 1100,
                }
            ),
            encoding="utf-8",
        )
        # Missing tick fields prevent verifying reset after warmup.
        (archive / "spec_all/missing_ticks/stats.txt").write_text(
            block({"simInsts": 100, CPU + "numCycles": 50})
            + block({"simInsts": 1000, CPU + "numCycles": 500}),
            encoding="utf-8",
        )
        # Periodic ROI dump after warmup reset must succeed.
        (archive / "spec_all/periodic_roi/stats.txt").write_text(
            block(
                {
                    "simInsts": 100,
                    CPU + "numCycles": 50,
                    "simTicks": 100,
                    "finalTick": 100,
                }
            )
            + block(
                {
                    "simInsts": 500,
                    CPU + "numCycles": 250,
                    "simTicks": 500,
                    "finalTick": 600,
                }
            )
            + block(
                {
                    "simInsts": 1000,
                    CPU + "numCycles": 500,
                    "simTicks": 1000,
                    "finalTick": 1100,
                }
            ),
            encoding="utf-8",
        )
        (archive / "spec_all/early_eof/stats.txt").write_text(
            block(
                {
                    "simInsts": 100,
                    CPU + "numCycles": 50,
                    "simTicks": 100,
                    "finalTick": 100,
                }
            )
            + block(
                {
                    "simInsts": 500,
                    CPU + "numCycles": 250,
                    "simTicks": 500,
                    "finalTick": 600,
                }
            ),
            encoding="utf-8",
        )
        (archive / "spec_all/over_window/stats.txt").write_text(
            block(
                {
                    "simInsts": 100,
                    CPU + "numCycles": 50,
                    "simTicks": 100,
                    "finalTick": 100,
                }
            )
            + block(
                {
                    "simInsts": 1100,
                    CPU + "numCycles": 550,
                    "simTicks": 1100,
                    "finalTick": 1200,
                }
            ),
            encoding="utf-8",
        )
        (archive / "spec_all/mild_eof/stats.txt").write_text(
            block(
                {
                    "simInsts": 100,
                    CPU + "numCycles": 50,
                    "simTicks": 100,
                    "finalTick": 100,
                }
            )
            + block(
                {
                    "simInsts": 999,
                    CPU + "numCycles": 500,
                    "simTicks": 999,
                    "finalTick": 1099,
                }
            ),
            encoding="utf-8",
        )
        # Historical spec_all/spec_all loop and escaping symlink.
        (archive / "spec_all/spec_all").symlink_to(archive / "spec_all")
        outside = self.root / "outside"
        outside.mkdir()
        (outside / "stats.txt").write_text(
            block({"simInsts": 100, CPU + "numCycles": 50})
            + block({"simInsts": 1000, CPU + "numCycles": 500}),
            encoding="utf-8",
        )
        (archive / "spec_all/escape").symlink_to(outside)

        summary = metrics.export_archive_summary(archive)
        self.assertEqual(
            sorted(summary["workloads"]), ["good", "mild_eof", "periodic_roi"]
        )
        self.assertIn("warmup_only", summary["failed_traces"])
        self.assertIn("not reset", summary["failed_traces"]["unreset_cum"])
        self.assertIn("not reset", summary["failed_traces"]["mid_roi_reset"])
        self.assertIn(
            "not reset", summary["failed_traces"]["silent_second_reset"]
        )
        self.assertIn(
            "missing ticks", summary["failed_traces"]["missing_ticks"]
        )
        self.assertIn("ended early", summary["failed_traces"]["early_eof"])
        self.assertIn("exceeded", summary["failed_traces"]["over_window"])
        self.assertEqual(
            summary["failed_traces"]["running_job"], "run in progress"
        )
        self.assertEqual(
            summary["workloads"]["mild_eof"]["roi_shortfall_insts"], 1
        )
        self.assertNotIn("spec_all", summary["workloads"])
        self.assertNotIn("escape", summary["workloads"])

        # Permission preservation and symlink refusal on atomic write.
        old_umask = os.umask(0o022)
        self.addCleanup(os.umask, old_umask)
        target_json = self.root / "shared.json"
        metrics.write_json_atomic(target_json, {"ok": 1})
        self.assertEqual(stat.S_IMODE(target_json.stat().st_mode), 0o644)
        os.chmod(target_json, 0o640)
        metrics.write_json_atomic(target_json, {"ok": 2})
        self.assertEqual(stat.S_IMODE(target_json.stat().st_mode), 0o640)
        link = self.root / "link.json"
        link.symlink_to(target_json)
        with self.assertRaises(ValueError):
            metrics.write_json_atomic(link, {"ok": 3})

    def test_config_ini_and_extra_args_window_overrides(self):
        # Relative stats path resolves sibling config.ini decodeWidth.
        run_dir = self.root / "rel_run"
        run_dir.mkdir()
        (run_dir / "config.ini").write_text(
            "[system.cpu]\ndecodeWidth=6\nwarmupInstCount=100\n"
            "max_insts_any_thread=700\n",
            encoding="utf-8",
        )
        (run_dir / "stats.txt").write_text(
            block(
                {
                    "simInsts": 600,
                    CPU + "numCycles": 100,
                    CPU + "committedOps": 600,
                }
            ),
            encoding="utf-8",
        )
        old_cwd = os.getcwd()
        os.chdir(self.root)
        try:
            rel_parsed = metrics.parse_trace_stats_file(
                Path("rel_run/stats.txt")
            )
            width, warm, max_i = metrics.read_cpu_config(
                Path("rel_run/stats.txt")
            )
        finally:
            os.chdir(old_cwd)
        self.assertAlmostEqual(rel_parsed["td_retiring"], 1.0)
        self.assertEqual((width, warm, max_i), (6, 100, 700))

        # config.ini overrides manifest/extra_args; max_insts=0 means unlimited.
        cfg_arch = self.archive(
            "cfg_win", {"int_a": 2}, extra_args="--maxinsts=600"
        )
        (cfg_arch / "spec_all/int_a/config.ini").write_text(
            "[system.cpu]\ndecodeWidth=8\nwarmupInstCount=200\n"
            "max_insts_any_thread=500\n",
            encoding="utf-8",
        )
        (cfg_arch / "spec_all/int_a/stats.txt").write_text(
            block(
                {
                    "simInsts": 200,
                    CPU + "numCycles": 100,
                    "simTicks": 200,
                    "finalTick": 200,
                }
            )
            + block(
                {
                    "simInsts": 300,
                    CPU + "numCycles": 150,
                    "simTicks": 300,
                    "finalTick": 500,
                }
            ),
            encoding="utf-8",
        )
        cfg_sum = metrics.export_archive_summary(cfg_arch)
        self.assertTrue(cfg_sum["complete"])
        self.assertEqual(
            cfg_sum["workloads"]["int_a"]["expected_warmup_insts"], 200
        )
        self.assertEqual(
            cfg_sum["workloads"]["int_a"]["expected_sample_insts"], 300
        )
        self.assertEqual(
            cfg_sum["manifest"]["window_stats"],
            {
                "min_warmup": 200,
                "max_warmup": 200,
                "min_sample": 300,
                "max_sample": 300,
                "min_total": 500,
                "max_total": 500,
            },
        )

        # Extra-args parser handles -I=600, -I0, --, and warmup-only override.
        self.assertEqual(
            metrics.extra_args_window_overrides("-I=600 -- --maxinsts=999"),
            (None, 600, True),
        )
        self.assertEqual(
            metrics.extra_args_window_overrides("-I0"), (None, None, True)
        )
        self.assertEqual(
            metrics.extra_args_window_overrides(
                "--warmup-insts-no-switch=400"
            ),
            (400, None, False),
        )
        warm_only = self.archive(
            "warm_only",
            {"int_a": 2},
            extra_args="--warmup-insts-no-switch=400",
        )
        # Base manifest is 100 + 1000 = 1100; warmup=400 => sample=700.
        (warm_only / "spec_all/int_a/stats.txt").write_text(
            block(
                {
                    "simInsts": 400,
                    CPU + "numCycles": 200,
                    "simTicks": 400,
                    "finalTick": 400,
                }
            )
            + block(
                {
                    "simInsts": 700,
                    CPU + "numCycles": 350,
                    "simTicks": 700,
                    "finalTick": 1100,
                }
            ),
            encoding="utf-8",
        )
        with patch.object(
            metrics,
            "_parse_checkpoints_file",
            wraps=metrics._parse_checkpoints_file,
        ) as parse_manifest:
            warm_sum = metrics.export_archive_summary(warm_only)
        parse_manifest.assert_called_once()
        self.assertTrue(warm_sum["complete"])
        self.assertEqual(
            warm_sum["workloads"]["int_a"]["expected_sample_insts"], 700
        )
        self.assertEqual(
            warm_sum["manifest"]["window_stats"]["max_sample"], 700
        )

        # Partial config.ini (warmup only, different from manifest warmup)
        # resolves total from manifest (1100) and subtracts eff_warmup (400) => 700.
        partial_cfg = self.archive("partial_cfg", {"int_a": 2})
        (partial_cfg / "spec_all/int_a/config.ini").write_text(
            "[system.cpu]\nwarmupInstCount=400\n", encoding="utf-8"
        )
        (partial_cfg / "spec_all/int_a/stats.txt").write_text(
            block(
                {
                    "simInsts": 400,
                    CPU + "numCycles": 200,
                    "simTicks": 400,
                    "finalTick": 400,
                }
            )
            + block(
                {
                    "simInsts": 700,
                    CPU + "numCycles": 350,
                    "simTicks": 700,
                    "finalTick": 1100,
                }
            ),
            encoding="utf-8",
        )
        partial_sum = metrics.export_archive_summary(partial_cfg)
        self.assertTrue(partial_sum["complete"])
        self.assertEqual(
            partial_sum["workloads"]["int_a"]["expected_sample_insts"], 700
        )
        self.assertEqual(
            partial_sum["manifest"]["window_stats"]["max_sample"], 700
        )
        # Unchanged warmup in partial config.ini still yields sample 1000.
        same_warm = self.archive("same_warm_cfg", {"int_a": 2})
        (same_warm / "spec_all/int_a/config.ini").write_text(
            "[system.cpu]\nwarmupInstCount=100\n", encoding="utf-8"
        )
        same_warm_sum = metrics.export_archive_summary(same_warm)
        self.assertTrue(same_warm_sum["complete"])
        self.assertEqual(
            same_warm_sum["workloads"]["int_a"]["expected_sample_insts"], 1000
        )

        # Finite max_insts equal to warmup (sample=0) fails instead of bypass.
        zero_win = self.archive("zero_win", {"int_a": 2})
        (zero_win / "spec_all/int_a/config.ini").write_text(
            "[system.cpu]\nwarmupInstCount=1000\nmax_insts_any_thread=1000\n",
            encoding="utf-8",
        )
        zero_sum = metrics.export_archive_summary(zero_win)
        self.assertFalse(zero_sum["complete"])
        self.assertIn("window is zero", zero_sum["failed_traces"]["int_a"])

        # -I0 removes upper/lower sample bound.
        unlim = self.archive("unlim", {"int_a": 2}, extra_args="-I0")
        (unlim / "spec_all/int_a/stats.txt").write_text(
            block(
                {
                    "simInsts": 100,
                    CPU + "numCycles": 50,
                    "simTicks": 100,
                    "finalTick": 100,
                }
            )
            + block(
                {
                    "simInsts": 2500,
                    CPU + "numCycles": 1250,
                    "simTicks": 2500,
                    "finalTick": 2600,
                }
            ),
            encoding="utf-8",
        )
        unlim_sum = metrics.export_archive_summary(unlim)
        self.assertTrue(unlim_sum["complete"])
        self.assertIsNone(
            unlim_sum["workloads"]["int_a"]["expected_sample_insts"]
        )

    def test_weights_hardening_and_trace_report_exit_behavior(self):
        for payload in (
            '{"workloads":{"a":{"a1":{"rv64_weight":0}}}}',
            '{"workloads":{"a":{"a1":{"rv64_weight":true}}}}',
            '{"workloads":[]}',
            '{"workloads":{"a":{"a1":{"rv64_weight":' + "9" * 400 + "}}}}",
            '{"workloads":{"a":{"a1":{"rv64_weight":1e308},'
            '"a2":{"rv64_weight":1e308}}}}',
        ):
            with self.subTest(payload=payload[:48]):
                with self.assertRaises(ValueError):
                    metrics.read_weights(payload)

        # Weighted Google trace_report handles malformed weights cleanly.
        for label, payload in (
            (
                "overflow",
                '{"workloads":{"a":{"a1":{"rv64_weight":' + "9" * 400 + "}}}}",
            ),
            ("list_wl", '{"workloads":[]}'),
            (
                "sum_ovf",
                '{"workloads":{"a":{"a1":{"rv64_weight":1e308},'
                '"a2":{"rv64_weight":1e308}}}}',
            ),
        ):
            with self.subTest(case=label):
                arch = self.archive(
                    f"bad_w_{label}",
                    {"a1": 2, "a2": 4},
                    benchmark_type=GOOGLE_SUITE,
                )
                (arch / "cluster.json").write_text(payload, encoding="utf-8")
                res = subprocess.run(
                    [
                        sys.executable,
                        "-m",
                        "util.xs_scripts.ci.trace_report",
                        GOOGLE_SUITE,
                        str(arch),
                        "--summary-json",
                        str(self.root / f"{label}.json"),
                    ],
                    cwd=REPO,
                    text=True,
                    capture_output=True,
                    check=False,
                )
                self.assertEqual(res.returncode, 1)
                self.assertIn("Aggregation failed:", res.stdout)
                self.assertNotIn("Traceback", res.stderr)

        # Huge per-workload weight (1e308 across 2 workloads) normalizes safely
        # for both ci_score and harmonic/GeoMean overall IPC (no overflow).
        huge_ok = self.archive(
            "huge_ok", {"a1": 0.5, "b1": 2.0}, benchmark_type=GOOGLE_SUITE
        )
        (huge_ok / "cluster.json").write_text(
            json.dumps(
                {
                    "workloads": {
                        "a": {"a1": {"rv64_weight": 1e308}},
                        "b": {"b1": {"rv64_weight": 1e308}},
                    }
                }
            ),
            encoding="utf-8",
        )
        status = trace_report.summarize_trace_results(
            trace_report.resolve_benchmark(GOOGLE_SUITE),
            huge_ok / "spec_all",
            ["a1", "b1"],
        )
        self.assertEqual(status, 0)
        huge_sum = metrics.export_archive_summary(huge_ok)
        self.assertAlmostEqual(huge_sum["ci_score"]["ipc"], 1.25)
        self.assertAlmostEqual(huge_sum["workloads"]["a"]["ipc"], 0.5)
        self.assertAlmostEqual(huge_sum["workloads"]["b"]["ipc"], 2.0)
        self.assertAlmostEqual(huge_sum["overall"]["ipc"], 1.0)
        self.assertIsNotNone(huge_sum["workloads"]["a"]["td_frontend"])

        # Stray cluster.json in an unweighted CBP archive is ignored by both
        # trace_report and trace_metrics so scores never diverge.
        stray_arch = self.archive("stray_cbp", {"int_a": 1, "int_b": 3})
        (stray_arch / "cluster.json").write_text(
            json.dumps(
                {
                    "workloads": {
                        "w": {
                            "int_a": {"rv64_weight": 0.9},
                            "int_b": {"rv64_weight": 0.1},
                        }
                    }
                }
            ),
            encoding="utf-8",
        )
        stray_json = self.root / "stray_cbp.json"
        stray_out = subprocess.check_output(
            [
                sys.executable,
                "-m",
                "util.xs_scripts.ci.trace_report",
                SUITE,
                str(stray_arch),
                "--summary-json",
                str(stray_json),
            ],
            cwd=REPO,
            text=True,
        )
        stray_data = json.loads(stray_json.read_text(encoding="utf-8"))
        self.assertEqual(stray_data["aggregation_mode"], "unweighted")
        self.assertIn("Overall IPC (equal trace weights): 2.000000", stray_out)
        self.assertAlmostEqual(stray_data["ci_score"]["ipc"], 2.0)

        # Partial ROI failure (unreset dump) fails BOTH trace_report & JSON.
        mixed = self.archive("mixed_roi", {"int_good": 2, "int_bad": 4})
        (mixed / "spec_all/int_bad/stats.txt").write_text(
            block(
                {
                    "simInsts": 100,
                    CPU + "numCycles": 50,
                    "simTicks": 100,
                    "finalTick": 100,
                }
            )
            + block(
                {
                    "simInsts": 1000,
                    CPU + "numCycles": 250,
                    "simTicks": 1100,
                    "finalTick": 1100,
                    CPU + "commit.branchMispredicts": 24,
                }
            ),
            encoding="utf-8",
        )
        mixed_json = self.root / "mixed.json"
        res_mixed = subprocess.run(
            [
                sys.executable,
                "-m",
                "util.xs_scripts.ci.trace_report",
                SUITE,
                str(mixed),
                "--summary-json",
                str(mixed_json),
            ],
            cwd=REPO,
            text=True,
            capture_output=True,
            check=False,
        )
        self.assertEqual(res_mixed.returncode, 1)
        self.assertIn("Failed traces: 1", res_mixed.stdout)
        self.assertIn("not reset", res_mixed.stdout)
        mixed_data = json.loads(mixed_json.read_text(encoding="utf-8"))
        self.assertFalse(mixed_data["complete"])
        with self.assertRaises(ValueError):
            metrics.validate_public_summary(mixed_data, require_complete=True)

    def test_trace_report_summary_stdout_and_validation_cli(self):
        archive = self.archive("report", {"int_a": 2})
        output = self.root / "summary.json"
        command = [
            sys.executable,
            "-m",
            "util.xs_scripts.ci.trace_report",
            SUITE,
            str(archive),
        ]
        legacy = subprocess.check_output(command, cwd=REPO)
        with_summary = subprocess.check_output(
            command + ["--summary-json", str(output)], cwd=REPO
        )
        self.assertEqual(with_summary, legacy)
        val_ok = subprocess.run(
            [
                sys.executable,
                "-m",
                "util.xs_scripts.ci.trace_metrics",
                "--validate-summary",
                str(output),
                "--require-scorable",
                "--require-complete",
            ],
            cwd=REPO,
            text=True,
            capture_output=True,
            check=False,
        )
        self.assertEqual(val_ok.returncode, 0, val_ok.stderr)
        data = json.loads(output.read_text(encoding="utf-8"))
        self.assertEqual(data["overall"]["ipc"], 2)
        self.assertEqual(data["ci_score"]["ipc"], 2)

        # Summary write failure prints stderr and returns exit code 1.
        bad_summary = self.root / "unwritable_dir"
        bad_summary.mkdir()
        res_bad = subprocess.run(
            command + ["--summary-json", str(bad_summary)],
            cwd=REPO,
            text=True,
            capture_output=True,
            check=False,
        )
        self.assertEqual(res_bad.returncode, 1)
        self.assertEqual(res_bad.stdout.encode("utf-8"), legacy)
        self.assertIn("Failed to write summary JSON", res_bad.stderr)

        # Unreadable checkpoints.lst fails scoring cleanly without traceback.
        bad_ctx = self.archive("bad_ctx", {"int_a": 2})
        (bad_ctx / "checkpoints.lst").write_bytes(b"\xff\xfe\xfd")
        res_ctx = subprocess.run(
            [
                sys.executable,
                "-m",
                "util.xs_scripts.ci.trace_report",
                SUITE,
                str(bad_ctx),
            ],
            cwd=REPO,
            text=True,
            capture_output=True,
            check=False,
        )
        self.assertEqual(res_ctx.returncode, 1)
        self.assertIn("Archive context failed:", res_ctx.stdout)
        self.assertNotIn("Traceback", res_ctx.stderr)

        # Consistency mismatch does not overwrite an existing summary file.
        mismatch_arch = self.archive("mismatch_keep", {"int_a": 2, "int_b": 4})
        (mismatch_arch / "checkpoints.lst").write_text(
            "int_a sample.gz 0 50 50 1000\n", encoding="utf-8"
        )
        keep_file = self.root / "existing_summary.json"
        keep_file.write_text('{"keep": true}\n', encoding="utf-8")
        res_mismatch = subprocess.run(
            [
                sys.executable,
                "-m",
                "util.xs_scripts.ci.trace_report",
                SUITE,
                str(mismatch_arch),
                "--summary-json",
                str(keep_file),
            ],
            cwd=REPO,
            text=True,
            capture_output=True,
            check=False,
        )
        self.assertEqual(res_mismatch.returncode, 1)
        self.assertEqual(
            keep_file.read_text(encoding="utf-8"), '{"keep": true}\n'
        )

        # Validator rejects malformed payloads including missing ci_score,
        # bad category metrics, or dropped workload/slice rows.
        for bad_label, mutate in (
            ("bool_ver", lambda d: d.update(schema_version=True)),
            ("extra_slices", lambda d: d.update(slices={})),
            (
                "empty_complete",
                lambda d: d.update(workloads={}, scorable_count=0),
            ),
            ("dropped_workload_row", lambda d: d["workloads"].pop("int_a")),
            (
                "bad_category_ipc",
                lambda d: d["categories"]["int"].update(ipc="bad"),
            ),
            (
                "mismatched_expected_traces",
                lambda d: d.update(expected_traces=["other"]),
            ),
            ("huge_int", lambda d: d["overall"].update(ipc=10**400)),
            ("neg_count", lambda d: d.update(scorable_count=-1)),
            ("bad_ci", lambda d: d.update(ci_score={"ipc": "x"})),
            ("missing_ci", lambda d: d.pop("ci_score", None)),
            (
                "null_ci_ipc",
                lambda d: d["ci_score"].update(ipc=None),
            ),
        ):
            with self.subTest(bad=bad_label):
                broken = json.loads(output.read_text(encoding="utf-8"))
                mutate(broken)
                with self.assertRaises(ValueError):
                    metrics.validate_public_summary(
                        broken, require_scorable=True, require_complete=True
                    )
        # Legacy commit_branch_mpki rounding boundary: 1000 * 2576161 / 81925120
        # prints 31.445312 (round-half-to-even), matching legacy trace_report.
        round_arch = self.archive("round_mpki", {"int_a": 2})
        (round_arch / "checkpoints.lst").write_text(
            "int_a sample.gz 0 50 50 81925120\n", encoding="utf-8"
        )
        (round_arch / "spec_all/int_a/stats.txt").write_text(
            block(
                {
                    "simInsts": 100,
                    CPU + "numCycles": 50,
                    "simTicks": 100,
                    "finalTick": 100,
                }
            )
            + block(
                {
                    "simInsts": 81925120,
                    CPU + "numCycles": 40962560,
                    "simTicks": 81925120,
                    "finalTick": 81925220,
                    CPU + "commit.branchMispredicts": 2576161,
                }
            ),
            encoding="utf-8",
        )
        round_out = subprocess.check_output(
            [
                sys.executable,
                "-m",
                "util.xs_scripts.ci.trace_report",
                SUITE,
                str(round_arch),
            ],
            cwd=REPO,
            text=True,
        )
        self.assertIn("31.445312", round_out)
        self.assertIn(
            "Overall branch MPKI (equal trace weights): 31.445312", round_out
        )

        # Also reject dropped slice row or dropped workload rollup in weighted
        # complete summary.
        w_arch = self.archive(
            "w_drop", {"a1": 2, "b1": 4}, benchmark_type=GOOGLE_SUITE
        )
        (w_arch / "cluster.json").write_text(
            json.dumps(
                {
                    "workloads": {
                        "a": {"a1": {"rv64_weight": 1.0}},
                        "b": {"b1": {"rv64_weight": 1.0}},
                    }
                }
            ),
            encoding="utf-8",
        )
        w_summary = metrics.export_archive_summary(w_arch)
        metrics.validate_public_summary(
            w_summary, require_scorable=True, require_complete=True
        )
        w_drop_wl = json.loads(json.dumps(w_summary))
        w_drop_wl["workloads"].pop("a")
        with self.assertRaises(ValueError):
            metrics.validate_public_summary(
                w_drop_wl, require_scorable=True, require_complete=True
            )
        w_summary["slices"].pop("a1")
        with self.assertRaises(ValueError):
            metrics.validate_public_summary(
                w_summary, require_scorable=True, require_complete=True
            )

    def test_perf_workflow_template_contract(self):
        workflow_path = REPO / ".github/workflows/gem5-perf-template.yml"
        text = workflow_path.read_text(encoding="utf-8")
        expected_continue = "${{ steps.perf.outputs.trace_format == '' }}"
        expected_upload_if = (
            "${{ always() && steps.perf.outputs.archive != '' "
            "&& (steps.perf.outputs.trace_format == '' "
            "|| steps.score.outcome == 'success') }}"
        )
        expected_paths = [
            "${{ steps.perf.outputs.archive }}/score.txt",
            "${{ steps.perf.outputs.archive }}/metrics_summary.json",
            "${{ steps.perf.outputs.archive }}/checkpoint_metrics.json",
        ]
        if yaml is None:  # pragma: no cover
            self.assertIn("id: score", text)
            self.assertIn(
                '--summary-json "$ARCHIVE/metrics_summary.json"', text
            )
            self.assertIn(
                '--validate-summary "$ARCHIVE/metrics_summary.json"', text
            )
            self.assertIn("--require-scorable", text)
            self.assertIn("--require-complete", text)
            self.assertIn(f"if: {expected_upload_if}", text)
            self.assertIn(f"continue-on-error: {expected_continue}", text)
            for item in expected_paths:
                self.assertIn(item, text)
            return
        doc = yaml.safe_load(text)
        steps = {
            step["name"]: step
            for step in doc["jobs"]["run_performance_test"]["steps"]
            if "name" in step
        }
        score_step = steps["Score performance test"]
        self.assertEqual(score_step["id"], "score")
        score_run = score_step["run"]
        self.assertIn(
            '--summary-json "$ARCHIVE/metrics_summary.json"', score_run
        )
        self.assertIn('cat "$score" >&2', score_run)
        self.assertIn(
            '--validate-summary "$ARCHIVE/metrics_summary.json"', score_run
        )
        self.assertIn("--require-scorable", score_run)
        self.assertIn("--require-complete", score_run)
        upload = steps["Upload score artifact"]
        self.assertEqual(upload["if"], expected_upload_if)
        self.assertEqual(upload["continue-on-error"], expected_continue)
        paths = [
            line.strip()
            for line in upload["with"]["path"].splitlines()
            if line.strip()
        ]
        self.assertEqual(paths, expected_paths)


if __name__ == "__main__":
    unittest.main()
