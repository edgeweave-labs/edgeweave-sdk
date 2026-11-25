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


class Owner(ctypes.Structure):
    _fields_ = [("id", ctypes.c_char * 28), ("uc", ctypes.c_uint32 * HOURS), ("est", ctypes.c_uint32 * HOURS)]


class Ledger(ctypes.Structure):
    _fields_ = [("slot", Slot * HOURS), ("prev", Counters), ("have_prev", ctypes.c_uint8), ("sys", Owner), ("app", Owner * 12), ("ema16", ctypes.c_uint16 * 2), ("have_ema", ctypes.c_uint8)]


class Share(ctypes.Structure):
    _fields_ = [("pct", ctypes.c_int), ("est", ctypes.c_int)]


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
    L.ew_plog_charge.argtypes = [ctypes.POINTER(Ledger), ctypes.c_int64, ctypes.c_char_p, ctypes.c_uint32, ctypes.c_int]
    L.ew_plog_charge.restype = ctypes.c_int
    L.ew_plog_ema_note.argtypes = [ctypes.POINTER(Ledger), ctypes.c_uint, ctypes.c_int, ctypes.c_uint32]
    L.ew_plog_ema_get16.argtypes = [ctypes.POINTER(Ledger), ctypes.c_uint]
    L.ew_plog_ema_get16.restype = ctypes.c_uint
    L.ew_plog_shares.argtypes = [ctypes.POINTER(Ledger), ctypes.c_int64, ctypes.POINTER(ctypes.c_char_p), ctypes.c_uint, ctypes.POINTER(Share), ctypes.POINTER(Share)]
    L.ew_plog_shares.restype = ctypes.c_uint64
    L.ew_plog_owners_save.argtypes = [ctypes.POINTER(Ledger), ctypes.c_char_p, ctypes.c_size_t]
    L.ew_plog_owners_save.restype = ctypes.c_size_t
    L.ew_plog_owners_load.argtypes = [ctypes.POINTER(Ledger), ctypes.c_char_p, ctypes.c_size_t]
    L.ew_plog_owners_load.restype = ctypes.c_int
    return L


def counters(t0=0, t1=0, t2=0, t3=0, asleep=0, wakes=0, wifi=0, refreshes=0):
    c = Counters()
    c.awake_ms[:] = [t0, t1, t2, t3]
    c.asleep_ms, c.wakes, c.wifi_ms, c.refreshes = asleep, wakes, wifi, refreshes
    return c


class Base(unittest.TestCase):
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



class PowerLog(Base):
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


MC = 1000                           # 1 mA for 1 s is 1000 uC (mA x ms)


class OwnerCharge(Base):
    """APP-POWER: the charge of each owner (an app, or the system) in the same hour slots, and the share of the last 24 hours."""

    def charge(self, epoch, who, mas, est=0):
        return self.L.ew_plog_charge(ctypes.byref(self.l), epoch, who, int(mas * MC), est)

    def shares(self, now, ids):
        arr = (ctypes.c_char_p * max(1, len(ids)))(*ids)
        out = (Share * max(1, len(ids)))()
        sysp = Share()
        total = self.L.ew_plog_shares(ctypes.byref(self.l), now, arr, len(ids), out, ctypes.byref(sysp))
        return total, [(o.pct, bool(o.est)) for o in out[:len(ids)]], (sysp.pct, bool(sysp.est))

    def test_the_shares_follow_the_charge_and_add_up_to_exactly_100(self):
        self.charge(T0 + 100, b"A", 80 * 600)                  # an app in front for 10 minutes at 80 mA
        self.charge(T0 + 200, b"B", 60 * 300)                  # another for 5 minutes at 60 mA
        self.charge(T0 + 300, b"", 2 * 3600)                   # an hour locked at 2 mA: the system
        total, apps, sysp = self.shares(T0 + 400, [b"A", b"B", b"C"])
        self.assertEqual(total, (48000 + 18000 + 7200) * MC)
        self.assertEqual(apps, [(65, False), (25, False), (0, False)])                     # 65.57, 24.59, 0
        self.assertEqual(sysp, (10, False))                                                # 9.84: the largest remainder goes here
        self.assertEqual(sum(p for p, _ in apps) + sysp[0], 100)

    def test_nothing_recorded_says_so_instead_of_zero(self):
        total, apps, sysp = self.shares(T0 + 100, [b"A"])
        self.assertEqual((total, apps, sysp), (0, [(-1, False)], (-1, False)))

    def test_whatever_is_not_listed_counts_for_the_system(self):
        self.charge(T0 + 100, b"gone", 100)
        self.charge(T0 + 100, b"A", 100)
        self.charge(T0 + 100, b"", 200)
        total, apps, sysp = self.shares(T0 + 200, [b"A"])
        self.assertEqual((apps, sysp), ([(25, False)], (75, False)))

    def test_the_estimate_flag_needs_more_than_half_of_the_owners_own_charge(self):
        self.charge(T0 + 100, b"A", 300, est=1)
        self.charge(T0 + 100, b"A", 100)
        self.charge(T0 + 100, b"B", 100, est=1)
        self.charge(T0 + 100, b"B", 100)
        _, apps, _ = self.shares(T0 + 200, [b"A", b"B"])
        self.assertEqual([e for _, e in apps], [True, False])                              # 300 of 400 vs exactly half

    def test_only_the_last_24_hours_count_and_a_reused_slot_starts_clean(self):
        self.charge(T0 + 100, b"A", 100)
        self.charge(T0 + 5 * H + 100, b"B", 100)
        total, apps, _ = self.shares(T0 + 23 * H + 100, [b"A", b"B"])
        self.assertEqual(apps, [(50, False), (50, False)])
        total, apps, _ = self.shares(T0 + 24 * H + 100, [b"A", b"B"])                      # the hour of A is a day old
        self.assertEqual(apps, [(0, False), (100, False)])
        self.assertEqual(self.charge(T0 + 24 * H + 200, b"B", 100), 1)                     # the slot of A's hour is taken by a new hour: reported (the caller saves)
        s = self.l.slot[(T0 // H) % HOURS]
        self.assertEqual(s.hour, T0 // H + 24)
        self.assertEqual(self.l.sys.uc[(T0 // H) % HOURS], 0)

    def test_a_charge_does_not_disturb_the_counters_of_the_same_hour(self):
        self.sample(T0 + 100, counters(t0=1000, asleep=5000))
        self.charge(T0 + 150, b"A", 10)
        self.sample(T0 + 200, counters(t0=1500, asleep=6000))
        s = self.l.slot[(T0 // H) % HOURS]
        self.assertEqual((s.awake_ms[0], s.asleep_ms), (1500, 6000))

    def test_a_charge_that_starts_the_hour_leaves_the_slot_ready_for_the_sample(self):
        self.assertEqual(self.charge(T0 + 100, b"A", 10), 1)
        self.assertEqual(self.sample(T0 + 110, counters(t0=5)), 0)                         # the hour was already started (and the caller already saved)
        self.assertEqual(self.l.slot[(T0 // H) % HOURS].pct, 50)

    def test_the_13th_app_takes_the_place_of_the_one_that_drew_least_and_its_charge_stays_in_the_system(self):
        for k in range(12):
            self.charge(T0 + 100, b"app%02d" % k, 100 + k)
        self.charge(T0 + 100, b"newcomer", 500)
        ids = [b"app%02d" % k for k in range(12)] + [b"newcomer"]
        total, apps, sysp = self.shares(T0 + 200, ids)
        self.assertEqual(total, sum(100 + k for k in range(12)) * MC + 500 * MC)           # nothing was lost
        self.assertEqual(apps[0][0], 0)                                                    # app00 drew least: folded
        self.assertGreater(apps[12][0], 0)
        self.assertEqual(sum(p for p, _ in apps) + sysp[0], 100)

    def test_the_average_current_starts_at_the_first_reading_and_follows_the_later_ones(self):
        self.assertEqual(self.L.ew_plog_ema_get16(ctypes.byref(self.l), 0), 0)             # never measured: no estimate
        self.L.ew_plog_ema_note(ctypes.byref(self.l), 0, 60, 1000)
        self.assertEqual(self.L.ew_plog_ema_get16(ctypes.byref(self.l), 0), 60 * 16)
        self.L.ew_plog_ema_note(ctypes.byref(self.l), 0, 100, 600000)                      # one time constant of 100 mA: halfway
        self.assertEqual(self.L.ew_plog_ema_get16(ctypes.byref(self.l), 0), 80 * 16)
        self.assertEqual(self.L.ew_plog_ema_get16(ctypes.byref(self.l), 1), 0)              # the locked class is its own
        self.L.ew_plog_ema_note(ctypes.byref(self.l), 1, 0, 1000)                           # a 0 mA reading is a measurement
        self.assertEqual(self.L.ew_plog_ema_get16(ctypes.byref(self.l), 1), 0)

    def test_the_charge_and_the_averages_survive_a_reboot_and_damage_is_refused(self):
        for k in range(3):
            self.sample(T0 + k * H + 100, counters(t0=1000 * (k + 1)), pct=70 - k)
            self.charge(T0 + k * H + 150, b"A", 36000 * (k + 1), est=k == 2)
            self.charge(T0 + k * H + 160, b"", 3600)
        self.L.ew_plog_ema_note(ctypes.byref(self.l), 0, 70, 1000)
        self.L.ew_plog_ema_note(ctypes.byref(self.l), 1, 3, 1000)
        hist = ctypes.create_string_buffer(1024)
        owners = ctypes.create_string_buffer(1024)
        nh = self.L.ew_plog_save(ctypes.byref(self.l), hist, 1024)
        no = self.L.ew_plog_owners_save(ctypes.byref(self.l), owners, 1024)
        self.assertTrue(0 < no <= 1000)
        before = self.shares(T0 + 3 * H, [b"A"])
        self.assertEqual(before[1:], ([(95, False)], (5, False)))        # (36000 + 72000 + 108000) vs 3 x 3600; the last hour is estimated but not most of the whole charge
        back = Ledger()
        self.assertEqual(self.L.ew_plog_load(ctypes.byref(back), hist.raw[:nh], nh), 0)
        self.assertEqual(self.L.ew_plog_owners_load(ctypes.byref(back), owners.raw[:no], no), 0)
        self.l = back
        after = self.shares(T0 + 3 * H, [b"A"])
        self.assertEqual(after[1:], before[1:])
        self.assertLess(abs(after[0] - before[0]), 6 * 65536 + 1)                           # the saved charge is a multiple of the quantum
        self.assertEqual((back.ema16[0], back.ema16[1]), (70 * 16, 3 * 16))
        for bad in (owners.raw[:no - 1], owners.raw[:no - 3] + b"\x00\x00\x00", b"\x09" + owners.raw[1:no], b""):
            hurt = Ledger()
            self.assertEqual(self.L.ew_plog_load(ctypes.byref(hurt), hist.raw[:nh], nh), 0)
            self.assertEqual(self.L.ew_plog_owners_load(ctypes.byref(hurt), bad, len(bad)), -1)
            self.assertEqual(sum(sum(o.uc) for o in hurt.app) + sum(hurt.sys.uc), 0)        # the charge starts empty ...
            self.assertEqual([s.pct for s in hurt.slot if s.hour], [70, 69, 68])             # ... and the hours are as they were
        self.assertEqual(self.L.ew_plog_owners_save(ctypes.byref(self.l), owners, 100), 0)

    def test_a_full_ledger_still_fits_the_record(self):
        for k in range(12):
            for hh in range(24):
                self.charge(T0 + hh * H + 10, (b"a-long-app-id-of-27-chars-%02d" % k)[:27], 100)
        buf = ctypes.create_string_buffer(1024)
        n = self.L.ew_plog_owners_save(ctypes.byref(self.l), buf, 1024)
        self.assertTrue(0 < n <= 1000, n)

    def test_the_saved_charge_is_close_to_the_charge(self):
        self.charge(T0 + 100, b"A", 3600 * 30)                  # an hour at 30 mA
        before = self.shares(T0 + 200, [b"A"])[0]
        buf = ctypes.create_string_buffer(1024)
        n = self.L.ew_plog_owners_save(ctypes.byref(self.l), buf, 1024)
        back = Ledger()
        for k in range(HOURS):
            back.slot[k] = self.l.slot[k]
        self.L.ew_plog_owners_load(ctypes.byref(back), buf.raw[:n], n)
        k = (T0 // H) % HOURS
        self.assertLessEqual(abs(back.app[0].uc[k] - self.l.app[0].uc[k]), 65536)


if __name__ == "__main__":
    unittest.main()
