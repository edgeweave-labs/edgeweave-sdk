"""The order of the net.http providers (firmware/ew_system/net_route.c, pure, through ctypes): Wi-Fi, then 4G, then the host's network, then nothing."""
import ctypes
import itertools
import unittest

from tests.support import ROOT, build

NONE, WIFI, CELLULAR, BORROW = 0, 1, 2, 3          # EW_LINK_* (ew_system.h)


def lib():
    L = ctypes.CDLL(str(build("build/libew_netroute.so")))
    L.ew_net_pick.argtypes = [ctypes.c_int] * 3
    return L


class Order(unittest.TestCase):
    def setUp(self):
        self.pick = lib().ew_net_pick

    def test_the_order_for_every_combination(self):
        want = {(0, 0, 0): NONE, (0, 0, 1): BORROW, (0, 1, 0): CELLULAR, (0, 1, 1): CELLULAR,
                (1, 0, 0): WIFI, (1, 0, 1): WIFI, (1, 1, 0): WIFI, (1, 1, 1): WIFI}
        for combo in itertools.product((0, 1), repeat=3):
            self.assertEqual(self.pick(*combo), want[combo], combo)

    def test_any_non_zero_counts(self):
        self.assertEqual(self.pick(5, 0, 0), WIFI)
        self.assertEqual(self.pick(0, 0, -1), BORROW)

    def test_the_values_are_the_system_layers(self):
        src = (ROOT / "firmware" / "ew_system" / "ew_system.h").read_text(encoding="utf-8")
        self.assertIn("enum { EW_LINK_NONE = 0, EW_LINK_WIFI, EW_LINK_CELLULAR, EW_LINK_BORROW };", src)


if __name__ == "__main__":
    unittest.main()
