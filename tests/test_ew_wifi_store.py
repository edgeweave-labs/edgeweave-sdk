"""The list of known Wi-Fi networks as a value (firmware/ew_system/wifi_store.c, pure, driven through ctypes): the rules for changing it and the blob that a board keeps in its storage."""
import ctypes
import unittest

from tests.support import build

SSID_MAX, PW_MAX, KNOWN_MAX = 32, 63, 8


class Entry(ctypes.Structure):
    _fields_ = [("ssid", ctypes.c_char * (SSID_MAX + 1)), ("password", ctypes.c_char * (PW_MAX + 1)), ("last_ok", ctypes.c_int64), ("hidden", ctypes.c_uint8)]


class List(ctypes.Structure):
    _fields_ = [("e", Entry * KNOWN_MAX), ("n", ctypes.c_int)]


class Last(ctypes.Structure):
    _fields_ = [("ssid", ctypes.c_char * (SSID_MAX + 1)), ("channel", ctypes.c_uint8), ("bssid", ctypes.c_uint8 * 6)]


class Known(ctypes.Structure):
    _fields_ = [("ssid", ctypes.c_char * (SSID_MAX + 1)), ("last_ok", ctypes.c_int64), ("hidden", ctypes.c_int)]


def lib():
    L = ctypes.CDLL(str(build("build/libew_wifistore.so")))
    P = ctypes.POINTER
    L.ew_wifi_list_init.argtypes = [P(List)]
    L.ew_wifi_list_find.argtypes = [P(List), ctypes.c_char_p]
    L.ew_wifi_list_put.argtypes = [P(List), ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_int64]
    L.ew_wifi_list_touch.argtypes = [P(List), ctypes.c_char_p, ctypes.c_int64]
    L.ew_wifi_list_remove.argtypes = [P(List), ctypes.c_char_p]
    L.ew_wifi_list_view.argtypes = [P(List), P(Known), ctypes.c_int]
    L.ew_wifi_list_seed.argtypes = [P(List), ctypes.c_char_p, ctypes.c_char_p]
    L.ew_wifi_list_encode.argtypes = [P(List), ctypes.c_char_p, ctypes.c_size_t]
    L.ew_wifi_list_encode.restype = ctypes.c_size_t
    L.ew_wifi_list_decode.argtypes = [P(List), ctypes.c_char_p, ctypes.c_size_t]
    L.ew_wifi_last_clear.argtypes = [P(Last)]
    L.ew_wifi_last_set.argtypes = [P(Last), ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p]
    L.ew_wifi_last_direct.argtypes = [P(Last), P(List)]
    L.ew_wifi_last_encode.argtypes = [P(Last), ctypes.c_char_p, ctypes.c_size_t]
    L.ew_wifi_last_encode.restype = ctypes.c_size_t
    L.ew_wifi_last_decode.argtypes = [P(Last), ctypes.c_char_p, ctypes.c_size_t]
    return L


class Store(unittest.TestCase):
    def setUp(self):
        self.L = lib()
        self.l = List()
        self.L.ew_wifi_list_init(ctypes.byref(self.l))

    def put(self, ssid, pw="password1", hidden=0, now=100):
        return self.L.ew_wifi_list_put(ctypes.byref(self.l), ssid.encode(), pw.encode() if pw is not None else None, hidden, now)

    def names(self):
        return [self.l.e[i].ssid.decode() for i in range(self.l.n)]

    def view(self):
        out = (Known * KNOWN_MAX)()
        n = self.L.ew_wifi_list_view(ctypes.byref(self.l), out, KNOWN_MAX)
        return [(out[i].ssid.decode(), out[i].last_ok, out[i].hidden) for i in range(n)]

    def blob(self):
        buf = ctypes.create_string_buffer(2048)
        n = self.L.ew_wifi_list_encode(ctypes.byref(self.l), buf, 2048)
        return buf.raw[:n]

    def decode(self, blob):
        out = List()
        rc = self.L.ew_wifi_list_decode(ctypes.byref(out), blob, len(blob))
        return rc, out

    def test_a_name_is_in_the_list_once_and_a_second_join_replaces_the_password(self):
        self.put("home", "first-pass", now=10)
        self.put("home", "second-pass", now=20)
        self.assertEqual(self.names(), ["home"])
        self.assertEqual(self.l.e[0].password, b"second-pass")
        self.assertEqual(self.l.e[0].last_ok, 20)

    def test_a_full_list_drops_the_network_that_worked_longest_ago(self):
        for i in range(KNOWN_MAX):
            self.put("n%d" % i, now=100 + i)
        self.assertEqual(self.l.n, KNOWN_MAX)
        self.put("newcomer", now=500)
        self.assertEqual(self.l.n, KNOWN_MAX)
        self.assertNotIn("n0", self.names())
        self.assertIn("newcomer", self.names())
        self.assertIn("n1", self.names())

    def test_an_unknown_time_is_the_oldest(self):
        for i in range(KNOWN_MAX):
            self.put("n%d" % i, now=0 if i == 3 else 100 + i)
        self.put("newcomer", now=500)
        self.assertNotIn("n3", self.names())

    def test_a_name_or_password_that_does_not_fit_is_refused_and_changes_nothing(self):
        self.assertEqual(self.put(""), -1)
        self.assertEqual(self.put("x" * 33), -1)
        self.assertEqual(self.put("ok", "p" * 64), -1)
        self.assertEqual(self.l.n, 0)
        self.assertEqual(self.put("x" * 32, "p" * 63), 0)

    def test_an_open_network_has_an_empty_password(self):
        self.assertEqual(self.put("cafe", None), 0)
        self.assertEqual(self.l.e[0].password, b"")

    def test_forgetting_removes_the_name_and_clears_the_password(self):
        self.put("a", "pass-aaaa")
        self.put("b", "pass-bbbb")
        self.assertEqual(self.L.ew_wifi_list_remove(ctypes.byref(self.l), b"a"), 0)
        self.assertEqual(self.names(), ["b"])
        self.assertEqual(bytes(self.l.e[1].password), b"")                      # the slot behind the end does not keep the old password
        self.assertEqual(self.L.ew_wifi_list_remove(ctypes.byref(self.l), b"a"), -1)

    def test_touch_moves_the_time_and_needs_a_known_name(self):
        self.put("a", now=10)
        self.assertEqual(self.L.ew_wifi_list_touch(ctypes.byref(self.l), b"a", 99), 0)
        self.assertEqual(self.l.e[0].last_ok, 99)
        self.assertEqual(self.L.ew_wifi_list_touch(ctypes.byref(self.l), b"zzz", 99), -1)

    def test_the_view_has_names_and_times_only_most_recent_first(self):
        self.put("old", "pass-old-1", now=10)
        self.put("new", "pass-new-1", now=300)
        self.put("mid", "pass-mid-1", hidden=1, now=200)
        self.assertEqual(self.view(), [("new", 300, 0), ("mid", 200, 1), ("old", 10, 0)])
        self.assertEqual([f[0] for f in Known._fields_], ["ssid", "last_ok", "hidden"])       # there is no field a password could be in

    def test_the_blob_round_trips(self):
        self.put("one", "password-one", now=111)
        self.put("two", "", hidden=1, now=222)
        rc, out = self.decode(self.blob())
        self.assertEqual(rc, 0)
        self.assertEqual([(out.e[i].ssid, out.e[i].password, out.e[i].last_ok, out.e[i].hidden) for i in range(out.n)],
                         [(b"one", b"password-one", 111, 0), (b"two", b"", 222, 1)])

    def test_an_empty_list_is_a_valid_blob_not_an_unreadable_one(self):
        rc, out = self.decode(self.blob())
        self.assertEqual((rc, out.n), (0, 0))

    def test_a_damaged_blob_is_unreadable_and_leaves_the_list_empty(self):
        self.put("one", "password-one", now=111)
        good = self.blob()
        for bad in (good[:-1], good[:5], b"", bytes([9]) + good[1:], good[:6] + bytes([good[6] ^ 1]) + good[7:], good + b"\x00"):
            rc, out = self.decode(bad)
            self.assertEqual((rc, out.n), (-1, 0), bad[:8])

    def test_the_seed_goes_in_once_and_empty_build_values_add_nothing(self):
        self.assertEqual(self.L.ew_wifi_list_seed(ctypes.byref(self.l), b"build-net", b"build-pass"), 0)
        self.assertEqual((self.names(), self.l.e[0].password, self.l.e[0].last_ok), (["build-net"], b"build-pass", 0))
        fresh = List()
        self.L.ew_wifi_list_init(ctypes.byref(fresh))
        self.assertEqual(self.L.ew_wifi_list_seed(ctypes.byref(fresh), b"", b""), -1)
        self.assertEqual(fresh.n, 0)


BSSID = bytes([0x3c, 0x84, 0x6a, 0x11, 0x22, 0x33])
OTHER = bytes([0x3c, 0x84, 0x6a, 0x44, 0x55, 0x66])


class LastAccessPoint(unittest.TestCase):
    """0-3: the access point that worked last (its channel and BSSID) is remembered, so the next window can join it directly instead of scanning every channel (about 2.4 s of radio): the direct attempt first,
    the scan only when it fails. The memory is a value of its own, in a key of its own: the blob of the list is not touched (the factory rescue image reads that blob and is never updated over the air), and it
    holds no password (the password is the list's)."""

    def setUp(self):
        self.L = lib()
        self.l = List()
        self.L.ew_wifi_list_init(ctypes.byref(self.l))
        self.a = Last()
        self.L.ew_wifi_last_clear(ctypes.byref(self.a))

    def put(self, ssid, now=100):
        self.L.ew_wifi_list_put(ctypes.byref(self.l), ssid.encode(), b"password1", 0, now)

    def set(self, ssid="home", channel=6, bssid=BSSID):
        return self.L.ew_wifi_last_set(ctypes.byref(self.a), ssid.encode(), channel, bssid)

    def direct(self):
        return self.L.ew_wifi_last_direct(ctypes.byref(self.a), ctypes.byref(self.l))

    def test_nothing_remembered_means_scan(self):
        self.put("home")
        self.assertEqual(self.direct(), 0)

    def test_a_remembered_access_point_of_a_known_network_is_tried_directly(self):
        self.put("home")
        self.assertEqual(self.set(), 0)
        self.assertEqual((self.a.ssid, self.a.channel, bytes(self.a.bssid)), (b"home", 6, BSSID))
        self.assertEqual(self.direct(), 1)

    def test_forgetting_the_network_ends_the_shortcut_with_it(self):
        """The password is the list's: no name in the list, nothing to join with."""
        self.put("home")
        self.set()
        self.L.ew_wifi_list_remove(ctypes.byref(self.l), b"home")
        self.assertEqual(self.direct(), 0)

    def test_what_is_not_a_channel_or_an_address_is_refused_and_changes_nothing(self):
        self.put("home")
        self.set()
        for ssid, ch, mac in (("home", 0, BSSID), ("home", 15, BSSID), ("home", 6, bytes(6)), ("home", 6, b"\xff" * 6), ("", 6, BSSID), ("x" * 33, 6, BSSID)):
            self.assertEqual(self.set(ssid, ch, mac), -1, (ssid, ch, mac))
        self.assertEqual((self.a.ssid, self.a.channel, bytes(self.a.bssid)), (b"home", 6, BSSID))

    def test_the_blob_round_trips_and_a_cleared_one_has_nothing_to_write(self):
        buf = ctypes.create_string_buffer(256)
        self.assertEqual(self.L.ew_wifi_last_encode(ctypes.byref(self.a), buf, 256), 0)
        self.set("home", 11, OTHER)
        n = self.L.ew_wifi_last_encode(ctypes.byref(self.a), buf, 256)
        self.assertGreater(n, 0)
        out = Last()
        self.assertEqual(self.L.ew_wifi_last_decode(ctypes.byref(out), buf.raw[:n], n), 0)
        self.assertEqual((out.ssid, out.channel, bytes(out.bssid)), (b"home", 11, OTHER))

    def test_a_damaged_blob_is_nothing_remembered_and_never_an_error_for_the_connection(self):
        self.set()
        buf = ctypes.create_string_buffer(256)
        n = self.L.ew_wifi_last_encode(ctypes.byref(self.a), buf, 256)
        good = buf.raw[:n]
        for bad in (good[:-1], good[:3], b"", bytes([9]) + good[1:], good[:5] + bytes([good[5] ^ 1]) + good[6:], good + b"\x00"):
            out = Last()
            self.assertEqual(self.L.ew_wifi_last_decode(ctypes.byref(out), bad, len(bad)), -1, bad[:6])
            self.assertEqual((out.ssid, out.channel), (b"", 0))

    def test_the_access_point_moved_the_direct_attempt_fails_the_scan_finds_the_new_one_and_it_is_remembered(self):
        """The whole story of 'after changing the access point it still connects': direct, failure forgotten, scan, success remembered."""
        self.put("home")
        self.set("home", 6, BSSID)
        self.assertEqual(self.direct(), 1, "window 1: knock on the remembered one")
        self.L.ew_wifi_last_clear(ctypes.byref(self.a))                                    # it did not answer: forgotten at once
        self.assertEqual(self.direct(), 0, "the scan comes next")
        self.assertEqual(self.set("home", 11, OTHER), 0)                                   # the scan found the same network on another access point and it connected: remembered
        self.assertEqual(self.direct(), 1, "window 2: the new one")
        self.assertEqual((self.a.channel, bytes(self.a.bssid)), (11, OTHER))

    def test_the_memory_has_no_password_in_it(self):
        self.assertEqual([f[0] for f in Last._fields_], ["ssid", "channel", "bssid"])

    def test_the_blob_of_the_list_is_the_one_the_factory_rescue_image_reads(self):
        """The list's blob keeps its version: a newer main image must not make the rescue image (flashed once, never updated) think the list is unreadable."""
        self.put("home")
        buf = ctypes.create_string_buffer(2048)
        n = self.L.ew_wifi_list_encode(ctypes.byref(self.l), buf, 2048)
        self.assertEqual(buf.raw[0], 1)
        self.assertEqual(n, 2 + 3 + 4 + 9 + 8 + 4)


if __name__ == "__main__":
    unittest.main()
