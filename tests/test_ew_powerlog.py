"""The 24-hour power ledger (firmware/ew_system/powerlog.c, a portable pure function): compiled into a .so and driven with ctypes. The behaviour inside the system layer (sampling, saving, what an app sees)
is in tests/test_sys_resources.py; here are the rules that need exact numbers: differences of cumulative counters, a reboot, the ring, the view, and what a damaged record does."""
import ctypes
import unittest

from tests.support import build

HOURS = 24
H = 3600
T0 = 490000 * H                     # an hour boundary


class Counters(ctypes.Structure):
    _fields_ = [("awake_ms", ctypes.c_uint32 * 4), ("asleep_ms", ctypes.c_uint32), ("wakes", ctypes.c_uint32), ("wifi_ms", ctypes.c_uint32), ("refreshes", ctypes.c_uint32)]


class Slot(ctypes.Structure):
    _fields_ = [("hour", ctypes.c_uint32), ("awake_ms", ctypes.c_uint32 * 4), ("asleep_ms", ctypes.c_uint32), ("wifi_ms", ctypes.c_uint32),
                ("wakes", ctypes.c_uint16), ("refreshes", ctypes.c_uint16), ("pct", ctypes.c_int8), ("vbus", ctypes.c_uint8)]


class Ledger(ctypes.Structure):
    _fields_ = [("slot", Slot * HOURS), ("prev", Counters), ("have_prev", ctypes.c_uint8)]


class View(ctypes.Structure):
    _fields_ = [("battery", ctypes.c_int), ("vbus", ctypes.c_int), ("drain_x10", ctypes.c_int), ("remain_h", ctypes.c_int), ("asleep_pct", ctypes.c_int), ("hours", ctypes.c_uint),
                ("curve", ctypes.c_int * HOURS), ("awake_s", ctypes.c_uint32 * 4), ("asleep_s", ctypes.c_uint32), ("wakes", ctypes.c_uint32), ("refreshes", ctypes.c_uint32), ("wifi_s", ctypes.c_uint32)]


def lib():
    L = ctypes.CDLL(str(build("build/libew_powerlog.so")))
    L.ew_plog_init.argtypes = [ctypes.POINTER(Ledger)]
    L.ew_plog_sample.argtypes = [ctypes.POINTER(Ledger), ctypes.c_int64, ctypes.POINTER(Counters), ctypes.c_int, ctypes.c_int]
    L.ew_plog_sample.restype = ctypes.c_int
    L.ew_plog_view_get.argtypes = [ctypes.POINTER(Ledger), ctypes.c_int64, ctypes.c_int, ctypes.c_int, ctypes.POINTER(View)]
    L.ew_plog_save.argtypes = [ctypes.POINTER(Ledger), ctypes.c_char_p, ctypes.c_size_t]
    L.ew_plog_save.restype = ctypes.c_size_t
    L.ew_plog_load.argtypes = [ctypes.POINTER(Ledger), ctypes.c_char_p, ctypes.c_size_t]
    L.ew_plog_load.restype = ctypes.c_int
    return L


def counters(t0=0, t1=0, t2=0, t3=0, asleep=0, wakes=0, wifi=0, refreshes=0):
    c = Counters()
    c.awake_ms[:] = [t0, t1, t2, t3]
    c.asleep_ms, c.wakes, c.wifi_ms, c.refreshes = asleep, wakes, wifi, refreshes
    return c


class PowerLog(unittest.TestCase):
    def setUp(self):
        self.L = lib()
        self.l = Ledger()
        self.L.ew_plog_init(ctypes.byref(self.l))

    def sample(self, epoch, c, pct=50, vbus=0):
        return self.L.ew_plog_sample(ctypes.byref(self.l), epoch, ctypes.byref(c), pct, vbus)

    def view(self, now, battery=50, vbus=0):
        v = View()
        self.L.ew_plog_view_get(ctypes.byref(self.l), now, battery, vbus, ctypes.byref(v))
        return v

    def test_a_sample_adds_the_difference_of_the_cumulative_counters(self):
        self.sample(T0 + 100, counters(t0=1000, asleep=5000, wakes=3, refreshes=2))        # the first sample of a boot: everything since boot
        self.sample(T0 + 400, counters(t0=1500, t2=700, asleep=8000, wakes=4, wifi=900, refreshes=5))
        s = self.l.slot[(T0 // H) % HOURS]
        self.assertEqual((list(s.awake_ms), s.asleep_ms, s.wakes, s.wifi_ms, s.refreshes), ([1500, 0, 700, 0], 8000, 4, 900, 5))

    def test_a_counter_that_went_down_means_a_reboot_and_the_new_value_is_all_there_is(self):
        self.sample(T0 + 100, counters(t0=9000, wakes=10))
        self.sample(T0 + 400, counters(t0=500, wakes=1))                                   # rebooted: since boot it is 500 and 1
        s = self.l.slot[(T0 // H) % HOURS]
        self.assertEqual((s.awake_ms[0], s.wakes), (9500, 11))

    def test_the_ring_replaces_the_hour_of_a_day_ago_and_a_new_hour_is_reported(self):
        self.assertEqual(self.sample(T0 + 100, counters(t0=100)), 1)
        self.assertEqual(self.sample(T0 + 200, counters(t0=200)), 0)
        self.assertEqual(self.sample(T0 + 24 * H + 100, counters(t0=300)), 1)               # the same slot, a day later: starts clean
        s = self.l.slot[(T0 // H) % HOURS]
        self.assertEqual((s.hour, s.awake_ms[0]), (T0 // H + 24, 100))

    def test_the_view_covers_24_hours_ending_with_now_and_the_live_battery_wins(self):
        for k in range(6):
            self.sample(T0 + k * H + 100, counters(t0=1000 * (k + 1), asleep=10000 * (k + 1)), pct=90 - 2 * k)
        v = self.view(T0 + 5 * H + 200, battery=80)
        self.assertEqual(list(v.curve), [-1] * 18 + [90, 88, 86, 84, 82, 80])
        self.assertEqual((v.hours, v.drain_x10, v.remain_h), (6, 20, 80 * 10 // 20))
        self.assertEqual((v.awake_s[0], v.asleep_s), (6, 60))
        self.assertEqual(v.asleep_pct, 91)                                                # 60 s asleep of 66 s

    def test_hours_on_external_power_are_not_a_drain(self):
        for k, (pct, vb) in enumerate([(90, 0), (89, 0), (100, 1), (99, 0), (98, 0)]):
            self.sample(T0 + k * H + 100, counters(t0=1000 * (k + 1)), pct=pct, vbus=vb)
        v = self.view(T0 + 4 * H + 200, battery=98)
        self.assertEqual(v.drain_x10, 10)                                                 # only the pairs (90, 89) and (99, 98)
        v = self.view(T0 + 4 * H + 200, battery=98, vbus=1)
        self.assertEqual(v.remain_h, -1)

    def test_fewer_than_two_usable_pairs_say_nothing(self):
        self.sample(T0 + 100, counters(t0=100), pct=80)
        self.sample(T0 + H + 100, counters(t0=200), pct=79)
        v = self.view(T0 + H + 200, battery=80)
        self.assertEqual((v.drain_x10, v.remain_h), (-1, -1))

    def test_save_and_load_round_trip_and_damage_is_refused(self):
        for k in range(3):
            self.sample(T0 + k * H + 100, counters(t0=1000 * (k + 1), wifi=7 * (k + 1)), pct=70 - k)
        buf = ctypes.create_string_buffer(1024)
        n = self.L.ew_plog_save(ctypes.byref(self.l), buf, 1024)
        self.assertTrue(0 < n <= 1000)
        back = Ledger()
        self.assertEqual(self.L.ew_plog_load(ctypes.byref(back), buf.raw[:n], n), 0)
        for a, b in zip(self.l.slot, back.slot):
            self.assertEqual(bytes(a), bytes(b))
        self.assertEqual(back.have_prev, 0)                                                # the counters of a new boot start from zero
        for bad in (buf.raw[:n - 1], buf.raw[:n - 3] + b"\x00\x00\x00", b"\x02" + buf.raw[1:n]):
            damaged = Ledger()
            self.assertEqual(self.L.ew_plog_load(ctypes.byref(damaged), bad, len(bad)), -1)
            self.assertEqual(sum(s.hour for s in damaged.slot), 0)                         # and what it leaves is empty
        self.assertEqual(self.L.ew_plog_save(ctypes.byref(self.l), buf, 100), 0)            # a buffer that is too small writes nothing


if __name__ == "__main__":
    unittest.main()
