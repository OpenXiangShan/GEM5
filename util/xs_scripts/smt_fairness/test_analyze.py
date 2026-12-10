import json
import tempfile
import unittest
from pathlib import Path

from analyze import FairnessError, compute, load_manifest, measure, read_stats, write_outputs


def write_stats(path: Path, *, tid0: float, tid1: float | None = None, cycles: int = 100) -> None:
    lines = [
        f"system.cpu.commit.instsCommitted::{0} {tid0}",
        f"system.cpu.numCycles {cycles}",
    ]
    if tid1 is not None:
        lines.append(f"system.cpu.commit.instsCommitted::{1} {tid1}")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


class AnalyzeTest(unittest.TestCase):
    def make_manifest(self, root: Path) -> Path:
        paths = {}
        for name in ("f0", "f1", "sa0", "sa1", "sb0", "sb1", "pa", "pb"):
            paths[name] = root / f"{name}.txt"
        write_stats(paths["f0"], tid0=200)
        write_stats(paths["f1"], tid0=200)
        write_stats(paths["sa0"], tid0=180)
        write_stats(paths["sa1"], tid0=160)
        write_stats(paths["sb0"], tid0=170)
        write_stats(paths["sb1"], tid0=150)
        write_stats(paths["pa"], tid0=150, tid1=90)
        write_stats(paths["pb"], tid0=160, tid1=80)
        payload = {
            "pair": "test-pair",
            "threads": [
                {
                    "id": 0,
                    "name": "work0",
                    "full1": {"stats": "f0.txt", "tid": 0},
                    "solo_a": {"stats": "sa0.txt", "tid": 0},
                    "solo_b": {"stats": "sb0.txt", "tid": 0},
                },
                {
                    "id": 1,
                    "name": "work1",
                    "full1": {"stats": "f1.txt", "tid": 0},
                    "solo_a": {"stats": "sa1.txt", "tid": 0},
                    "solo_b": {"stats": "sb1.txt", "tid": 0},
                },
            ],
            "pair_a": {"stats": "pa.txt", "tids": [0, 1]},
            "pair_b": {"stats": "pb.txt", "tids": [0, 1]},
        }
        manifest = root / "manifest.json"
        manifest.write_text(json.dumps(payload), encoding="utf-8")
        return manifest

    def test_parser_and_measurement(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            stats = root / "stats.txt"
            stats.write_text(
                "system.cpu.committedInsts::0 200 # count\n"
                "system.cpu.baseStats.numCycles 100 # cycles\n",
                encoding="utf-8",
            )
            self.assertEqual(read_stats(stats)["system.cpu.committedInsts::0"], 200.0)
            measured = measure(stats, 0, "test")
            self.assertAlmostEqual(measured.ipc, 2.0)

    def test_compute_rows(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            manifest = load_manifest(self.make_manifest(root))
            result = compute(manifest)
            self.assertAlmostEqual(result["threads"][0]["s_i_a"], 150 / 180)
            self.assertAlmostEqual(result["threads"][1]["s_i_a"], 90 / 160)
            self.assertAlmostEqual(result["summary"]["stp_a"], 150 / 180 + 90 / 160)
            self.assertAlmostEqual(result["summary"]["f_min_a"], 90 / 160)
            self.assertAlmostEqual(result["summary"]["d_max_a"], 160 / 90)
            self.assertAlmostEqual(
                result["summary"]["u_a"], (160 / 90) / (180 / 150)
            )
            self.assertAlmostEqual(
                result["summary"]["u_b"], (150 / 80) / (170 / 160)
            )
            self.assertAlmostEqual(result["summary"]["pair_a_full1_efficiency"], 240 / 400)
            self.assertAlmostEqual(result["summary"]["pair_b_full1_efficiency"], 240 / 400)
            self.assertAlmostEqual(result["summary"]["solo_b_full1_partition_cost"], 320 / 400)
            self.assertAlmostEqual(result["summary"]["partition_cost_b"], 320 / 400)
            self.assertAlmostEqual(
                result["threads"][0]["partition_cost_i"], 170 / 200
            )

    def test_missing_stat_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            stats = root / "stats.txt"
            stats.write_text("system.cpu.numCycles 100\n", encoding="utf-8")
            with self.assertRaises(FairnessError):
                measure(stats, 0, "test")

    def test_output_files(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            manifest = load_manifest(self.make_manifest(root))
            result = compute(manifest)
            output = root / "out"
            write_outputs(result, output)
            self.assertTrue((output / "pair_metrics.csv").is_file())
            self.assertTrue((output / "summary.csv").is_file())
            self.assertTrue((output / "results.json").is_file())
            report = (output / "fairness_report.md").read_text(encoding="utf-8")
            self.assertIn("PairA / Full1", report)
            self.assertIn("PairB / Full1", report)
            self.assertIn("SoloB / Full1", report)
            self.assertIn("| Scenario | STP | F_min | D_max | U |", report)
            self.assertIn("PartitionCost", report)


if __name__ == "__main__":
    unittest.main()
