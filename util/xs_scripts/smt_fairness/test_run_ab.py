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


if __name__ == "__main__":
    unittest.main()
