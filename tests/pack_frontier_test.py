"""Run with python3 -m unittest tests/pack_frontier_test.py."""

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts" / "bench"))

import pack_frontier as pf
import pack_partition as pp


def profile(balanced, jobs, size=100, scratch=100, elapsed=10):
    blocks = [dict(stage=stage, members=1, raw_bytes=raw, root_raw_bytes=0,
                   residual_words=0) for stage, raw in jobs]
    return dict(id="test", parallelism=2, two_pass=balanced, pack_bytes=size,
                scratch_size=scratch, largest_block_bytes=100, worst_job_peak=50,
                members=4, original_bytes=100, budget=0, flags=4, blocks=blocks,
                workers=[dict(w=2, pack_ms=elapsed, work_ms=elapsed)], encode_ms=1)


class FrontierTest(unittest.TestCase):
    def setUp(self):
        self.base = profile(False, [(1, 20), (2, 40), (2, 20), (2, 20)])

    def test_barrier_and_dispatch(self):
        self.assertEqual(pf.work(dict(raw_bytes=100, root_raw_bytes=4, residual_words=2)), 280)
        row = profile(True, [(1, 20), (2, 20), (2, 20), (2, 40)])
        index, work = pf.candidates(row)
        self.assertEqual(index["costs"], {1: 100, 2: 80})
        self.assertEqual(work["costs"], {1: 100, 2: 60})

    def test_budget_and_observed_miss(self):
        other = profile(True, [(1, 20), (2, 46), (2, 14), (2, 20)], size=90, elapsed=15)
        picks = pf.evaluate([other, self.base], 100, [100, 110])["picks"]
        self.assertEqual(picks[100]["choice"]["size"], 100)
        self.assertEqual(picks[110]["choice"]["size"], 90)
        self.assertTrue(picks[110]["miss"])
        self.assertEqual(picks[110]["oracle_bytes"], 100)

    def test_production_limits(self):
        # A 1% saving at the default budget buys exactly 10% more work.
        other = profile(False, [(1, 20), (2, 46), (2, 14), (2, 20)], size=99)
        pp.check_planner(self.base, other)
        other["blocks"][1]["raw_bytes"] += 1
        with self.assertRaises(ValueError):
            pp.check_planner(self.base, other)
        other["pack_bytes"] = 95
        pp.check_planner(self.base, other)
        other["scratch_size"] = 201
        with self.assertRaises(ValueError):
            pp.check_planner(self.base, other)
        other["pack_bytes"] = 101
        with self.assertRaises(ValueError):
            pp.check_planner(self.base, other)

    def test_memory_and_fallback(self):
        for field in ("scratch_size", "largest_block_bytes"):
            other = profile(True, [(2, 40), (2, 40)], size=80)
            other[field] = 201
            result = pf.evaluate([self.base, other], 200, [150])
            self.assertEqual(result["picks"][150]["choice"]["size"], 100)
        with self.assertRaises(ValueError):
            pf.evaluate([other], 200, [100])
        with self.assertRaises(ValueError):
            pf.evaluate([self.base, self.base], 200, [100])
