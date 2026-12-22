"""Debug Mode 的額度與 flash 節流（firmware/ew_system/ew_debugmode.c，可攜純函式，編成 .so 用 ctypes 驅動）：
規格 kb 規格/EdgeWeave-裝置除錯模式-階段驗收「耗電」一節——接電源暫停不倒數、用電池才扣（預設 30、最長 240），
扣到 0 或用電池時電量低於 20% 自動關，flash 每小時最多抹 12 個 sector 且跨重開機計算。"""
import ctypes
import unittest

from tests.support import build

BY_CAP, FROM_CAP = 32, 16


class State(ctypes.Structure):
    _fields_ = [("enabled", ctypes.c_int), ("left_s", ctypes.c_int32),
                ("by", ctypes.c_char * BY_CAP), ("from", ctypes.c_char * FROM_CAP),
                ("opened_at_s", ctypes.c_uint32), ("have_opener", ctypes.c_int),
                ("last_on_power", ctypes.c_int), ("hour_bucket", ctypes.c_uint32),
                ("sectors_this_hour", ctypes.c_uint32), ("dirty", ctypes.c_int), ("usb", ctypes.c_int)]


def lib():
    L = ctypes.CDLL(str(build("build/libew_debugmode.so")))
    L.ew_db_init.argtypes = [ctypes.POINTER(State), ctypes.POINTER(State)]
    L.ew_db_enable.argtypes = [ctypes.POINTER(State), ctypes.c_int32, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint32]
    L.ew_db_enable.restype = ctypes.c_uint32
    L.ew_db_disable.argtypes = [ctypes.POINTER(State), ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint32]
    L.ew_db_disable.restype = ctypes.c_int
    L.ew_db_tick.argtypes = [ctypes.POINTER(State), ctypes.c_uint32, ctypes.c_int, ctypes.c_int]
    L.ew_db_tick.restype = ctypes.c_int
    L.ew_db_left_minutes.argtypes = [ctypes.POINTER(State)]
    L.ew_db_left_minutes.restype = ctypes.c_uint32
    L.ew_db_flash_allow.argtypes = [ctypes.POINTER(State), ctypes.c_uint32]
    L.ew_db_flash_allow.restype = ctypes.c_int
    L.ew_db_flash_take.argtypes = [ctypes.POINTER(State), ctypes.c_uint32]
    L.ew_db_flash_take.restype = ctypes.c_int
    return L


L = None


def setUpModule():
    global L
    L = lib()


def fresh():
    st = State()
    L.ew_db_init(ctypes.byref(st), None)
    return st


class EnableTests(unittest.TestCase):
    def test_default_and_clamped_minutes(self):
        st = fresh()
        self.assertEqual(L.ew_db_enable(ctypes.byref(st), 0, b"tester", b"cli", 1000), 30)
        self.assertEqual(L.ew_db_enable(ctypes.byref(st), -5, b"x", b"cli", 1000), 30)
        self.assertEqual(L.ew_db_enable(ctypes.byref(st), 9999, b"x", b"workbench", 1000), 240)
        self.assertEqual(L.ew_db_enable(ctypes.byref(st), 45, b"x", b"device", 1000), 45)

    def test_opener_is_recorded_and_survives_reenable(self):
        st = fresh()
        L.ew_db_enable(ctypes.byref(st), 30, b"1.2.3.4", b"workbench", 777)
        self.assertEqual(st.by.decode(), "1.2.3.4")
        self.assertEqual(getattr(st, "from").decode(), "workbench")
        self.assertEqual(st.opened_at_s, 777)
        self.assertTrue(st.have_opener)
        self.assertTrue(st.dirty)

    def test_long_names_are_truncated(self):
        st = fresh()
        L.ew_db_enable(ctypes.byref(st), 30, b"a" * 100, b"b" * 100, 0)
        self.assertEqual(len(st.by.decode()), BY_CAP - 1)
        self.assertEqual(len(getattr(st, "from").decode()), FROM_CAP - 1)


class TickTests(unittest.TestCase):
    def test_battery_counts_down_and_expires(self):
        st = fresh()
        L.ew_db_enable(ctypes.byref(st), 10, b"u", b"cli", 0)
        self.assertEqual(L.ew_db_tick(ctypes.byref(st), 240, 0, 80), 0)
        self.assertEqual(L.ew_db_left_minutes(ctypes.byref(st)), 6)
        self.assertEqual(L.ew_db_tick(ctypes.byref(st), 360, 0, 80), 2)      # EW_DB_EXPIRED_BUDGET
        self.assertFalse(st.enabled)
        self.assertEqual(L.ew_db_tick(ctypes.byref(st), 10, 0, 80), 1)       # EW_DB_NONE

    def test_on_power_pauses_and_resumes_from_same_number(self):
        st = fresh()
        L.ew_db_enable(ctypes.byref(st), 30, b"u", b"cli", 0)
        L.ew_db_tick(ctypes.byref(st), 600, 0, 90)                          # 用掉 10 分剩 20
        st.dirty = 0
        self.assertEqual(L.ew_db_tick(ctypes.byref(st), 900, 1, 90), 0)     # 接電源 15 分鐘不扣
        self.assertEqual(L.ew_db_left_minutes(ctypes.byref(st)), 20)
        self.assertTrue(st.dirty)                                          # 電源切換標了要存
        L.ew_db_tick(ctypes.byref(st), 60, 0, 90)                           # 拔掉：從 20 接著扣
        self.assertEqual(L.ew_db_left_minutes(ctypes.byref(st)), 19)

    def test_low_battery_on_battery_closes_but_not_on_power(self):
        st = fresh()
        L.ew_db_enable(ctypes.byref(st), 30, b"u", b"cli", 0)
        self.assertEqual(L.ew_db_tick(ctypes.byref(st), 60, 1, 10), 0)      # 接電源時低電量不關
        self.assertTrue(st.enabled)
        self.assertEqual(L.ew_db_tick(ctypes.byref(st), 60, 0, 19), 3)      # EW_DB_EXPIRED_LOW_BATTERY
        self.assertFalse(st.enabled)

    def test_unknown_battery_never_closes_for_battery(self):
        st = fresh()
        L.ew_db_enable(ctypes.byref(st), 30, b"u", b"cli", 0)
        self.assertEqual(L.ew_db_tick(ctypes.byref(st), 60, 0, -1), 0)
        self.assertTrue(st.enabled)

    def test_reloaded_state_continues_the_same_budget(self):
        st = fresh()
        L.ew_db_enable(ctypes.byref(st), 30, b"u", b"cli", 100)
        L.ew_db_tick(ctypes.byref(st), 300, 0, 90)
        again = State()
        L.ew_db_init(ctypes.byref(again), ctypes.byref(st))                 # 模擬重開機後從 NVS 載回
        self.assertEqual(L.ew_db_left_minutes(ctypes.byref(again)), 25)
        self.assertFalse(again.dirty)


class DisableTests(unittest.TestCase):
    def test_disable_keeps_who_opened(self):
        st = fresh()
        L.ew_db_enable(ctypes.byref(st), 30, b"opener", b"workbench", 42)
        self.assertEqual(L.ew_db_disable(ctypes.byref(st), b"closer", b"cli", 99), 1)
        self.assertFalse(st.enabled)
        self.assertEqual(st.by.decode(), "opener")
        self.assertEqual(L.ew_db_disable(ctypes.byref(st), b"c", b"cli", 100), 1)   # 已關著也 ok


class UsbTests(unittest.TestCase):
    """USB control (the owner's words 2026-12-22: the computer on the cable may drive the device while Debug Mode is on): only the person who holds the device opens it."""

    def test_only_the_device_itself_opens_usb_control(self):
        for who, usb in ((b"device", 1), (b"cli", 0), (b"workbench", 0), (b"", 0), (b"device2", 0)):
            st = fresh()
            L.ew_db_enable(ctypes.byref(st), 30, b"u", who, 0)
            self.assertEqual((st.enabled, st.usb), (1, usb), who)

    def test_a_later_enable_from_the_hub_neither_opens_nor_closes_it(self):
        st = fresh()
        L.ew_db_enable(ctypes.byref(st), 30, b"u", b"device", 0)
        L.ew_db_enable(ctypes.byref(st), 30, b"u", b"cli", 5)
        self.assertEqual(st.usb, 1)

    def test_every_way_of_ending_debug_mode_ends_it(self):
        def opened():
            st = fresh()
            L.ew_db_enable(ctypes.byref(st), 10, b"u", b"device", 0)
            return st
        st = opened()
        L.ew_db_disable(ctypes.byref(st), b"u", b"cli", 1)
        self.assertEqual(st.usb, 0)
        L.ew_db_enable(ctypes.byref(st), 10, b"u", b"cli", 2)                 # opened again from the Hub: log only
        self.assertEqual(st.usb, 0)
        st = opened()
        L.ew_db_tick(ctypes.byref(st), 601, 0, 80)
        self.assertEqual((st.enabled, st.usb), (0, 0))
        st = opened()
        L.ew_db_tick(ctypes.byref(st), 1, 0, 5)
        self.assertEqual((st.enabled, st.usb), (0, 0))

    def test_it_survives_a_restart_and_never_without_debug_mode(self):
        st = fresh()
        L.ew_db_enable(ctypes.byref(st), 10, b"u", b"device", 0)
        again = State()
        L.ew_db_init(ctypes.byref(again), ctypes.byref(st))
        self.assertEqual(again.usb, 1)
        st.enabled = 0                                                        # a stored state that contradicts itself: closed wins
        L.ew_db_init(ctypes.byref(again), ctypes.byref(st))
        self.assertEqual(again.usb, 0)


class FlashBudgetTests(unittest.TestCase):
    def test_twelve_sectors_per_hour_then_next_hour(self):
        st = fresh()
        now = 3600 * 10 + 5
        for _ in range(12):
            self.assertEqual(L.ew_db_flash_take(ctypes.byref(st), now), 1)
        self.assertEqual(L.ew_db_flash_allow(ctypes.byref(st), now), 0)
        self.assertEqual(L.ew_db_flash_take(ctypes.byref(st), now), 0)
        self.assertEqual(L.ew_db_flash_allow(ctypes.byref(st), now + 3600), 1)

    def test_bucket_survives_a_reboot_through_the_persisted_state(self):
        st = fresh()
        now = 3600 * 3 + 1
        for _ in range(12):
            L.ew_db_flash_take(ctypes.byref(st), now)
        again = State()
        L.ew_db_init(ctypes.byref(again), ctypes.byref(st))                 # 當機重開機載回同一份
        self.assertEqual(L.ew_db_flash_allow(ctypes.byref(again), now + 600), 0)
        self.assertEqual(L.ew_db_flash_allow(ctypes.byref(again), now + 3600), 1)


class PowerPolicyTests(unittest.TestCase):
    def test_debug_active_holds_stay_like_keep_awake(self):
        from tests.support_shell import PowerInput, PowerDecision
        P = ctypes.CDLL(str(build("build/libew_power.so")))
        P.ew_power_next.argtypes = [ctypes.POINTER(PowerInput)]
        P.ew_power_next.restype = PowerDecision
        base = dict(profile=None, idle_ms=10 ** 9, since_wake_ms=0, standby_min=1, on_usb=0,
                    ota_active=0, keep_awake=0, debug_active=0, in_standby=0, wake=0, lock_ready=0,
                    hub_settled=0, screen_busy=0, sync_window=0, lock_redrawn=0, sync_mode=1,
                    battery_pct=90, clock_paused=0, ms_to_minute=60000, standby_ms=0)
        # profile=None 會讓 ew_power_next 解引用 NULL；用一張零 profile（standby 預設由它給）。
        prof = ctypes.create_string_buffer(4096)
        base["profile"] = ctypes.addressof(prof)
        off = P.ew_power_next(ctypes.byref(PowerInput(**base)))
        base["debug_active"] = 1
        on = P.ew_power_next(ctypes.byref(PowerInput(**base)))
        self.assertNotEqual(off.action, on.action)


if __name__ == "__main__":
    unittest.main()
