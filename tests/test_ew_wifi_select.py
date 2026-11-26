"""Which Wi-Fi network to join (firmware/ew_system/wifi_select.c, pure, driven through ctypes): the merge of a scan and the order in which known networks are tried."""
import ctypes
import unittest

from tests.support import build

SSID_MAX = 32
CLOSE_DB = 10


class Ap(ctypes.Structure):
    _fields_ = [("ssid", ctypes.c_char * (SSID_MAX + 1)), ("rssi", ctypes.c_int), ("secure", ctypes.c_int)]


class Known(ctypes.Structure):
    _fields_ = [("ssid", ctypes.c_char * (SSID_MAX + 1)), ("last_ok", ctypes.c_int64), ("hidden", ctypes.c_int)]


def lib():
    L = ctypes.CDLL(str(build("build/libew_wifisel.so")))
    L.ew_wifi_scan_merge.argtypes = [ctypes.POINTER(Ap), ctypes.c_int, ctypes.POINTER(Ap), ctypes.c_int]
    L.ew_wifi_scan_merge.restype = ctypes.c_int
    L.ew_wifi_order.argtypes = [ctypes.POINTER(Ap), ctypes.c_int, ctypes.POINTER(Known), ctypes.c_int, ctypes.POINTER(ctypes.c_int), ctypes.c_int]
    L.ew_wifi_order.restype = ctypes.c_int
    return L


def aps(*rows):
    return (Ap * max(len(rows), 1))(*[Ap(s.encode(), r, int(sec)) for s, r, sec in rows])


def knowns(*rows):
    return (Known * max(len(rows), 1))(*[Known(s.encode(), t, int(h)) for s, t, h in rows])


class Merge(unittest.TestCase):
    def setUp(self):
        self.L = lib()

    def merge(self, *rows, cap=24):
        raw = aps(*rows)
        out = (Ap * cap)()
        n = self.L.ew_wifi_scan_merge(raw, len(rows), out, cap)
        return [(out[i].ssid.decode(), out[i].rssi, bool(out[i].secure)) for i in range(n)]

    def test_the_same_name_is_one_entry_with_the_strongest_signal(self):
        self.assertEqual(self.merge(("home", -70, True), ("home", -55, True), ("home", -80, True)), [("home", -55, True)])

    def test_sorted_strongest_first_and_equal_strength_by_name(self):
        got = self.merge(("b", -60, True), ("c", -50, False), ("a", -60, True), ("d", -90, True))
        self.assertEqual([g[0] for g in got], ["c", "a", "b", "d"])

    def test_entries_without_a_name_are_dropped(self):
        self.assertEqual(self.merge(("", -40, True), ("x", -70, True)), [("x", -70, True)])

    def test_the_entry_that_wins_the_name_brings_its_own_secure_flag(self):
        self.assertEqual(self.merge(("cafe", -80, True), ("cafe", -60, False)), [("cafe", -60, False)])

    def test_a_full_list_keeps_the_strongest_names(self):
        rows = [("n%02d" % i, -90 + i, True) for i in range(10)]
        got = self.merge(*rows, cap=4)
        self.assertEqual([g[0] for g in got], ["n09", "n08", "n07", "n06"])

    def test_nothing_in_nothing_out(self):
        self.assertEqual(self.merge(), [])


class Order(unittest.TestCase):
    def setUp(self):
        self.L = lib()

    def order(self, scan, known, max=8):
        out = (ctypes.c_int * 8)()
        s = aps(*scan) if scan is not None else aps()
        n = self.L.ew_wifi_order(s, len(scan) if scan is not None else -1, knowns(*known), len(known), out, max)
        return [out[i] for i in range(n)]

    def test_the_strongest_known_network_first(self):
        known = [("a", 100, False), ("b", 100, False), ("c", 100, False)]
        scan = [("a", -80, True), ("b", -50, True), ("c", -65, True)]
        self.assertEqual(self.order(scan, known), [1, 2, 0])         # b is more than 10 dB louder than a and c; c is 15 dB louder than a

    def test_within_ten_db_the_most_recent_success_wins(self):
        known = [("old", 100, False), ("new", 900, False)]
        self.assertEqual(self.order([("old", -50, True), ("new", -58, True)], known), [1, 0])     # 8 dB apart: the one that worked last goes first
        self.assertEqual(self.order([("old", -50, True), ("new", -60, True)], known), [1, 0])     # exactly 10 dB is still close
        self.assertEqual(self.order([("old", -50, True), ("new", -61, True)], known), [0, 1])     # 11 dB: the louder one

    def test_the_window_is_taken_from_the_strongest_one_that_is_left(self):
        known = [("a", 1, False), ("b", 2, False), ("c", 3, False)]
        scan = [("a", -40, True), ("b", -52, True), ("c", -62, True)]    # a first (alone in its window); then b (strongest left) with c 10 dB below it: c is more recent
        self.assertEqual(self.order(scan, known), [0, 2, 1])

    def test_a_known_network_that_is_not_in_range_is_not_tried(self):
        known = [("here", 10, False), ("away", 999, False)]
        self.assertEqual(self.order([("here", -70, True)], known), [0])

    def test_a_hidden_known_network_is_tried_after_the_visible_ones(self):
        known = [("hid", 999, True), ("vis", 10, False)]
        self.assertEqual(self.order([("vis", -85, True)], known), [1, 0])

    def test_without_a_scan_everything_is_tried_most_recent_first(self):
        known = [("a", 10, False), ("b", 300, False), ("c", 200, True)]
        self.assertEqual(self.order(None, known), [1, 2, 0])

    def test_an_empty_scan_tries_only_the_hidden_ones(self):
        known = [("a", 10, False), ("b", 300, True)]
        self.assertEqual(self.order([], known), [1])

    def test_unknown_times_fall_back_to_the_stronger_signal(self):
        known = [("a", 0, False), ("b", 0, False)]
        self.assertEqual(self.order([("a", -60, True), ("b", -55, True)], known), [1, 0])

    def test_never_more_than_the_room_given(self):
        known = [("a", 3, False), ("b", 2, False), ("c", 1, False)]
        self.assertEqual(self.order([("a", -50, True), ("b", -50, True), ("c", -50, True)], known, max=2), [0, 1])

    def test_nothing_known_nothing_to_try(self):
        self.assertEqual(self.order([("a", -50, True)], []), [])


if __name__ == "__main__":
    unittest.main()
