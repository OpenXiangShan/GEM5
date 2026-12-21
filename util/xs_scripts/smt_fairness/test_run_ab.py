import csv
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[3]))
from util.xs_scripts.smt_fairness import build_ab_restorer, run_ab as ab


class TestAB(unittest.TestCase):
    def setUp(self):
        self.point = dict(name="ab_1", group="ab", weight=0.25, harts=["a", "b"],
                          checkpoint="/ab.zstd", pcs=[0x100, 0x200])
        self.plan = dict(points=[self.point], warmup=100000, maxinsts=500000,
                         interval=10000)

    def test_selection(self):
        points = {"ab_1": self.point, "ab_10": dict(self.point, name="ab_10", weight=0.5)}
        self.assertEqual(ab.select(points, "smoke"), [points["ab_10"]])
        self.assertEqual(ab.select(points, "ab_1"), [self.point])
        self.assertEqual(len(ab.select(points, "overlap")), 2)
        for spec in ("ab", "ab_1,ab_1", "ab_tail", "ab_1,"):
            with self.assertRaises(ValueError):
                ab.select(points, spec)

    def test_eight_distinct_runs(self):
        scenarios = ab.BASELINES + ab.PAIRS
        self.assertEqual(len({ab.run_name(*scenario) for scenario in scenarios}), 8)
        for mode, hart in scenarios:
            args = ab.command(self.plan, self.point, mode, hart)
            self.assertIn("--generic-rv-cpt=/ab.zstd", args)
            self.assertIn("--enable-difftest", args)
            self.assertIn("--mem-size=8GB", args)
            self.assertEqual("--smt" in args, mode != "full1")
            self.assertEqual("--enable-spmt" in args, mode.endswith("_b"))
            if hart is None:
                self.assertFalse(any("baseline-hart" in arg for arg in args))
            else:
                self.assertIn(f"--ab-baseline-hart={hart}", args)
                self.assertIn(f"--gcpt-restorer={ab.SINGLE}", args)

    def test_full1_hart_one(self):
        log = ("difftest hart id set to 1 for tid 0\n"
               "A+B restored hart=1 tid=0 pc=0x200\n"
               "Exiting @ tick 1 because a thread reached the max instruction count")
        ab.verify_restore(log, self.point, "full1", 1)
        for bad in (log.replace("0x200", "0x100"), log.replace("tid=0", "tid=1"),
                    log.replace("id set to 1", "id set to 0"), log.split("Exiting")[0]):
            with self.assertRaises(ValueError):
                ab.verify_restore(bad, self.point, "full1", 1)

    def test_restore_saved_csr_slots(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "include").mkdir()
            (root / "src").mkdir()
            header, asm = root / "include/csr.h", root / "src/restore.S"
            header.write_text("f(mstatus , 0x300) f(satp , 0x180)\n"
                              "f(henvcfg , 0x60A) f(hgatp , 0x680)\n")
            asm.write_text("  CSRS(CSRS_RESTORE)\n")
            build_ab_restorer.restore_guest_csrs(root)
            data = header.read_text()
            self.assertIn("f(menvcfg, 0x30a)", data)
            self.assertIn("f(senvcfg, 0x10a)", data)
            self.assertEqual(data.count("f(henvcfg"), 1)
            for level, base in (("m", 0x30C), ("s", 0x10C), ("h", 0x60C)):
                for i in range(4):
                    self.assertIn(f"f({level}stateen{i}, {base + i:#x})", data)
            code = asm.read_text()
            for csr in ("CSR_FCSR", "CSR_FRM"):
                self.assertLess(code.index(csr), code.index("CSRS(CSRS_RESTORE)"))
            with self.assertRaises(ValueError):
                build_ab_restorer.restore_guest_csrs(root)

    def test_difftest_error_reports_both_pcs(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            diff = "Diff at PC, NEMU: 0xffffffff8059ebac, GEM5: 0x80100508"
            (root / "log.txt").write_text(f"{diff}\ncpu/base.cc:2068: panic: Difftest failed!\n")
            with self.assertRaises(ValueError) as error:
                ab.verify_run(root, self.plan, self.point, "solo_b", 1)
            self.assertIn("panic: Difftest failed!", str(error.exception))
            self.assertIn(diff, str(error.exception))

    def test_gate_before_pairs(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ab.save(root / "plan.json", self.plan)
            ab.save(root / "manifest.json", ab.manifest(self.plan))
            pair, = ab.analyze.load_manifests(root / "manifest.json")
            self.assertEqual(pair.measurement["mode"], "first_thread_limit")
            self.assertEqual(pair.threads[1].solo_b.tid, 1)
            self.assertEqual(pair.threads[1].full1.tid, 0)
            with patch.object(sys, "argv", ["run_ab", "--output", tmp, "--stage", "pairs"]), \
                    patch.object(ab, "execute") as execute:
                with self.assertRaisesRegex(ValueError, "Rejected 6"):
                    ab.main()
                execute.assert_not_called()
            audit = json.loads((root / "baselines.json").read_text())
            self.assertEqual(len(audit["errors"]), 6)

    def test_selected_weights_then_equal_groups(self):
        points = [self.point, dict(name="ab_2", group="ab", weight=0.5),
                  dict(name="bc_1", group="bc", weight=0.1)]
        summaries = {name: dict.fromkeys(ab.METRICS, score)
                     for name, score in (("ab_1", 1), ("ab_2", 4), ("bc_1", 7))}
        first, second, average = ab.weighted_rows(points, summaries)
        self.assertEqual(first["stp_a"], 3)
        self.assertAlmostEqual(second["stp_a"], 7)
        self.assertEqual(average["stp_a"], 5)

    def test_report_weights_point_ratios_by_hart_and_mode(self):
        self.plan["points"].extend([
            dict(self.point, name="ab_2", weight=0.5),
            dict(self.point, name="bc_1", group="bc", weight=0.1, harts=["b", "c"]),
        ])
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ab.save(root / "manifest.json", {"pairs": ab.manifest(self.plan)["pairs"]})
            for point in self.plan["points"]:
                # Vary the denominators so averaging IPCs first gives different ratios.
                scale = 2 if point["name"] == "ab_2" else 1
                counts = {
                    "full1_h0": (200 * scale,), "full1_h1": (400,),
                    "solo_a_h0": (160 * scale, 0), "solo_a_h1": (0, 200),
                    "solo_b_h0": (100, 0), "solo_b_h1": (0, 160),
                    "pair_a": (80, 150), "pair_b": (90, 80),
                }
                for scenario, commits in counts.items():
                    out = root / "runs" / point["name"] / scenario / "m5out"
                    out.mkdir(parents=True)
                    stats = ["system.cpu.numCycles 100"]
                    stats.extend(f"system.cpu.commit.instsCommitted::{i} {count}"
                                 for i, count in enumerate(commits))
                    (out / "stats.txt").write_text("\n".join(stats))
            with patch.object(ab.analyze, "audit_pair_configs", return_value={}), \
                    patch("builtins.print"):
                ab.report(root, self.plan)

            summary = (root / "results/summary.md").read_text()
            self.assertIn("| D_max A | D_max B | U A | U B |", summary)
            self.assertIn("| 2.5000 | 1.8000 |", summary)
            self.assertIn("| ab | 0 (a) | A | 3.3333 | 2.6667 | 0.8000 | 0.3333 | 26.67% |", summary)
            self.assertIn("| ab | 1 (b) | B | 4.0000 | 1.6000 | 0.8000 | 0.5000 | 20.00% |", summary)
            self.assertIn("| equal_group_mean | 0 | A | 2.6667 | 2.1333 | 0.8000 | "
                          "0.4167 | 33.33% |", summary)
            with (root / "results/weighted_threads.csv").open() as stream:
                rows = {(r["workload"], r["thread_id"]): r for r in csv.DictReader(stream)}
            self.assertEqual(len(rows), 6)
            self.assertEqual(rows["bc", "1"]["thread"], "c")
            self.assertAlmostEqual(float(rows["ab", "0"]["e_i_b"]), 0.3)
            self.assertAlmostEqual(float(rows["equal_group_mean", "0"]["s_i_a"]), 5 / 12)

            self.assertIn("Normalized IPC (Full IPC = 1.0)", summary)
            self.assertIn("| Full | Solo | Pair | S_i | E_i | U | F_min |", summary)
            self.assertIn("| ab | 0 (a) | A | 1.0000 | 0.8000 | 0.2667 | 0.3333 | "
                          "26.67% | 2.5000 | 0.3333 |", summary)
            self.assertIn("| ab | 1 (b) | B | 1.0000 | 0.4000 | 0.2000 | 0.5000 | "
                          "20.00% | 1.8000 | 0.5000 |", summary)
            self.assertIn("| equal_group_mean | 1 | A | 1.0000 | 0.5000 | 0.3750 | "
                          "0.7500 | 37.50% | 2.0000 | 0.4167 |", summary)
            with (root / "results/normalized_ipc.csv").open() as stream:
                normalized = {(r["workload"], r["thread_id"], r["mode"]): r
                              for r in csv.DictReader(stream)}
            self.assertEqual(len(normalized), 12)
            for row in normalized.values():
                self.assertEqual(float(row["full_norm"]), 1.0)
                self.assertEqual(row["pair_norm"], row["e_i"])
            # Mean of 100/200 and 100/400 with weights 1:2, before averaging groups.
            self.assertAlmostEqual(float(normalized["ab", "0", "B"]["solo_norm"]), 1 / 3)
            overall = normalized["equal_group_mean", "0", "B"]
            self.assertAlmostEqual(float(overall["solo_norm"]), 5 / 12)
            self.assertAlmostEqual(float(overall["pair_norm"]), 0.375)


if __name__ == "__main__":
    unittest.main()
