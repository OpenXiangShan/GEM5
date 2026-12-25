"""Check the offline per-PC threshold selection against small exhaustive cases."""

import itertools
import random
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "util/xs_scripts"))
from select_constant_windows import choose, match_512


class TestWindows(unittest.TestCase):
    def test_zero_failures(self):
        counts = {
            1: {32: (16, 0, 1), 64: (13, 0, 0), 128: (7, 0, 0)},
            2: {32: (3, 1, 0), 512: (1024, 0, 0)},
            3: {32: (0, 0, 0)},
        }
        self.assertEqual(choose(counts, 32), {1: 64})
        self.assertEqual(choose(counts, 128), {1: 128})
        self.assertEqual(match_512({1: counts[1]}, 32), {1: 64})

    def test_maximum_coverage(self):
        # W512 supplies a separate bound for each kind of failure.
        # Include benchmarks without a single W512 prediction.
        try:
            from scipy.optimize import milp  # noqa: F401
        except ImportError:
            self.skipTest("scipy.optimize.milp is optional")

        rng = random.Random(12345)
        for case in range(90):
            counts = {}
            for pc in range(rng.randint(1, 5)):
                rows = {}
                trials = wrong = broken = 0
                for w in (256, 128, 64, 32):
                    n = rng.randint(0, 25)
                    if not n:
                        continue
                    trials += n
                    wrong += rng.randint(0, min(n, 3))
                    broken += rng.randint(0, min(n, 3))
                    rows[w] = (trials, wrong, broken)
                if rng.random() < 0.6:
                    rows[512] = (rng.randint(10, 100), rng.randint(0, 5),
                                 rng.randint(0, 6))
                counts[pc] = rows

            base, errors, breaks = (
                sum(r.get(512, (0, 0, 0))[i] for r in counts.values())
                for i in range(3)
            )

            def feasible(n, e, b):
                return (e * max(1, base) <= n * errors and
                        b * max(1, base) <= n * breaks)

            choices = [[(0, 0, 0)] + [v for w, v in r.items() if w < 512]
                       for r in counts.values()]
            optimum = 0
            for combination in itertools.product(*choices):
                n, e, b = map(sum, zip(*combination))
                if feasible(n, e, b):
                    optimum = max(optimum, n)
            policy = match_512(counts, 32)
            n, e, b = (sum(counts[p][w][i] for p, w in policy.items())
                       for i in range(3))
            self.assertTrue(feasible(n, e, b), case)
            self.assertEqual(n, optimum, case)


if __name__ == "__main__":
    unittest.main()
