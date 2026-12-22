"""系統層的機制只讀 shell（firmware/ew_system/ew_shell.h）的資料，不認識任何一塊板子。

這裡用一台假裝置（四顆鍵、不同的滑桿、不同的電源數字、沒有救援組合鍵）驅動 ew_system 的純函式
（按鍵路由 keyroute.c、滑桿手勢 ew_swipe.c、電源政策 power_policy.c），結果要跟著這份資料走：
有任何一塊板子的數字還留在機制裡，這裡的預期就會對不上。（機制被寫死的地方，已出貨裝置的測試看不出來：它的資料剛好等於寫死的數字。）
接進系統層的部分（鎖定畫面的時鐘區塊、救援鍵、軟鍵標籤）用原始碼釘住：只能從 shell 讀。
"""
import ctypes
import re
import unittest

from tests.support import ROOT, build
from tests.support_shell import Keys, PowerDecision, PowerInput, PowerProfile, Slider, Swipe

SYS = ROOT / "firmware" / "ew_system"

# 事件碼、語意、路由結果（ew_system.h／ew_shell.h）
DOWN, UP, CLICK, LONG = 1, 2, 3, 4
NONE, HOME, PREV, NEXT, VOL_UP, VOL_DOWN, ASSISTANT = -1, 0, 1, 2, 3, 4, 5
KACT_NONE, KACT_HOME, KACT_NOTIFY, KACT_ASSISTANT, KACT_APP, KACT_SOFTKEY = range(6)


class Keymap(ctypes.Structure):
    _fields_ = [("role", ctypes.c_int8 * 8)]


class Keyroute(ctypes.Structure):
    _fields_ = [("keys", ctypes.POINTER(Keys)), ("map", Keymap), ("held", ctypes.c_uint8 * 8), ("soft", ctypes.c_uint)]


class Kact(ctypes.Structure):
    _fields_ = [("act", ctypes.c_int), ("role", ctypes.c_int), ("code", ctypes.c_int), ("pkey", ctypes.c_int)]


def toy_keys(**kw):
    """四顆鍵的裝置：0＝首頁（系統的）、1＝上一頁、2＝下一頁、3＝助理（系統的）；軟鍵 2、3 是鍵 1、2；沒有救援組合鍵。"""
    k = Keys()
    k.nkeys = 4
    for i, r in enumerate((HOME, PREV, NEXT, ASSISTANT)):
        k.role_default[i] = r
    for i, r in enumerate((HOME, VOL_DOWN, VOL_UP, ASSISTANT)):
        k.role_vol_own[i] = r
    k.home_pkey, k.assistant_pkey = 0, 3
    k.soft_pkey[0], k.soft_pkey[1] = 1, 2
    k.soft_x[0], k.soft_x[1] = 100, 300
    k.rescue_pkey = -1
    for name, v in kw.items():
        setattr(k, name, v)
    return k


class KeyRoutingFollowsTheShell(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.L = ctypes.CDLL(str(build("build/libew_keyroute.so")))
        cls.L.ew_keymap_default.argtypes = [ctypes.POINTER(Keys), ctypes.POINTER(Keymap)]
        cls.L.ew_keymap_vol_own.argtypes = [ctypes.POINTER(Keys), ctypes.POINTER(Keymap)]
        cls.L.ew_keyroute_init.argtypes = [ctypes.POINTER(Keyroute), ctypes.POINTER(Keys), ctypes.POINTER(Keymap)]
        cls.L.ew_keyroute_set_map.argtypes = [ctypes.POINTER(Keyroute), ctypes.POINTER(Keymap)]
        cls.L.ew_keyroute_set_soft.argtypes = [ctypes.POINTER(Keyroute), ctypes.c_uint]
        cls.L.ew_keyroute_key.argtypes = [ctypes.POINTER(Keyroute), ctypes.c_int, ctypes.c_int, ctypes.POINTER(Kact), ctypes.c_int]
        cls.L.ew_keyroute_key.restype = ctypes.c_int

    def route(self, keys=None):
        keys = keys if keys is not None else toy_keys()
        self._keys = keys                                                              # keyroute 持有它的指標：要活到測試結束
        km = Keymap()
        self.L.ew_keymap_default(ctypes.byref(keys), ctypes.byref(km))
        kr = Keyroute()
        self.L.ew_keyroute_init(ctypes.byref(kr), ctypes.byref(keys), ctypes.byref(km))
        return keys, km, kr

    def key(self, kr, pkey, code):
        out = (Kact * 4)()
        n = self.L.ew_keyroute_key(ctypes.byref(kr), pkey, code, out, 4)
        return [(out[i].act, out[i].role, out[i].code, out[i].pkey) for i in range(n)]

    def test_the_default_table_is_the_shells_and_keys_beyond_nkeys_have_no_role(self):
        _, km, _ = self.route()
        self.assertEqual(list(km.role), [HOME, PREV, NEXT, ASSISTANT, NONE, NONE, NONE, NONE])

    def test_the_volume_table_is_the_shells(self):
        keys = toy_keys()
        km = Keymap()
        self.L.ew_keymap_vol_own(ctypes.byref(keys), ctypes.byref(km))
        self.assertEqual(list(km.role)[:4], [HOME, VOL_DOWN, VOL_UP, ASSISTANT])

    def test_the_home_key_is_the_one_the_shell_names(self):
        _, _, kr = self.route()
        self.assertEqual(self.key(kr, 0, CLICK), [(KACT_HOME, HOME, CLICK, 0)])
        self.assertEqual(self.key(kr, 0, LONG), [(KACT_NOTIFY, HOME, LONG, 0)])
        self.assertEqual(self.key(kr, 0, DOWN), [])                                   # the system sees down and up of it; the app never does
        self.assertEqual(self.key(kr, 1, CLICK), [(KACT_APP, PREV, CLICK, 1)])        # any other key goes to the app by its role

    def test_a_shell_without_a_home_key_has_no_system_key(self):
        _, _, kr = self.route(toy_keys(home_pkey=-1, assistant_pkey=-1))
        self.assertEqual(self.key(kr, 0, CLICK), [])                                                # HOME is never an app role: nothing is sent to the app, nothing is taken by the system
        self.assertEqual(self.key(kr, 3, CLICK), [(KACT_ASSISTANT, ASSISTANT, CLICK, 3)])           # the table still says assistant; it is just not pinned

    def test_the_assistant_key_is_the_system_s_and_the_app_does_not_see_it(self):
        _, _, kr = self.route()
        self.assertEqual(self.key(kr, 3, CLICK), [(KACT_ASSISTANT, ASSISTANT, CLICK, 3)])
        for code in (DOWN, UP, LONG):              # every event of the key is an action: what it does depends on the app in front (ew_system.c, overlay.c), the route only says it is the system's
            self.assertEqual(self.key(kr, 3, code), [(KACT_ASSISTANT, ASSISTANT, code, 3)])

    def test_a_table_cannot_take_the_system_keys_away(self):
        keys, _, kr = self.route()
        bad = Keymap()
        for i in range(8):
            bad.role[i] = NEXT
        self.L.ew_keyroute_set_map(ctypes.byref(kr), ctypes.byref(bad))
        self.assertEqual(list(kr.map.role)[:4], [HOME, NEXT, NEXT, ASSISTANT])        # pinned again
        self.assertEqual(self.key(kr, 0, CLICK), [(KACT_HOME, HOME, CLICK, 0)])

    def test_keys_the_shell_does_not_have_are_ignored(self):
        _, _, kr = self.route()
        for pkey in (4, 5, 7, -1, 8):
            self.assertEqual(self.key(kr, pkey, CLICK), [], pkey)

    def test_a_soft_key_is_the_shells_key_and_only_while_the_app_has_it(self):
        _, _, kr = self.route()
        self.L.ew_keyroute_set_soft(ctypes.byref(kr), 1 << 2)                          # the app labelled the shell's soft key 3 (key 2)
        self.assertEqual(self.key(kr, 2, CLICK), [(KACT_SOFTKEY, NEXT, CLICK, 2)])
        self.assertEqual(self.key(kr, 2, DOWN), [])                                    # down and up are eaten
        self.assertEqual(self.key(kr, 1, CLICK), [(KACT_APP, PREV, CLICK, 1)])        # the other one is still the global page key
        self.L.ew_keyroute_set_soft(ctypes.byref(kr), 0)
        self.assertEqual(self.key(kr, 2, CLICK), [(KACT_APP, NEXT, CLICK, 2)])


class SlideGestureFollowsTheShell(unittest.TestCase):
    """滑桿的位置與門檻是資料：換一組數字，手勢跟著走。"""

    @classmethod
    def setUpClass(cls):
        L = cls.L = ctypes.CDLL(str(build("build/libew_swipe.so")))
        cls.Swipe = Swipe
        L.ew_swipe_init.argtypes = [ctypes.POINTER(Swipe)]
        L.ew_swipe_feed.argtypes = [ctypes.POINTER(Slider), ctypes.POINTER(Swipe), ctypes.c_int, ctypes.c_int, ctypes.c_int]
        L.ew_swipe_feed.restype = ctypes.c_int

    def run_events(self, g, events):
        s = self.Swipe()
        self.L.ew_swipe_init(ctypes.byref(s))
        return [self.L.ew_swipe_feed(ctypes.byref(g), ctypes.byref(s), k, x, y) for k, x, y in events]

    def test_the_track_the_thresholds_and_the_margin_are_the_slider_s(self):
        g = Slider(x=10, y=200, w=300, h=40, margin=8, start_pct=50, reach_pct=90, min_travel_px=60)
        DOWN_, MOVE_, UP_ = 2, 3, 4
        # 滑塊在 (30, 220)，拖到 90 % ＝ x 280：到了就解鎖
        self.assertEqual(self.run_events(g, [(DOWN_, 30, 220), (MOVE_, 150, 220), (MOVE_, 281, 220)]), [0, 0, 1])
        # 起點在軌道的右半（50 % 之後）：整段不算
        self.assertEqual(self.run_events(g, [(DOWN_, 200, 220), (MOVE_, 281, 220), (UP_, 281, 220)]), [0, 0, 0])
        # 垂直的放寬是 8，不是別台裝置的數字
        self.assertEqual(self.run_events(g, [(DOWN_, 30, 200 - 9), (MOVE_, 281, 200 - 9)]), [0, 0])
        self.assertEqual(self.run_events(g, [(DOWN_, 30, 200 - 8), (MOVE_, 281, 200 - 8)]), [0, 1])
        # 只拖到 80 %：這台裝置的門檻是 90 %
        self.assertEqual(self.run_events(g, [(DOWN_, 30, 220), (MOVE_, 250, 220), (UP_, 250, 220)]), [0, 0, 0])


class PowerPolicyFollowsTheProfile(unittest.TestCase):
    """電源政策的每個數字都來自 profile：這份 profile 的每一項都和已出貨裝置的不同，政策的決定要跟著它走。"""

    P = None

    @classmethod
    def setUpClass(cls):
        L = cls.L = ctypes.CDLL(str(build("build/libew_power.so")))
        cls.PowerInput = PowerInput
        PP = ctypes.POINTER(PowerProfile)
        L.ew_power_next.restype = PowerDecision
        L.ew_power_next.argtypes = [ctypes.POINTER(PowerInput)]
        L.ew_power_ms_to_minute.restype = ctypes.c_uint32
        L.ew_power_ms_to_minute.argtypes = [PP, ctypes.c_int64]
        L.ew_power_sync_period_ms.restype = ctypes.c_uint32
        L.ew_power_sync_period_ms.argtypes = [PP, ctypes.c_int]
        L.ew_power_sync_due.restype = ctypes.c_int
        L.ew_power_sync_due.argtypes = [PP, ctypes.c_int, ctypes.c_uint32]
        L.ew_power_deep_due.restype = ctypes.c_int
        L.ew_power_deep_due.argtypes = [PP, ctypes.c_int, ctypes.c_int, ctypes.c_uint32]
        L.ew_power_ota_allowed.restype = ctypes.c_int
        L.ew_power_ota_allowed.argtypes = [PP, ctypes.c_int, ctypes.c_int]
        L.ew_power_cpu_mhz.restype = ctypes.c_int
        L.ew_power_cpu_mhz.argtypes = [PP, ctypes.c_int, ctypes.c_int]
        L.ew_power_ms_to_sync.restype = ctypes.c_uint32
        L.ew_power_ms_to_sync.argtypes = [PP, ctypes.c_int, ctypes.c_uint32]
        L.ew_power_elapsed_ms.restype = ctypes.c_uint32
        L.ew_power_elapsed_ms.argtypes = [ctypes.c_uint32, ctypes.c_uint32]
        L.ew_power_persist_due.restype = ctypes.c_int
        L.ew_power_persist_due.argtypes = [PP, ctypes.c_int, ctypes.c_int, ctypes.c_uint32, ctypes.c_int]
        L.ew_power_low_battery.restype = ctypes.c_int
        L.ew_power_low_battery.argtypes = [PP, ctypes.c_uint32, ctypes.c_int, ctypes.c_int]
        cls.P = PowerProfile(standby_min_default=1, standby_min_max=5, sync_period_ms=(ctypes.c_uint32 * 3)(0, 300000, 1200000), sync_slack_ms=1000,
                             tick_margin_ms=7, sync_cap_ms=5000, touch_idle_ms=1000, boot_lock_ms=2000, deep_batt_pct=40, deep_idle_ms=7200000,
                             ota_min_batt_pct=60, batt_shutdown_mv=3500, batt_valid_min_mv=3000, batt_charging_ma=10, batt_notice_ms=111, batt_check_ms=222,
                             cpu_mhz_full=160, cpu_mhz_idle_default=80, persist_idle_ms=2500)

    def decide(self, **kw):
        base = dict(profile=ctypes.addressof(self.P), idle_ms=0, since_wake_ms=0xFFFFFFFF, standby_min=0, on_usb=0, ota_active=0, keep_awake=0, in_standby=0, wake=0,
                    lock_ready=1, hub_settled=0, screen_busy=0, sync_window=0, lock_redrawn=0, sync_mode=1, battery_pct=90, clock_paused=0, ms_to_minute=0xFFFFFFFF, standby_ms=0)
        base.update(kw)
        d = self.L.ew_power_next(ctypes.byref(self.PowerInput(**base)))
        return d.action, d.timer_ms

    IDLE, LIGHT, LOST = 0, 1, 2           # EW_PERSIST_*

    def due(self, pending, when, idle, locked, profile=None):
        return self.L.ew_power_persist_due(ctypes.byref(profile or self.P), pending, when, idle, locked)

    def test_the_picture_is_written_when_the_user_paused_as_long_as_this_profile_says(self):
        d = lambda idle: self.due(1, self.IDLE, idle, 0)
        self.assertEqual([d(2499), d(2500), d(60000)], [0, 1, 1])                        # 2500 ms is this profile's number, not a constant of the policy
        zero = PowerProfile.from_buffer_copy(self.P)
        zero.persist_idle_ms = 0
        self.assertEqual(self.due(1, self.IDLE, 0, 0, zero), 1)                           # a profile that does not wait

    def test_nothing_pending_means_nothing_to_write_at_any_moment(self):
        for when in (self.IDLE, self.LIGHT, self.LOST):
            for locked in (0, 1):
                self.assertEqual(self.due(0, when, 10 ** 6, locked), 0, (when, locked))

    def test_a_locked_device_does_not_write_on_the_minute_tick_nor_when_it_is_idle(self):
        """The lock screen is redrawn every minute: 1440 flash writes a day for a picture nobody misses. The marker covers a power loss."""
        self.assertEqual(self.due(1, self.LIGHT, 0, 1), 0)                                # the light sleep of a minute tick
        self.assertEqual(self.due(1, self.IDLE, 10 ** 6, 1), 0)                           # however long the lock has been idle
        self.assertEqual(self.due(1, self.IDLE, 10 ** 6, 0), 1)                           # unlocked and paused: written (what piled up while locked goes now)
        self.assertEqual(self.due(1, self.LIGHT, 0, 0), 1)                                # an unlocked light sleep writes first

    def test_before_the_ram_is_lost_the_picture_is_always_written_locked_or_not(self):
        for locked in (0, 1):
            self.assertEqual(self.due(1, self.LOST, 0, locked), 1)

    STAY, ENTER_STANDBY, LIGHT_SLEEP, DEEP_SLEEP, END_SYNC, PAUSE_CLOCK, RESUME_CLOCK, MODEM_SLEEP = range(8)
    MIN = 60000

    def test_standby_default_and_clamp(self):
        self.assertEqual(self.decide(idle_ms=self.MIN - 1)[0], self.STAY)
        self.assertEqual(self.decide(idle_ms=self.MIN)[0], self.ENTER_STANDBY)                  # 這台的預設是 1 分鐘
        self.assertEqual(self.decide(idle_ms=4 * self.MIN, standby_min=3)[0], self.ENTER_STANDBY)
        self.assertEqual(self.decide(idle_ms=5 * self.MIN, standby_min=1000)[0], self.ENTER_STANDBY)   # 夾在 5 分鐘（這台的上限）
        self.assertEqual(self.decide(idle_ms=5 * self.MIN - 1, standby_min=1000)[0], self.STAY)

    def test_deep_sleep_thresholds_and_sleep_timer(self):
        w = dict(in_standby=1, since_wake_ms=800, idle_ms=99 * 3600000)
        self.assertEqual(self.decide(battery_pct=40, **w)[0], self.LIGHT_SLEEP)                  # 這台的門檻是 40 %：40 還不算低
        self.assertEqual(self.decide(battery_pct=39, **w)[0], self.PAUSE_CLOCK)
        self.assertEqual(self.decide(battery_pct=39, clock_paused=1, **w)[0], self.DEEP_SLEEP)
        self.assertEqual(self.decide(standby_ms=2 * 3600000 - 1, **w)[0], self.LIGHT_SLEEP)      # 鎖定滿 2 小時（這台的 deep_idle_ms）
        self.assertEqual(self.decide(standby_ms=2 * 3600000, **w)[0], self.PAUSE_CLOCK)
        self.assertEqual(self.decide(in_standby=1, standby_ms=0), (self.LIGHT_SLEEP, 300000))   # 沒有時鐘：睡一個同步週期（這台每 5 分鐘）
        self.assertEqual(self.decide(in_standby=1, sync_mode=2, standby_ms=0), (self.LIGHT_SLEEP, 1200000))
        self.assertEqual(self.decide(in_standby=1, standby_ms=2 * 3600000 - 1500, sync_mode=2), (self.LIGHT_SLEEP, 1500))   # 最後一覺睡到 deep_idle_ms
        self.assertEqual(self.decide(in_standby=1, sync_mode=0)[0], self.MODEM_SLEEP)

    def test_an_image_on_trial_never_goes_into_deep_sleep(self):
        """Waking is a restart, and a restart sends an image that nobody has marked valid back. It lives from one sync window to the next instead, with the clock paused; no other input decides otherwise."""
        w = dict(in_standby=1, since_wake_ms=800, idle_ms=99 * 3600000, ms_to_minute=41000, since_sync_ms=100000)
        for low in (dict(battery_pct=39), dict(battery_pct=0), dict(standby_ms=2 * 3600000), dict(standby_ms=0xFFFFFFFF)):
            self.assertEqual(self.decide(trial=1, **low, **w)[0], self.PAUSE_CLOCK)
            self.assertEqual(self.decide(trial=1, clock_paused=1, **low, **w), (self.LIGHT_SLEEP, 200000))      # to the next window (5 minutes), not to the minute
            self.assertEqual(self.decide(trial=0, clock_paused=1, **low, **w)[0], self.DEEP_SLEEP)              # and when it is valid, at the next look
            for sync_mode in range(3):
                for wake in range(3):
                    for window in (0, 1):
                        for redrawn in (0, 1):
                            for paused in (0, 1):
                                a = self.decide(trial=1, **low, **dict(w, sync_mode=sync_mode, wake=wake, sync_window=window, lock_redrawn=redrawn, clock_paused=paused))
                                self.assertNotEqual(a[0], self.DEEP_SLEEP)

    def test_the_window_of_an_image_on_trial_is_not_cut_short(self):
        """With a deep sleep due the window did not wait for the Hub: that wait is what the image is awake for."""
        w = dict(in_standby=1, idle_ms=99 * 3600000, sync_window=1, wake=0, battery_pct=20, clock_paused=1)
        self.assertEqual(self.decide(trial=1, since_wake_ms=4999, **w)[0], self.STAY)
        self.assertEqual(self.decide(trial=1, since_wake_ms=5000, **w)[0], self.END_SYNC)
        self.assertEqual(self.decide(trial=1, since_wake_ms=5000, lock_redrawn=1, since_sync_ms=5000, **w), (self.LIGHT_SLEEP, 295000))

    def test_the_sleeps_of_a_trial_do_not_end_at_the_time_of_a_deep_sleep_that_is_not_coming(self):
        w = dict(in_standby=1, sync_mode=2, trial=1, since_wake_ms=800, idle_ms=99 * 3600000)
        self.assertEqual(self.decide(standby_ms=2 * 3600000 - 1500, **w), (self.LIGHT_SLEEP, 1200000))
        self.assertEqual(self.decide(standby_ms=3 * 3600000, clock_paused=1, **w), (self.LIGHT_SLEEP, 1200000))

    def test_the_battery_wins_over_a_trial(self):
        """The shutdown that protects the cell is asked with the voltage alone: there is nothing about a trial in it."""
        self.assertEqual(self.L.ew_power_low_battery(ctypes.byref(self.P), 3499, 1, 0), 1)

    def test_sync_cap_touch_idle_and_boot_lock(self):
        w = dict(in_standby=1, sync_window=1, wake=0, idle_ms=99 * self.MIN)
        self.assertEqual(self.decide(since_wake_ms=4999, **w)[0], self.STAY)
        self.assertEqual(self.decide(since_wake_ms=5000, **w)[0], self.END_SYNC)
        u = dict(in_standby=1, wake=1)
        self.assertEqual(self.decide(since_wake_ms=999, idle_ms=999, **u)[0], self.STAY)
        self.assertEqual(self.decide(since_wake_ms=1000, idle_ms=1000, **u)[0], self.LIGHT_SLEEP)
        b = dict(in_standby=1, wake=2)
        self.assertEqual(self.decide(since_wake_ms=1999, idle_ms=1999, **b)[0], self.STAY)
        self.assertEqual(self.decide(since_wake_ms=2000, idle_ms=2000, **b)[0], self.LIGHT_SLEEP)

    def test_a_sleep_is_never_too_short_to_be_one(self):
        """A timer of 1 ms ends before the chip is asleep. Whatever is due already, no sleep is shorter than the margin this profile gives the minute timer (7 ms)."""
        self.assertEqual([self.L.ew_power_ms_to_sync(ctypes.byref(self.P), 1, t) for t in (0, 299992, 299993, 299999, 300000, 0xFFFFFFFF)], [300000, 8, 7, 7, 7, 7])
        for left in (0, 1, 6, 7):                                  # to the window; to the deep sleep of a long lock
            self.assertEqual(self.decide(in_standby=1, lock_static=1, since_sync_ms=300000 - left), (self.LIGHT_SLEEP, 7))
            if left:
                self.assertEqual(self.decide(in_standby=1, standby_ms=2 * 3600000 - left), (self.LIGHT_SLEEP, 7))
        self.assertEqual(self.decide(in_standby=1, ms_to_minute=1), (self.LIGHT_SLEEP, 7))

    def test_the_time_since_something_goes_on_after_24_days(self):
        """It was 0 from 2^31 ms on, as if the last input had just been: a device that stands on its charger counted its weeks as nothing."""
        e, day, newer = self.L.ew_power_elapsed_ms, 24 * 3600000, 2 ** 20
        for now in (0, 5, 123456789, 0xFFFFFFFF):
            for d in (0, 1, 24 * day, 25 * day, 49 * day, 2 ** 32 - newer - 1):
                self.assertEqual(e(now, (now - d) % 2 ** 32), d)
            for ahead in (1, 3, 250, newer):                       # another task wrote the time after `now` was read
                self.assertEqual(e(now, (now + ahead) % 2 ** 32), 0)

    def test_a_touch_does_not_end_the_sync_window(self):
        """Somebody touches the screen while the radio is up and goes away again: the window goes on until the Hub has nothing more or the cap is reached. It was cut off at the touch's idle time, and the
        next one is a whole period later."""
        for wake in (0, 1):                                        # the touch comes after the timer wake; a caller that notes it as the user's wake gets the same
            w = dict(in_standby=1, sync_window=1, wake=wake)
            self.assertEqual(self.decide(since_wake_ms=2000, idle_ms=999, hub_settled=1, **w)[0], self.STAY)            # the finger is still there: the Hub marker does not count
            self.assertEqual(self.decide(since_wake_ms=2001, idle_ms=1000, **w)[0], self.STAY)                          # gone, and the Hub still has something
            self.assertEqual(self.decide(since_wake_ms=4999, idle_ms=3998, **w)[0], self.STAY)
            self.assertEqual(self.decide(since_wake_ms=2001, idle_ms=1000, hub_settled=1, **w)[0], self.END_SYNC)       # what it brought is drawn
            self.assertEqual(self.decide(since_wake_ms=5000, idle_ms=3999, **w)[0], self.END_SYNC)
            self.assertEqual(self.decide(since_wake_ms=5100, idle_ms=4100, lock_redrawn=1, **w)[0], self.LIGHT_SLEEP)
            self.assertEqual(self.decide(since_wake_ms=2001, idle_ms=1000, battery_pct=20, **w)[0], self.PAUSE_CLOCK)   # a battery that has to go to sleep now does not wait for the Hub, touched or not

    def test_pure_functions_read_the_profile(self):
        p = ctypes.byref(self.P)
        base = 1795500300 * 1000
        self.assertEqual(self.L.ew_power_ms_to_minute(p, base), 7)
        self.assertEqual(self.L.ew_power_ms_to_minute(p, base + 1), 60000 - 1 + 7)
        self.assertEqual([self.L.ew_power_sync_period_ms(p, m) for m in (0, 1, 2, 9)], [0, 300000, 1200000, 300000])   # 不認得的模式＝預設模式
        self.assertEqual([self.L.ew_power_sync_due(p, 1, t) for t in (0, 300000 - 1001, 300000 - 1000, 300000)], [0, 0, 1, 1])
        self.assertEqual(self.L.ew_power_sync_due(p, 0, 0xFFFFFFFF), 0)
        self.assertEqual([self.L.ew_power_deep_due(p, b, 0, 0) for b in (-1, 0, 39, 40)], [0, 1, 1, 0])
        self.assertEqual(self.L.ew_power_deep_due(p, 90, 0, 7200000), 1)
        self.assertEqual(self.L.ew_power_deep_due(p, 0, 1, 99 * 3600000), 0)                      # USB：不深睡
        self.assertEqual([self.L.ew_power_ota_allowed(p, b, 0) for b in (-1, 60, 61)], [0, 0, 1])
        self.assertEqual(self.L.ew_power_ota_allowed(p, 0, 1), 1)
        self.assertEqual(self.L.ew_power_cpu_mhz(p, 1, 80), 160)                                  # 滿頻是這台的 160
        self.assertEqual(self.L.ew_power_cpu_mhz(p, 0, 123), 80)                                  # 不認得的空閒頻率歸一成這台的預設 80
        self.assertEqual(self.L.ew_power_cpu_mhz(p, 0, 240), 240)
        low = lambda mv, known, ma: self.L.ew_power_low_battery(p, mv, known, ma)
        self.assertEqual([low(3499, 1, 0), low(3500, 1, 0), low(3000, 1, 0), low(2999, 1, 0)], [1, 0, 1, 0])
        self.assertEqual([low(3200, 1, 10), low(3200, 1, 11), low(3200, 0, 0)], [1, 0, 1])


class MechanismsReadOnlyTheShell(unittest.TestCase):
    """接進系統層的部分：座標、鍵與秒數只能從 shell 讀（原始碼釘住）。"""

    def code(self, name):
        text = (SYS / name).read_text(encoding="utf-8")
        return re.sub(r"/\*.*?\*/", "", text, flags=re.S)

    def test_rescue_reads_the_key_and_the_seconds_from_the_shell(self):
        c = self.code("rescue.c")
        self.assertIn("keys->rescue_pkey", c)
        self.assertIn("keys->rescue_window_ms", c)
        self.assertIn("keys.rescue_hold_ms", c)
        self.assertNotRegex(c, r"\b\d{4,}u?\b")

    def test_the_lock_screen_draws_the_clock_block_where_the_shell_says(self):
        c = self.code("lockscreen.c")
        self.assertIn("g->date.px", c)
        self.assertIn("g->time.px", c)
        self.assertIn("g->sync.x", c)
        self.assertNotRegex(c, r"#define\s+(DATE|TIME)_")

    def test_the_soft_key_labels_sit_where_the_shell_says(self):
        self.assertIn("keys.soft_x[k]", self.code("chrome.c"))
        self.assertIn("keys->soft_pkey[k]", self.code("softkeys.c"))

    def test_the_system_layer_refuses_to_start_without_a_shell(self):
        self.assertIn("plat->shell == NULL", self.code("ew_system.c"))

    def test_the_policy_carries_no_numbers_of_its_own(self):
        for name in ("power_policy.c", "power_policy.h"):
            c = self.code(name)
            c = re.sub(r"//[^\n]*", "", c)
            self.assertIsNone(re.search(r"#define\s+EW_(POWER|BATT|CPU)_\w*(MS|MV|MA|MIN|MHZ|MAX|DEFAULT|FULL)\b", c), name)   # 哨兵（NO_CLOCK、NEVER_SLEPT、DEEP_NEVER）不是數字


if __name__ == "__main__":
    unittest.main()
