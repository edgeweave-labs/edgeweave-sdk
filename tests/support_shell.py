"""ew_shell（firmware/ew_system/ew_shell.h）的 ctypes 對照：測試用它讀某台裝置的 shell 資料、或自己組一份假裝置的，
證明系統層的純函式只讀 shell、沒有寫死任何一塊板子的數字。欄位順序與型別要和 C 的結構一致。"""
import ctypes

KEYS_MAX = 8
SK_KEYS = 2


class Slider(ctypes.Structure):
    _fields_ = [(n, ctypes.c_int) for n in ("x", "y", "w", "h", "margin", "start_pct", "reach_pct", "min_travel_px")]


class TextPos(ctypes.Structure):
    _fields_ = [("x", ctypes.c_int16), ("y", ctypes.c_int16), ("px", ctypes.c_int16)]


class Keys(ctypes.Structure):
    _fields_ = [("nkeys", ctypes.c_int), ("role_default", ctypes.c_int8 * KEYS_MAX), ("role_vol_own", ctypes.c_int8 * KEYS_MAX),
                ("home_pkey", ctypes.c_int8), ("home_name", ctypes.c_char_p), ("assistant_pkey", ctypes.c_int8), ("assistant_app", ctypes.c_char_p), ("assistant_long_mode", ctypes.c_char_p),
                ("overlay_close_pkey", ctypes.c_int8), ("soft_pkey", ctypes.c_int8 * SK_KEYS),
                ("soft_x", ctypes.c_int16 * SK_KEYS), ("rescue_pkey", ctypes.c_int8),
                ("rescue_window_ms", ctypes.c_uint32), ("rescue_hold_ms", ctypes.c_uint32)]


class LockGeom(ctypes.Structure):
    _fields_ = [("date", TextPos), ("time", TextPos), ("sync", TextPos), ("slider", Slider)]


class ChromeGeom(ctypes.Structure):
    _fields_ = [("bar_h", ctypes.c_int16), ("bar_px", ctypes.c_int16)]


class PowerProfile(ctypes.Structure):
    _fields_ = [("standby_min_default", ctypes.c_uint32), ("standby_min_max", ctypes.c_uint32), ("sync_period_ms", ctypes.c_uint32 * 3),
                ("sync_slack_ms", ctypes.c_uint32), ("tick_margin_ms", ctypes.c_uint32), ("sync_cap_ms", ctypes.c_uint32),
                ("touch_idle_ms", ctypes.c_uint32), ("boot_lock_ms", ctypes.c_uint32), ("deep_batt_pct", ctypes.c_uint32),
                ("deep_idle_ms", ctypes.c_uint32), ("ota_min_batt_pct", ctypes.c_uint32), ("batt_shutdown_mv", ctypes.c_uint32),
                ("batt_valid_min_mv", ctypes.c_uint32), ("batt_charging_ma", ctypes.c_int), ("batt_notice_ms", ctypes.c_uint32),
                ("batt_check_ms", ctypes.c_uint32), ("cpu_mhz_full", ctypes.c_int), ("cpu_mhz_idle_default", ctypes.c_int),
                ("persist_idle_ms", ctypes.c_uint32)]


class OverlayCfg(ctypes.Structure):
    _fields_ = [("heap_limit", ctypes.c_uint32), ("max_elements", ctypes.c_uint16)]


class BlobCfg(ctypes.Structure):
    _fields_ = [("max_blobs", ctypes.c_uint16), ("max_bytes", ctypes.c_uint32)]


class MicCfg(ctypes.Structure):
    _fields_ = [("max_seconds", ctypes.c_uint16)]


class SpeakerCfg(ctypes.Structure):
    _fields_ = [("volume", ctypes.c_uint8)]


class WifiProfile(ctypes.Structure):
    _fields_ = [("good_dbm", ctypes.c_int), ("fair_dbm", ctypes.c_int), ("hyst_db", ctypes.c_int)]


class Shell(ctypes.Structure):
    _fields_ = [("keys", Keys), ("lock", LockGeom), ("chrome", ChromeGeom), ("power", PowerProfile), ("overlay", OverlayCfg), ("blob", BlobCfg), ("mic", MicCfg), ("speaker", SpeakerCfg), ("wifi", WifiProfile), ("title_default", ctypes.c_char_p)]


class PowerInput(ctypes.Structure):
    """ew_power_input（power_policy.h）。profile 是這台裝置的數字（PowerProfile 的位址）。"""
    _fields_ = [("profile", ctypes.c_void_p), ("idle_ms", ctypes.c_uint32), ("since_wake_ms", ctypes.c_uint32), ("standby_min", ctypes.c_uint32),
                ("on_usb", ctypes.c_int), ("ota_active", ctypes.c_int), ("keep_awake", ctypes.c_int), ("debug_active", ctypes.c_int),
                ("in_standby", ctypes.c_int), ("wake", ctypes.c_int), ("lock_ready", ctypes.c_int), ("hub_settled", ctypes.c_int),
                ("screen_busy", ctypes.c_int), ("sync_window", ctypes.c_int), ("lock_redrawn", ctypes.c_int), ("sync_mode", ctypes.c_int),
                ("battery_pct", ctypes.c_int), ("clock_paused", ctypes.c_int), ("ms_to_minute", ctypes.c_uint32), ("standby_ms", ctypes.c_uint32),
                ("lock_static", ctypes.c_int), ("since_sync_ms", ctypes.c_uint32), ("trial", ctypes.c_int)]


class PowerDecision(ctypes.Structure):
    _fields_ = [("action", ctypes.c_int), ("timer_ms", ctypes.c_uint32)]


class Swipe(ctypes.Structure):
    """ew_swipe（ew_swipe.h）：一次接觸的手勢狀態。"""
    _fields_ = [("active", ctypes.c_uint8), ("valid", ctypes.c_uint8), ("fired", ctypes.c_uint8), ("x0", ctypes.c_int16), ("y0", ctypes.c_int16)]
