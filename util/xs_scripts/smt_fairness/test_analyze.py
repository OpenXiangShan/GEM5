import json
import tempfile
import unittest
from pathlib import Path

from analyze import (
    FairnessError,
    aggregate_results,
    compute,
    load_manifest,
    load_manifests,
    measure,
    read_stats,
    write_outputs,
)


def write_stats(
    path: Path,
    *,
    tid0: float,
    tid1: float | None = None,
    cycles: int = 100,
    extra_lines: tuple[str, ...] = (),
) -> None:
    lines = [
        f"system.cpu.commit.instsCommitted::{0} {tid0}",
        f"system.cpu.numCycles {cycles}",
    ]
    if tid1 is not None:
        lines.append(f"system.cpu.commit.instsCommitted::{1} {tid1}")
    lines.extend(extra_lines)
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def write_config(path: Path, mode: str, *, old_spmt: bool = False) -> None:
    dynamic = mode == "dynamic"
    lines = [
        f"enableSpMT={'false' if dynamic else 'true'}",
        f"smtROBPolicy={'DynamicBorrowing' if dynamic else 'Partitioned'}",
        f"smtLSQMode={'Shared' if dynamic or old_spmt else 'Independent'}",
        f"smtLSQPolicy={'DynamicBorrowing' if dynamic or old_spmt else 'Partitioned'}",
        f"smtPregPolicy={'Dynamic' if dynamic else 'Partitioned'}",
        "numROBEntries=352",
        "LQEntries=120",
        "SQEntries=64",
        "RARQEntries=72",
        "RAWQEntries=32",
        "SbufferEntries=16",
        "decodeWidth=5",
        "renameWidth=5",
        "commitWidth=8",
        "fetchWidth=32",
        "numPhysIntRegs=224",
        "numPhysFloatRegs=256",
        "numPhysVecRegs=256",
        "numPhysVecPredRegs=32",
        "smtFTQMode=Shared",
        "smtFTQPolicy=Partitioned",
    ]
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
        pair_extra = (
            "system.cpu.rename.renamedInsts::0 300",
            "system.cpu.rename.renamedInsts::1 100",
            "system.cpu.iew.dispatchedInsts::0 280",
            "system.cpu.iew.dispatchedInsts::1 120",
            "system.cpu.scheduler.intIQ0.instsNum::0 30",
            "system.cpu.scheduler.intIQ0.instsNum::1 20",
            "system.cpu.commit.ROBFull::0 5",
            "system.cpu.commit.ROBFull::1 7",
            "system.cpu.lsq.lqFullCycles::thread0 11",
            "system.cpu.lsq.lqFullCycles::thread1 13",
            "system.cpu.lsq.lsqFullCycles::thread0 11",
            "system.cpu.lsq.lsqFullCycles::thread1 13",
            "system.cpu.commit.ROBBorrowingStateChange::0 2",
            "system.cpu.commit.ROBBorrowingStateChange::1 3",
            "system.cpu.rename.pregDonorCycles::0 17",
            "system.cpu.rename.pregDonorCycles::1 19",
            "system.cpu.noProgressMaxCycles::0 23",
            "system.cpu.noProgressMaxCycles::1 29",
            "system.cpu.rename.smtStallEvents_ROBFull::0 4",
            "system.cpu.rename.smtStallEvents_ROBFull::1 2",
        )
        write_stats(paths["pa"], tid0=150, tid1=90, extra_lines=pair_extra)
        write_stats(paths["pb"], tid0=160, tid1=80, extra_lines=pair_extra)
        config_a = root / "config_a.ini"
        config_b = root / "config_b.ini"
        write_config(config_a, "dynamic")
        write_config(config_b, "spmt")
        payload = {
            "pair": "test-pair",
            "threads": [
                {
                    "id": 0,
                    "name": "work0",
                    "full1": {"stats": "f0.txt", "tid": 0},
                    "solo_a": {"stats": "sa0.txt", "tid": 0, "config": str(config_a)},
                    "solo_b": {"stats": "sb0.txt", "tid": 0, "config": str(config_b)},
                },
                {
                    "id": 1,
                    "name": "work1",
                    "full1": {"stats": "f1.txt", "tid": 0},
                    "solo_a": {"stats": "sa1.txt", "tid": 0, "config": str(config_a)},
                    "solo_b": {"stats": "sb1.txt", "tid": 0, "config": str(config_b)},
                },
            ],
            "pair_a": {"stats": "pa.txt", "tids": [0, 1], "config": str(config_a)},
            "pair_b": {"stats": "pb.txt", "tids": [0, 1], "config": str(config_b)},
            "measurement": {"mode": "fixed_work", "target_insts": 400000},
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
            self.assertEqual(result["threads"][0]["no_progress_max_cycles_a"], 23)
            self.assertEqual(result["summary"]["max_no_progress_b"], 29)
            self.assertEqual(result["measurement"]["mode"], "fixed_work")
            self.assertEqual(result["config_audit"]["status"], "pass")
            causal = result["causal"]["rows"][0]
            self.assertAlmostEqual(causal["rename_share"], 300 / 400)
            self.assertEqual(causal["iq_insts"], 30)
            self.assertEqual(causal["rob_full_cycles"], 5)
            self.assertEqual(causal["lq_full_cycles"], 11)
            self.assertEqual(causal["rob_borrow_changes"], 2)
            self.assertEqual(causal["dominant_stall_reason"], "ROBFull")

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
            self.assertIn("PairA/Full1", report)
            self.assertIn("PairB/Full1", report)
            self.assertIn("95% CI", report)
            self.assertIn("PartitionCost", report)
            self.assertTrue((output / "long_tail.csv").is_file())
            self.assertTrue((output / "causal_metrics.csv").is_file())
            self.assertIn("Long-tail summary", report)
            self.assertIn("Per-thread causal attribution", report)
            self.assertIn("Measurement: mode=fixed_work", report)
            self.assertIn("Pair configuration audit: passed", report)

    def test_multi_pair_aggregate(self) -> None:
        def result(name: str, stp: float, f_min: float, efficiency: float) -> dict:
            return {
                "summary": {
                    "pair": name,
                    "stp_a": stp,
                    "f_min_a": f_min,
                    "d_max_a": 1 / f_min,
                    "u_a": 1.1,
                    "max_no_progress_a": stp,
                    "pair_a_full1_efficiency": efficiency,
                    "stp_b": stp,
                    "f_min_b": f_min,
                    "d_max_b": 1 / f_min,
                    "u_b": 1.05,
                    "max_no_progress_b": stp,
                    "pair_b_full1_efficiency": efficiency,
                    "partition_cost_b": efficiency,
                }
            }

        aggregate = aggregate_results(
            [result("p1", 1.0, 0.8, 0.4), result("p2", 2.0, 0.9, 0.6)]
        )
        self.assertEqual(len(aggregate["pairs"]), 2)
        self.assertEqual(aggregate["long_tail"][0]["samples"], 2)
        self.assertEqual(aggregate["long_tail"][0]["p95"], 1.95)

    def test_multi_pair_manifest(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            first = json.loads(self.make_manifest(root).read_text(encoding="utf-8"))
            second = dict(first)
            second["pair"] = "test-pair-2"
            manifest = root / "matrix.json"
            manifest.write_text(
                json.dumps({"pairs": [first, second]}),
                encoding="utf-8",
            )
            self.assertEqual(
                [item.pair for item in load_manifests(manifest)],
                ["test-pair", "test-pair-2"],
            )

    def test_rejects_legacy_spmt_config(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            manifest_path = self.make_manifest(root)
            write_config(root / "config_b.ini", "spmt", old_spmt=True)
            with self.assertRaises(FairnessError):
                compute(load_manifest(manifest_path))


if __name__ == "__main__":
    unittest.main()
