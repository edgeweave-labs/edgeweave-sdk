"""The status bar Wi-Fi mark's two rules (firmware/ew_system/wifi_level.c, pure, driven through ctypes): the signal level with a hysteresis, and which of the six pictures to draw.

The thresholds are the shell's numbers (ew_shell.h), so the tests use their own: good at -67 dBm or stronger, fair at -75 or stronger, a hysteresis of 5 dB."""
import ctypes
import unittest

from tests.support import build

NONE, WEAK, FAIR, GOOD = 0, 1, 2, 3
ICON_GOOD, ICON_FAIR, ICON_WEAK, ICON_NONE, ICON_SLEEP, ICON_BORROW = range(6)


class Profile(ctypes.Structure):
    _fields_ = [("good_dbm", ctypes.c_int), ("fair_dbm", ctypes.c_int), ("hyst_db", ctypes.c_int)]


P = Profile(-67, -75, 5)


def lib():
    L = ctypes.CDLL(str(build("build/libew_wifi.so")))
    L.ew_wifi_level_next.argtypes = [ctypes.POINTER(Profile), ctypes.c_int, ctypes.c_int]
    L.ew_wifi_icon.argtypes = [ctypes.c_int] * 4          # link_wifi, link_borrow, asleep, level
    return L


class Level(unittest.TestCase):
    def setUp(self):
        self.L = lib()

    def next(self, prev, rssi, p=P):
        return self.L.ew_wifi_level_next(ctypes.byref(p) if p is not None else None, prev, rssi)

    def run_seq(self, start, seq):
        lv, out = start, []
        for r in seq:
            lv = self.next(lv, r)
            out.append(lv)
        return out

    def test_the_first_answer_of_a_connection_uses_the_plain_thresholds(self):
        self.assertEqual([self.next(NONE, r) for r in (-40, -67, -68, -75, -76, -90)], [GOOD, GOOD, FAIR, FAIR, WEAK, WEAK])

    def test_a_strength_that_jitters_around_a_threshold_keeps_its_level(self):
        # around -67 (good/fair), starting good: it takes -73 (below -67 - 5) to leave good
        self.assertEqual(self.run_seq(GOOD, [-66, -68, -70, -72, -69, -67, -71, -72]), [GOOD] * 8)
        # starting fair: -62 (-67 + 5) is needed to get back up; -63 and -65 are not enough
        self.assertEqual(self.run_seq(FAIR, [-66, -64, -63, -68, -65]), [FAIR] * 5)
        # around -75 (fair/weak)
        self.assertEqual(self.run_seq(FAIR, [-74, -76, -78, -79, -77, -75]), [FAIR] * 6)
        self.assertEqual(self.run_seq(WEAK, [-76, -74, -72, -71, -73]), [WEAK] * 5)

    def test_a_level_changes_once_the_threshold_is_crossed_by_the_hysteresis(self):
        self.assertEqual(self.next(GOOD, -73), FAIR)
        self.assertEqual(self.next(FAIR, -62), GOOD)
        self.assertEqual(self.next(FAIR, -81), WEAK)
        self.assertEqual(self.next(WEAK, -70), FAIR)
        self.assertEqual(self.next(WEAK, -60), GOOD)              # a big jump skips a level
        self.assertEqual(self.next(GOOD, -95), WEAK)

    def test_no_strength_or_no_thresholds_is_always_good(self):
        for prev in (NONE, WEAK, FAIR, GOOD):
            self.assertEqual(self.next(prev, 0), GOOD)                               # this platform cannot measure it
            self.assertEqual(self.next(prev, -90, Profile(0, 0, 0)), GOOD)           # the shell gave no thresholds
            self.assertEqual(self.next(prev, -90, None), GOOD)


class Picture(unittest.TestCase):
    def setUp(self):
        self.L = lib()

    def icon(self, wifi, borrow, asleep, level):
        return self.L.ew_wifi_icon(wifi, borrow, asleep, level)

    def test_wifi_up_draws_its_level(self):
        self.assertEqual([self.icon(1, 0, 0, lv) for lv in (GOOD, FAIR, WEAK)], [ICON_GOOD, ICON_FAIR, ICON_WEAK])
        self.assertEqual(self.icon(1, 0, 0, NONE), ICON_GOOD)

    def test_no_wifi_is_sleep_only_when_the_radio_was_turned_off_on_purpose(self):
        self.assertEqual(self.icon(0, 0, 1, NONE), ICON_SLEEP)
        self.assertEqual(self.icon(0, 0, 0, NONE), ICON_NONE)                         # on but not connected
        self.assertNotEqual(ICON_SLEEP, ICON_NONE)

    def test_a_borrowed_network_has_its_own_picture_and_wifi_with_an_ip_beats_it(self):
        self.assertEqual(self.icon(0, 1, 0, NONE), ICON_BORROW)
        self.assertEqual(self.icon(0, 1, 1, NONE), ICON_BORROW)                       # the radio is off on purpose and the network is the host's: the host's wins over "sleep"
        self.assertEqual(self.icon(1, 1, 0, FAIR), ICON_FAIR)                         # an IP of its own beats borrowing
        self.assertEqual(self.icon(1, 0, 1, WEAK), ICON_WEAK)


if __name__ == "__main__":
    unittest.main()
