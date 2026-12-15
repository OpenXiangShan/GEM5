import csv
import json
import tempfile
import unittest
from pathlib import Path

import test_analyze as fixtures
from analyze import FairnessError, compute, load_manifest, load_manifests, write_batch_outputs
from progress import SAMPLE_FILE


class ProgressTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.path = fixtures.AnalyzeTest().make_manifest(self.root)
        self.data = json.loads(self.path.read_text())
        self.settings = {"enabled": True, "interval_cycles": 10000}
        self.data["fairness"] = {"progress": self.settings, "slowdown_limit": 2}
        for mode in ("a", "b"):
            for i in (0, 1):
                fixtures.write_stats(self.root / f"s{mode}{i}.txt", tid0=400)
            with (self.root / f"config_{mode}.ini").open("a") as config:
                config.write("smtProgressInterval=10000\n")
            (self.root / mode).mkdir()
            self.data[f"pair_{mode}"]["stats"] = f"{mode}/stats.txt"
        self.samples([(10000, 36000, 4000), (10000, 4000, 36000)] * 2)

    def samples(self, entries):
        lines = [
            "epoch,window_id,start_cycle,end_cycle,window_cycles,committed_t0,"
            "committed_t1,cumulative_t0,cumulative_t1,active_cycles_t0,"
            "active_cycles_t1,both_active_cycles,no_progress_t0,no_progress_t1,partial_window",
            "1,0,0,5,5,1,2,1,2,5,5,5,4,3,1",
        ]
        start = total0 = total1 = 0
        for index, (size, c0, c1, *active) in enumerate(entries):
            total0 += c0
            total1 += c1
            both = active[0] if active else size
            lines.append(
                f"2,{index},{start},{start+size},{size},{c0},{c1},{total0},{total1},"
                f"{size},{both},{both},{max(0, size-c0)},{max(0, both-c1)},{int(size<10000)}"
            )
            start += size
        for mode in ("a", "b"):
            (self.root / mode / SAMPLE_FILE).write_text("\n".join(lines) + "\n")
            fixtures.write_stats(self.root / mode / "stats.txt", tid0=total0,
                                 tid1=total1, cycles=start)

    def result(self):
        self.path.write_text(json.dumps(self.data))
        return compute(load_manifest(self.path))

    def test_alternating_progress(self):
        result = self.result()
        for mode, summary in zip(("a", "b"), result["progress_summary"]):
            self.assertEqual(summary["epoch"], 2)
            self.assertEqual(summary["valid_windows"], 4)
            self.assertAlmostEqual(summary["window_f_mean"], 1 / 9)
            self.assertAlmostEqual(summary["window_f_p05"], 1 / 9)
            self.assertEqual(summary["window_dmax_p99"], 10)
            self.assertEqual(summary["max_progress_gap"], 8000)
            self.assertEqual(summary["time_violation_rate"], 1)
            self.assertEqual(summary["max_violation_cycles"], 40000)
            self.assertEqual(summary["progress_f_final"], 1 / result["summary"][f"u_{mode}"])
        self.assertEqual(result["slowdown_limits"][0]["status"], "PASS")
        first = result["progress_windows"][0]
        self.assertEqual((first["p_t0"], first["p_t1"]), (9000, 1000))
        self.assertEqual(first["gap_norm"], 0.8)
        self.assertAlmostEqual(first["u"], 9)
        self.assertEqual(result["threads"][0]["target_completion_ratio_a"], 0.2)
        self.assertFalse(result["threads"][0]["target_reached_b"])

    def test_merge_counts_and_weight_tail(self):
        self.samples([(10000, 36000, 4000), (10000, 4000, 36000), (5000, 20000, 5000)])
        self.settings["interval_cycles"] = 20000
        result = self.result()
        summary = result["progress_summary"][0]
        self.assertEqual(summary["window_f_mean"], 1)
        self.assertEqual(summary["time_violation_rate"], 0)
        self.assertEqual(summary["progress_f_final"], 0.75)
        self.assertEqual(summary["max_progress_gap"], 3750)
        self.assertFalse(result["progress_windows"][1]["included"])
        self.settings["include_partial_window"] = True
        summary = self.result()["progress_summary"][0]
        self.assertEqual(summary["time_violation_rate"], 0.2)
        self.assertEqual(summary["max_violation_cycles"], 5000)
        self.assertEqual(summary["window_f_mean"], 0.625)

    def test_stalls_inactive_and_zero_progress(self):
        self.samples([(10000, 10000, 0), (10000, 10000, 0, 0), (10000, 0, 0)])
        result = self.result()
        json.dumps(result, allow_nan=False)
        summary = result["progress_summary"][0]
        self.assertEqual(summary["zero_progress_windows"], 2)
        self.assertEqual(summary["both_stalled_windows"], 1)
        self.assertEqual(summary["valid_cycles"], 20000)
        self.assertEqual(summary["time_violation_rate"], 1)
        self.assertEqual(summary["max_violation_cycles"], 10000)
        self.assertIsNone(summary["window_dmax_p95"])
        self.assertEqual(summary["window_f_mean"], 0)
        self.assertIsNone(result["progress_windows"][2]["f_window"])
        self.assertIsNone(result["progress_windows"][1]["violation"])
        self.samples([(100, 0, 0)])
        summary = self.result()["progress_summary"][0]
        self.assertEqual(summary["valid_cycles"], 0)
        self.assertIsNone(summary["progress_f_final"])
        self.assertIsNone(summary["time_violation_rate"])

    def test_swapped_threads_and_batch_without_limit(self):
        self.data["pair_b"]["tids"] = [1, 0]
        fixtures.write_stats(self.root / "sb0.txt", tid0=200, tid1=10)
        del self.data["measurement"]
        del self.data["fairness"]["slowdown_limit"]
        fairness = self.data.pop("fairness")
        self.path.write_text(json.dumps({
            "fairness": fairness, "pairs": [self.data, dict(self.data, pair="second")]
        }))
        results = [compute(m) for m in load_manifests(self.path)]
        result = results[0]
        self.assertNotIn("slowdown_limits", result)
        row = result["progress_windows"][4]
        self.assertEqual(row["workload0"], "work1")
        self.assertEqual(row["s_t0"], 0.9)
        self.assertEqual(row["s_t1"], 0.2)
        self.assertEqual(result["progress_summary"][1]["progress_f_final"], 0.5)
        self.assertIsNone(result["progress_summary"][1]["time_violation_rate"])
        self.assertIsNone(result["threads"][0]["target_reached_a"])
        out = self.root / "out"
        write_batch_outputs(results, out)
        for name, count in (("progress_windows", 16), ("progress_summary", 4)):
            with (out / f"{name}.csv").open() as stream:
                self.assertEqual(len(list(csv.DictReader(stream))), count)
        self.assertIn("Solo sibling", (out / "fairness_report.md").read_text())
        with (out / "long_tail.csv").open() as stream:
            metrics = {r["metric"]: r for r in csv.DictReader(stream)}
        self.assertEqual(metrics["progress_f_final_b"]["mean"], "0.5")
        self.assertEqual(metrics["time_violation_rate_a"]["samples"], "0")
        self.assertFalse((out / "threshold_sweep.csv").exists())

    def test_missing_corrupt_and_disabled(self):
        path = self.root / "a" / SAMPLE_FILE
        valid = path.read_text()
        for broken in ("", valid.replace("\n2,1,", "\n2,2,", 1),
                       valid.replace(",36000,4000,", ",36001,4000,", 1)):
            with self.subTest(broken=broken), self.assertRaises(FairnessError):
                path.write_text(broken)
                self.result()
        path.unlink()
        with self.assertRaisesRegex(FairnessError, SAMPLE_FILE):
            self.result()
        self.settings["enabled"] = False
        result = self.result()
        self.assertNotIn("progress_summary", result)
        self.assertNotIn("progress", result["fairness"])
        self.assertIn("slowdown_limits", result)

    def test_reject_mismatched_stats_and_missing_final_counter(self):
        stats = self.root / "a/stats.txt"
        fixtures.write_stats(stats, tid0=80000, tid1=80000, cycles=40001)
        with self.assertRaisesRegex(FairnessError, "totals"):
            self.result()
        with stats.open("a") as stream:
            stream.write("---------- Begin Simulation Statistics ----------\n"
                         "system.cpu.numCycles 40000\n"
                         "system.cpu.commit.instsCommitted::0 80000\n"
                         "system.cpu.committedInsts::1 80000\n")
        with self.assertRaisesRegex(FairnessError, "final stats block"):
            self.result()

    def test_invalid_settings_and_solo(self):
        for field, value in (("baseline", "full1"), ("interval_cycles", 15000),
                             ("interval_cycles", True), ("interval_cycles", -1),
                             ("include_partial_window", 0), ("enabled", "true")):
            with self.subTest(field=field, value=value), self.assertRaises(FairnessError):
                self.data["fairness"]["progress"] = {**self.settings, field: value}
                self.result()
        self.data["fairness"]["progress"] = self.settings
        fixtures.write_stats(self.root / "sa0.txt", tid0=0)
        with self.assertRaisesRegex(FairnessError, "denominator"):
            self.result()


if __name__ == "__main__":
    unittest.main()
