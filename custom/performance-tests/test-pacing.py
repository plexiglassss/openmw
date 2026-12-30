"""The offline comparison cannot compensate for stutter with better average FPS."""
from pathlib import Path
import runpy
import unittest

compare = runpy.run_path(str(Path(__file__).with_name("compare-pacing.py")))["compare"]


def sample(frames, load=50):
    return {"profile": "fixed", "scenes": {"walk": {"blocks_ms": [frames], "timings_ms": {"load": load}}}}


class PacingTest(unittest.TestCase):
    def test_gate(self):
        ref = sample([10] * 100)
        self.assertTrue(compare(ref, ref)["meets_reference"])
        faster = sample([8] * 45 + [13, 14] + [8] * 53)
        rows = compare(ref, faster)
        self.assertFalse(rows["meets_reference"])
        scene = rows["scenes"]["walk"]
        self.assertNotIn("fps", scene["regressions"])
        self.assertIn("spike_percent", scene["regressions"])
        self.assertEqual(scene["candidate"]["bursts"], 1)
        self.assertEqual(scene["candidate"]["below33"], 2)
        self.assertFalse(compare(ref, sample([8]*100, 51))["meets_reference"])

    def test_freezes(self):
        ref = sample([10] * 100)
        frozen = sample([10]*50 + [510] + [10]*49)
        row = compare(ref, frozen)["scenes"]["walk"]
        self.assertEqual(row["candidate"]["eligible"], 59)
        self.assertIn("over500", row["regressions"])
        with self.assertRaises(ValueError):
            compare(ref, sample([10]*20))


if __name__ == "__main__":
    unittest.main()
