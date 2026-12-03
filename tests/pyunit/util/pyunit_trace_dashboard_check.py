"""Test trace archive parsing, Git joins and offline dashboard output."""

from contextlib import redirect_stdout
import csv
from dataclasses import replace
import io
import json
import math
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch
from xml.etree import ElementTree

from util.xs_scripts.ci import benchmarks, run_perf_ci
from util.xs_scripts.ci import trace_dashboard as dashboard
from util.xs_scripts.ci import trace_metrics as metrics

REPO = Path(__file__).resolve().parents[3]
SUITE = "trace-cbp-0.3c"
BEGIN = "---------- Begin Simulation Statistics ----------\n"
END = "---------- End Simulation Statistics ----------\n"
CPU = "system.cpu."


def block(values):
    return BEGIN + "".join(f"{key} {value} # stat\n"
                           for key, value in values.items()) + END


class ArchiveFixture(unittest.TestCase):
    def setUp(self):
        temporary = TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)

    def archive(
        self, name, rows, *, parent=None, expected=None, commit="",
        timestamp="20261101_130000", branch="xs-dev", extra_args="",
    ):
        archive = (parent or self.root) / name
        archive.mkdir(parents=True)
        (archive / "metadata.txt").write_text(
            f"commit: {commit}\ncommit_short: {commit[:8]}\n"
            f"branch: {branch}\ntimestamp: {timestamp}\n"
            f"config_name: kmhv3\nbenchmark_type: {SUITE}\n"
            f"extra_args: {extra_args}\n- sample: ignored issue\n"
        )
        expected = list(rows) if expected is None else expected
        (archive / "checkpoints.lst").write_text(
            "".join(f"{name} sample.gz 0 50 50 1000\n" for name in expected)
        )
        (archive / "passed.lst").write_text("\n".join(rows) + "\n")
        for trace, ipc in rows.items():
            path = archive / "spec_all" / trace / "stats.txt"
            path.parent.mkdir(parents=True)
            path.write_text(block({
                "simInsts": 1000,
                CPU + "numCycles": 1000 / ipc,
                "hostSeconds": 2,
                CPU + "branchPred.branchClassCountsTotal": 10 * ipc,
                CPU + "commit.branchMispredicts": 6 * ipc,
                CPU + "branchPred.mbtb.allBranchMissTakens": 3 * ipc,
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
            }))
        return archive


class TraceMetricsTest(ArchiveFixture):
    def test_manifest_window_policy_and_schema_upgrade(self):
        archive = self.archive("window", {"int_a": 1, "int_b": 2})
        manifest = archive / "checkpoints.lst"
        manifest.write_text(
            "# window_cap: 130M instructions\n"
            "   #    \n"
            "int_a sample.gz 100 5000000 2500000 65000000\n"
            "# policy: split the window between warmup and sample\n"
            "int_b sample.gz 0 50000000 15000000 7500000\n"
            "legacy sample.gz\n"
        )
        digest, names, samples, notes, windows = (
            metrics.read_checkpoints_manifest(archive)
        )
        self.assertRegex(digest, r"^[a-f0-9]{64}$")
        self.assertEqual(names, ["int_a", "int_b", "legacy"])
        self.assertEqual(samples, {"int_a": 65000000, "int_b": 7500000})
        self.assertEqual(notes, [
            "window_cap: 130M instructions",
            "policy: split the window between warmup and sample",
        ])
        self.assertEqual(windows, {
            "min_warmup": 7500000, "max_warmup": 65000000,
            "min_sample": 7500000, "max_sample": 65000000,
            "min_total": 72500000, "max_total": 72500000,
        })
        self.assertEqual(metrics.SUMMARY_SCHEMA_VERSION, 2)
        cached = archive / "metrics_summary.json"
        cached.write_text(json.dumps({"schema_version": 1, "traces": {}}))
        summary = metrics.load_or_parse_archive(archive)
        self.assertEqual(summary["schema_version"], 2)
        filtered = metrics.filter_summary(summary, {"int_a"})
        for result in (summary, filtered):
            self.assertEqual(result["manifest_notes"], notes)
            self.assertEqual(result["window_stats"], windows)
        manifest.write_text("# policy: legacy\nlegacy sample.gz\n")
        self.assertIsNone(metrics.read_checkpoints_manifest(archive)[-1])

    def test_final_complete_dump_and_sliced_l2(self):
        path = self.root / "stats.txt"
        roi = {
            "simInsts": 2000, CPU + "numCycles": 1000, "hostSeconds": 8,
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
            block({"hostSeconds": 2}) + block(roi) + BEGIN + "simInsts 99\n"
        )
        parsed = metrics.parse_trace_stats_file(path)
        self.assertEqual(set(parsed), {*metrics.METRIC_SPECS, "num_dumps"})
        expected = {
            "num_dumps": 2, "ipc": 2, "cpi": 0.5, "sim_insts": 2000,
            "num_cycles": 1000, "roi_host_seconds": 8,
            "total_host_seconds": 10, "host_kips": 0.25, "branch_mpki": 5,
            "commit_branch_mpki": None, "fetch_nisn_mean": None,
            "l1i_mpki": None, "l2_inst_mpki": 5, "l2_data_mpki": 10,
            "l2_total_mpki": 15, "td_retiring": 0.25, "td_frontend": 0.1,
            "td_frontend_latency": 0.05, "td_bad_spec": 0.05,
            "td_backend": 0.6, "td_core_bound": 0.1, "td_mem_bound": 0.1,
            "icache_stall_ratio": 0.1, "buffer_underruns": 0,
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
            "simInsts": 1000, CPU + "numCycles": 500, "hostSeconds": 0,
            "system.l2.demandMisses::cpu.inst": 8,
            "system.l2.demandMisses::cpu.data": "inf",
            "system.l2.demandMisses::total": 16,
            CPU + "committedInsts": "nan",
        }
        path.write_text(block({}) + block(row))
        parsed = metrics.parse_trace_stats_file(path)
        self.assertEqual(parsed["l2_inst_mpki"], 8)
        self.assertEqual(parsed["l2_total_mpki"], 16)
        for key in (
            "l2_data_mpki", "host_kips", "total_host_seconds", "td_retiring",
        ):
            self.assertIsNone(parsed[key])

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
                path.write_text(contents)
                with self.assertRaises(ValueError):
                    metrics.parse_trace_stats_file(path)

    def test_weighted_aggregation_and_coverage(self):
        archive = self.archive("weighted", {"a1": 1, "a2": 4, "b1": 7})
        weights = {
            "workloads": {
                "a": {
                    "a1": {"rv64_weight": 0.2}, "a2": {"rv64_weight": 0.6},
                    "a3": {"rv64_weight": 0.2},
                },
                "b": {"b1": {"rv64_weight": 1.0}},
            },
        }
        (archive / "cluster.json").write_text(json.dumps(weights))
        path = archive / "spec_all/a1/stats.txt"
        path.write_text(path.read_text().replace(
            CPU + "icache.demandMisses::total 2", "unused"
        ))
        summary = metrics.aggregate_archive(archive)
        hand_a = 0.8 / (0.2 / 1 + 0.6 / 4)
        self.assertEqual(summary["aggregation_mode"], "weighted")
        self.assertTrue(summary["complete"])
        self.assertEqual(summary["scorable_count"], 3)
        self.assertEqual(summary["categories"], {})
        a = summary["workloads"]["a"]
        self.assertAlmostEqual(a["ipc"], hand_a)
        self.assertAlmostEqual(a["cpi"], (0.2 + 0.6 / 4) / 0.8)
        self.assertAlmostEqual(a["weight_coverage"], 0.8)
        self.assertAlmostEqual(a["branch_mpki"], (0.2 * 10 + 0.6 * 40) / 0.8)
        self.assertAlmostEqual(a["l1i_mpki"], 8)
        self.assertEqual(a["sim_insts"], 2000)
        self.assertAlmostEqual(
            summary["overall"]["ipc"], math.sqrt(hand_a * 7)
        )
        self.assertAlmostEqual(
            summary["overall"]["ipc_arith"], (hand_a + 7) / 2
        )
        self.assertAlmostEqual(
            summary["overall_median"]["ipc"], (hand_a + 7) / 2
        )
        self.assertAlmostEqual(
            summary["overall_p90"]["ipc"], 0.1 * hand_a + 6.3
        )
        subset = metrics.load_or_parse_archive(archive, allowed_traces={"a2"})
        self.assertEqual(subset["overall"]["ipc"], 4)
        self.assertAlmostEqual(
            subset["workloads"]["a"]["weight_coverage"], 0.6
        )
        json.dumps(summary, allow_nan=False)

    def test_cache_reuse_and_invalidation(self):
        archive = self.archive("run1", {"int_a": 1, "int_b": 4})
        options = {"cache_dir": self.root / "cache", "benchmark_type": SUITE}
        first = metrics.load_or_parse_archive(archive, **options)
        cache = options["cache_dir"] / SUITE / "run1.json"
        self.assertEqual(json.loads(cache.read_text()), first)
        self.assertAlmostEqual(first["categories"]["int"]["ipc"], 2)
        with patch.object(metrics, "aggregate_archive") as parse:
            second = metrics.load_or_parse_archive(archive, **options)
            subset = metrics.load_or_parse_archive(
                archive, allowed_traces={"int_a"}, **options
            )
            parse.assert_not_called()
        self.assertEqual(first, second)
        self.assertEqual(set(subset["traces"]), {"int_a"})
        self.assertEqual(json.loads(cache.read_text()), first)
        passed = archive / "passed.lst"
        previous = passed.stat().st_mtime_ns
        os.utime(passed, ns=(previous, previous + 5_000_000_000))
        third = metrics.load_or_parse_archive(archive, **options)
        self.assertNotEqual(third["passed_mtime_ns"], first["passed_mtime_ns"])
        (archive / "checkpoints.lst").write_text("int_a a 0 0 0 1900\n")
        fourth = metrics.load_or_parse_archive(archive, **options)
        self.assertNotEqual(
            fourth["manifest_sha256"], third["manifest_sha256"]
        )
        self.assertEqual(fourth["expected_count"], 1)
        self.assertEqual(
            fourth["traces"]["int_a"]["expected_sample_insts"], 1900
        )

    def test_archive_summary_cache_and_ad_hoc_layout(self):
        archive = self.archive("local", {"int_a": 1, "int_b": 4, "int_c": 2})
        (archive / "passed.lst").unlink()
        (archive / "spec_all/int_b/abort").touch()
        (archive / "spec_all/int_c/stats.txt").write_text(BEGIN)
        (archive / "spec_all/int_a").rename(archive / "int_a")
        names, root, mtime = metrics.discover_passed_traces(archive)
        self.assertEqual(names, ["int_a"])
        self.assertEqual(root, archive / "spec_all")
        self.assertIsNone(mtime)
        first = metrics.load_or_parse_archive(archive, write_summary=True)
        self.assertEqual(first["scorable_count"], 1)
        self.assertEqual(set(first["failed_traces"]), {"int_b", "int_c"})
        with patch.object(metrics, "aggregate_archive") as parse:
            self.assertEqual(first, metrics.load_or_parse_archive(archive))
            parse.assert_not_called()
        self.assertNotIn("sample", first["metadata"])

    def test_trace_report_summary_preserves_stdout(self):
        archive = self.archive("report", {"int_a": 2})
        output = self.root / "summary.json"
        command = [
            sys.executable, "-m", "util.xs_scripts.ci.trace_report",
            SUITE, str(archive),
        ]
        legacy = subprocess.check_output(command, cwd=REPO)
        with_summary = subprocess.check_output(
            command + ["--summary-json", str(output)], cwd=REPO
        )
        self.assertEqual(with_summary, legacy)
        data = json.loads(output.read_text())
        self.assertEqual(
            data["schema_version"], metrics.SUMMARY_SCHEMA_VERSION
        )
        self.assertEqual(data["overall"]["ipc"], 2)


class DashboardTest(ArchiveFixture):
    def setUp(self):
        super().setUp()
        self.repo = self.root / "repo"
        self.repo.mkdir()
        self.git("init", "-q")
        self.git("config", "user.name", "Trace Dashboard Test")
        self.git("config", "user.email", "trace@example.org")
        self.tree = self.git("mktree", input="")
        self.base = self.commit("Base")
        self.side = self.commit("Side branch", self.base)
        self.mid = self.commit("Mainline change (#45)", self.base)
        self.tip = self.commit("Merge branch (#46)", self.mid, self.side)
        self.feature = self.commit("Feature (#47)", self.mid)
        self.git("update-ref", "refs/heads/xs-dev", self.tip)
        self.git("update-ref", "refs/heads/feature", self.feature)
        self.git("symbolic-ref", "HEAD", "refs/heads/xs-dev")
        self.archives = self.root / "archives"
        self.out = self.root / "out"

    def git(self, *args, **kwargs):
        return subprocess.check_output(
            ["git", "-C", str(self.repo), *args], text=True, **kwargs
        ).strip()

    def commit(self, subject, *parents):
        parent_args = [arg for sha in parents for arg in ("-p", sha)]
        return self.git(
            "commit-tree", self.tree, *parent_args, "-m", subject,
            env={
                **os.environ,
                "GIT_AUTHOR_DATE": "2026-11-01T12:00:00+00:00",
                "GIT_COMMITTER_DATE": "2026-11-01T12:00:00+00:00",
            },
        )

    def run_archive(self, name, commit, rows, **kwargs):
        return self.archive(
            name, rows, parent=self.archives / SUITE, commit=commit, **kwargs
        )

    def cli_args(self):
        return [
            "--repo", str(self.repo), "--archive-root", str(self.archives),
            "--base-branch", "xs-dev", "--suites", SUITE,
            "--out-dir", str(self.out), "--no-cache",
        ]

    def dashboard_cli(self, *args):
        env = dict(os.environ)
        env.setdefault("MPLCONFIGDIR", str(self.root / "mpl"))
        return subprocess.run(
            [sys.executable, "-m", "util.xs_scripts.ci.trace_dashboard",
             *self.cli_args(), *args],
            cwd=REPO, text=True, capture_output=True, check=True, env=env,
        )

    def payload(self, suite=SUITE):
        html = (self.out / "report.html").read_text(encoding="utf-8")
        data = re.search(
            r'id="report-data">(.*?)</script>', html, flags=re.DOTALL
        )
        return json.loads(data[1])["suites"][suite]

    def test_mainline_deduplication_filters_and_side_branch(self):
        traces = {"int_a": 2, "web_b": 3}
        self.run_archive("base", self.base, traces)
        self.run_archive("early", self.mid, traces)
        self.run_archive(
            "latest-complete", self.mid, traces, timestamp="20261102_130000"
        )
        self.run_archive(
            "partial", self.mid, {"int_a": 2}, expected=list(traces),
            timestamp="20261103_130000",
        )
        self.run_archive("flags", self.tip, traces, extra_args="--other")
        self.run_archive("side", self.side, traces, branch="side")
        self.run_archive("unknown", "1" * 40, traces)
        self.dashboard_cli("--no-plots")
        data = self.payload()
        self.assertEqual(
            [entry["archive_name"] for entry in data["commits"]],
            ["base", "latest-complete"],
        )
        self.assertEqual(data["skipped"], {
            "skipped_side_branch": 1, "skipped_unmatched": 1,
            "skipped_filtered": 1,
        })
        self.assertEqual(data["commits"][-1]["pr_number"], 45)
        self.assertFalse((self.out / SUITE / "charts").exists())
        self.dashboard_cli("--no-plots", "--ignore-extra-args",
                           "--max-commits", "2")
        self.assertEqual(
            [entry["sha"] for entry in self.payload()["commits"]],
            [self.mid, self.tip],
        )

    def test_feature_extra_run_manifest_change_and_common_only(self):
        self.run_archive("base", self.base, {"int_a": 1, "web_b": 3})
        self.run_archive("mid", self.mid, {"int_a": 2, "web_b": 4})
        self.run_archive("tip", self.tip, {"int_a": 7})
        self.run_archive("feature", self.feature, {"int_a": 3, "fp_c": 8})
        local = self.archive("local", {"int_a": 4, "fp_c": 7})
        self.dashboard_cli(
            "--no-plots", "--ref", "feature", "--extra-run", f"LOCAL={local}",
            "--diff-pair", "feature", "LOCAL", "--common-only",
        )
        rows = self.payload()["commits"]
        self.assertEqual(
            [entry["sha"] for entry in rows],
            [self.base, self.mid, self.feature, ""],
        )
        self.assertEqual(
            [row["on_branch"] for row in rows], [False, False, True, True]
        )
        self.assertEqual(rows[-1]["tag"], "LOCAL")
        self.assertEqual(
            [row["manifest_changed"] for row in rows],
            [False, False, True, False],
        )
        self.assertEqual(
            [row["scorable_count"] for row in rows], [1, 1, 1, 1]
        )
        self.assertEqual(
            [round(row["overall"]["ipc"]) for row in rows], [1, 2, 3, 4]
        )
        table = self.out / SUITE / "summary_table.md"
        self.assertIn(f"## LOCAL vs {rows[1]['tag']}", table.read_text())
        self.assertEqual(
            [entry["sha"] for entry in dashboard.resolve_lineage(
                self.repo, self.mid, "xs-dev", since="2026-11-02"
            )], [],
        )

    def test_changepoints_and_ranked_workloads(self):
        base = self.run_archive(
            "base", self.base, {f"int_{i}": 2 for i in range(7)}
        )
        target = self.run_archive(
            "target", self.mid, {f"int_{i}": 2 + i / 2 for i in range(7)}
        )
        timeline = [
            dashboard.commit_details(self.repo, sha)
            | {"summary": metrics.aggregate_archive(path)}
            for sha, path in ((self.base, base), (self.mid, target))
        ]
        (change,) = dashboard.detect_changepoints(timeline)
        self.assertEqual(change["pr_number"], 45)
        self.assertEqual(change["commit"], self.mid)
        self.assertIsNone(change["intervening_commits"])
        self.assertEqual(change["intervening_prs"], [])
        self.assertEqual(len(change["reasons"]), 5)
        self.assertEqual(
            [row["workload"] for row in change["top_workloads"]],
            ["int_6", "int_5", "int_4", "int_3", "int_2"],
        )
        top = change["top_workloads"][0]
        self.assertAlmostEqual(top["ipc_pct"], 150)
        self.assertAlmostEqual(top["branch_mpki_diff"], 30)
        self.assertAlmostEqual(top["mbtb_taken_miss_mpki_diff"], 9)
        self.assertAlmostEqual(top["l1i_mpki_diff"], 6)

    def test_commit_details_pr_formats(self):
        for subject, pr in (
            ("Merge pull request #1408 from "
             "Lingrui98/fix/abtb-hit-lru-update", 1408),
            ("Merge pull request #1367 from "
             "OpenXiangShan/matrix-fs-configs", 1367),
            ("Compare PR #99", 99),
            ("Follow up PR#123", 123),
            ("Improve cache (#1344)", 1344),
            ("Track issue #123", None),
        ):
            with self.subTest(subject=subject):
                sha = self.commit(subject, self.base)
                self.assertEqual(
                    dashboard.commit_details(self.repo, sha)["pr_number"], pr
                )

    def test_weekly_changepoint_spans(self):
        duplicate = self.commit("Follow up PR #45", self.mid)
        intervening = self.commit(
            "Merge pull request #1408 from fix", duplicate
        )
        target = self.commit("Target", intervening)
        self.git("update-ref", "refs/heads/xs-dev", target)
        self.run_archive("base", self.base, {"int_a": 1})
        self.run_archive("target", target, {"int_a": 2})
        self.dashboard_cli("--no-plots")
        data = self.payload()
        (change,) = data["changes"]
        self.assertEqual(change["intervening_commits"], 4)
        self.assertEqual(change["intervening_prs"], [45, 1408])
        directory = self.out / SUITE
        self.assertEqual(
            json.loads((directory / "changepoints.json").read_text()),
            [change],
        )
        self.assertIn(
            "**Span: 4 commits (PRs #45, #1408)**",
            (directory / "changepoints.md").read_text(),
        )
        self.run_archive("intervening", intervening, {"int_a": 1.5})
        self.dashboard_cli("--no-plots")
        adjacent = self.payload()["changes"][-1]
        self.assertEqual(adjacent["intervening_commits"], 1)
        self.assertEqual(adjacent["intervening_prs"], [])

    def test_heatmap_center_and_annotations_for_wide_timeline(self):
        try:
            import matplotlib

            matplotlib.use("Agg")
            import matplotlib.pyplot as plt
        except ImportError:
            self.skipTest("matplotlib unavailable")
        first = metrics.aggregate_archive(self.archive("first", {"int_a": 1}))
        next_run = metrics.aggregate_archive(
            self.archive("next", {"int_a": 1.025})
        )
        timeline = [
            {"tag": str(i), "date": "2026-11-01", "short": f"{i:07x}",
             "extra_run": False, "summary": first if i < 40 else next_run}
            for i in range(41)
        ]
        figure = dashboard.plot_heatmap(
            plt, timeline, True, dashboard.window_policy(timeline, [])
        )
        self.addCleanup(plt.close, figure)
        axis = figure.axes[0]
        image = axis.images[0]
        self.assertEqual(image.norm(0), 0.5)
        self.assertEqual(matplotlib.colors.to_hex(image.cmap(0.5)), "#f8fafc")
        self.assertEqual(matplotlib.colors.to_hex(image.cmap(0.0)), "#b91c1c")
        self.assertEqual(matplotlib.colors.to_hex(image.cmap(1.0)), "#0f766e")
        ticks = list(axis.get_xticks())
        self.assertEqual((ticks[0], ticks[-1]), (0, 40))
        self.assertLessEqual(len(ticks), 14)
        self.assertEqual([text.get_text() for text in axis.texts], [
            "+2.5%", "+2.5%", "+2.5%",
        ])

    def test_end_to_end_cli_outputs(self):
        self.run_archive("base", self.base, {"int_a": 2, "web_b": 3})
        subject = "Metadata </script> https://example.org (#49)"
        target = self.commit(subject, self.base)
        self.git("update-ref", "refs/heads/xs-dev", target)
        archive = self.run_archive(
            "target", target, {"int_a": 1, "web_b": 5}
        )
        manifest = archive / "checkpoints.lst"
        manifest.write_text("# window_cap: 130M\n" + manifest.read_text())
        note = "Weekly archived run"
        result = self.dashboard_cli(
            "--diff-pair", self.base[:8], "xs-dev",
            "--suite-note", f"{SUITE}={note}",
            "--suite-note", f"{SUITE}=Cap applies per trace",
        )
        directory = self.out / SUITE
        for filename in (
            *(key + "_matrix.csv" for key in dashboard.MATRIX_METRICS),
            "metrics_long.csv", "summary_table.md", "changepoints.md",
            "changepoints.json",
        ):
            self.assertGreater((directory / filename).stat().st_size, 0)
        changes = json.loads((directory / "changepoints.json").read_text())
        self.assertEqual(changes[0]["commit"], target)
        with (directory / "ipc_matrix.csv").open(newline="") as stream:
            rows = list(csv.reader(stream))
        self.assertEqual(rows[-2][0], "Overall (GeoMean)")
        self.assertEqual(rows[-1][0], "Overall (ArithMean)")
        self.assertIn("Category: int", [row[0] for row in rows])
        html = (self.out / "report.html").read_text(encoding="utf-8")
        self.assertNotIn("http://", html)
        self.assertNotIn("https://", html)
        for element in ("lightbox", "svg-timeline", "ab-compare",
                        "gallery-toggle", "window-policy"):
            self.assertIn(f'id="{element}"', html)
        table = (directory / "summary_table.md").read_text()
        for document in (table, html):
            self.assertIn(note, document)
            self.assertIn("Cap applies per trace", document)
            self.assertIn("window_cap: 130M", document)
            self.assertIn(
                "Window: warmup 100–100, sample 1,000–1,000", document
            )
        self.assertLess(table.index("## Window policy"),
                        table.index("## Timeline"))
        data = self.payload()
        self.assertEqual(data["window_notes"], [
            "window_cap: 130M", note, "Cap applies per trace",
        ])
        self.assertEqual(data["window_stats"]["max_total"], 1100)
        self.assertEqual(data["commits"][-1]["subject"], subject)
        self.assertEqual(
            data["matrices"][dashboard.STEP_IPC][0], ["int_a", [None, -50.0]]
        )
        if "matplotlib unavailable" in result.stderr:
            self.assertEqual(data["images"], [])
        else:
            self.assertEqual(len(data["images"]), 6)
            svg_roots = {}
            ns = "{http://www.w3.org/2000/svg}"
            for name in dashboard.CHART_TITLES:
                png = directory / "charts" / (name + ".png")
                svg = directory / "charts" / (name + ".svg")
                content = png.read_bytes()
                self.assertTrue(content.startswith(b"\x89PNG\r\n\x1a\n"))
                density = content.index(b"pHYs") + len(b"pHYs")
                self.assertEqual(
                    struct.unpack_from(">IIB", content, density),
                    (7087, 7087, 1),
                )
                svg_roots[name] = ElementTree.parse(svg).getroot()
                self.assertEqual(svg_roots[name].tag, ns + "svg")
            pair = svg_roots["04_ab_commit_diff"]
            self.assertEqual(
                sum(
                    group.get("id", "").startswith("axes_")
                    for group in pair.iter(ns + "g")
                ), 5,
            )
            labels = {element.text for element in pair.iter(ns + "text")}
            self.assertTrue({
                "IPC Change (%)", "Δ Branch MPKI", "Δ mBTB Taken-Miss MPKI",
                "Δ L1I MPKI", "Δ L2-Inst MPKI", "-50.00%", "Overall (GeoMean)",
            } <= labels)
            self.assertIn("data:image/png;base64,", html)

    def test_run_dry_run_uses_real_runner_validation(self):
        config = self.repo / "test.py"
        config.touch()
        trace = self.root / "trace.gz"
        trace.touch()
        listing = self.root / "workloads.lst"
        listing.write_text(f"test {trace.name} 0 10 20 100\n")
        profile = replace(
            benchmarks.resolve_benchmark(SUITE), root=self.root,
            listing=listing,
        )

        def runner(command, *, env, check):
            self.assertTrue(check)
            self.assertIn("--dry-run", command)
            self.assertEqual(command[2], "util.xs_scripts.ci.run_perf_ci")
            self.assertNotIn("GITHUB_OUTPUT", env)
            with patch.object(sys, "argv", command[2:]), patch.dict(
                os.environ, env, clear=True
            ):
                self.assertEqual(run_perf_ci.main(), 0)

        stdout = io.StringIO()
        with patch.dict(benchmarks.CATALOG, {SUITE: profile}), patch.object(
            dashboard.subprocess, "run", side_effect=runner
        ) as call, redirect_stdout(stdout):
            self.assertEqual(dashboard.main([
                *self.cli_args(), "--run", "--dry-run",
                "--config-path", "test.py", "--build-type", "opt",
                "--specific-benchmarks", "test", "--extra-args=--flag",
            ]), 0)
        call.assert_called_once()
        plan = stdout.getvalue()
        self.assertIn("Dry run:", plan)
        self.assertIn("gem5.opt", plan)
        self.assertIn("--maxinsts=130", plan)
        self.assertIn("--flag", plan)
        self.assertFalse(self.out.exists())

    def test_missing_matplotlib_still_generates_report(self):
        self.run_archive("base", self.base, {"int_a": 2})
        stderr = io.StringIO()
        with patch.dict(sys.modules, {"matplotlib": None}), patch.object(
            sys, "stderr", stderr
        ), redirect_stdout(io.StringIO()):
            self.assertEqual(dashboard.main(self.cli_args()), 0)
        self.assertIn("matplotlib unavailable", stderr.getvalue())
        self.assertEqual(self.payload()["images"], [])
        self.assertTrue((self.out / SUITE / "ipc_matrix.csv").is_file())

    def test_single_commit_with_missing_topdown(self):
        archive = self.run_archive("base", self.base, {"int_a": 2})
        path = archive / "spec_all/int_a/stats.txt"
        path.write_text(block({"simInsts": 1000, CPU + "numCycles": 500}))
        result = self.dashboard_cli()
        overall = self.payload()["commits"][0]["overall"]
        self.assertIsNone(overall["td_backend"])
        if "matplotlib unavailable" not in result.stderr:
            self.assertEqual(len(self.payload()["images"]), 5)
            self.assertFalse((self.out / SUITE / "charts" /
                              "04_ab_commit_diff.png").exists())

    def test_optional_seaborn_enhancement_and_fallback(self):
        try:
            import matplotlib

            matplotlib.use("Agg")
        except ImportError:
            self.skipTest("matplotlib unavailable")
        base_summary = metrics.aggregate_archive(
            self.archive("base", {"int_a": 2, "web_b": 3})
        )
        head_summary = metrics.aggregate_archive(
            self.archive("head", {"int_a": 2.2, "web_b": 2.8})
        )
        timeline = [
            {
                "tag": "base", "date": "2026-11-01", "short": "0000001",
                "subject": "base commit", "pr_number": None,
                "extra_run": False, "manifest_changed": False,
                "summary": base_summary,
            },
            {
                "tag": "head", "date": "2026-11-02", "short": "0000002",
                "subject": "feat(ci): Test commit (#99)", "pr_number": 99,
                "extra_run": False, "manifest_changed": False,
                "summary": head_summary,
            },
        ]
        pair = (timeline[0], timeline[1])
        policy = dashboard.window_policy(timeline, [])
        baseline_grid_lw = matplotlib.rcParams["grid.linewidth"]

        with patch.dict(sys.modules, {"seaborn": None}):
            charts_no_sns = dashboard.write_charts(
                self.out / "no_sns", timeline, [], pair, policy
            )
        self.assertEqual(len(charts_no_sns), 6)
        self.assertEqual(matplotlib.rcParams["grid.linewidth"], baseline_grid_lw)

        despine_calls = []
        fake_sns = type("FakeSeaborn", (), {
            "plotting_context": staticmethod(
                lambda *_args, **_kwargs: {"grid.linewidth": 1.25}
            ),
            "axes_style": staticmethod(
                lambda *_args, **_kwargs: {"axes.edgecolor": "#cccccc"}
            ),
            "despine": staticmethod(
                lambda **kwargs: despine_calls.append(kwargs)
            ),
        })()
        with patch.dict(sys.modules, {"seaborn": fake_sns}):
            charts_fake_sns = dashboard.write_charts(
                self.out / "fake_sns", timeline, [], pair, policy
            )
        self.assertEqual(len(charts_fake_sns), 6)
        self.assertGreaterEqual(len(despine_calls), 3)
        self.assertEqual(matplotlib.rcParams["grid.linewidth"], baseline_grid_lw)

        charts_real = dashboard.write_charts(
            self.out / "real_sns", timeline, [], pair, policy
        )
        self.assertEqual(len(charts_real), 6)
        self.assertEqual(matplotlib.rcParams["grid.linewidth"], baseline_grid_lw)


if __name__ == "__main__":
    unittest.main()
