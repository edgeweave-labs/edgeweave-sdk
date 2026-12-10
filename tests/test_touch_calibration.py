"""ew_tcal_* in firmware/node_core/touch_cal.h, point by point: all 8 flag combinations
(swap x flip_x x flip_y) at the centre, both diagonals and out-of-range raw points
(clamp first, then mirror), invert/apply round-trips, the v0.1.9 default, and pack/unpack
(round-trip plus refusing a bad version or reserved bits).

Driven through build/fw/touch-cal-test (tests/c/touch_cal_test.c), which includes the
header directly (static inline, no link step).
"""
import subprocess
import unittest

from tests.support import build


class TouchCalibration(unittest.TestCase):
    def test_every_flag_combination_point_by_point(self):
        exe = build("build/fw/touch-cal-test")
        r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("touch_cal_test ok", r.stdout)


if __name__ == "__main__":
    unittest.main()
