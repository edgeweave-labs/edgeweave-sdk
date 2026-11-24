/* 電源政策（可攜純函式）：閒置 → 待機 → light sleep → 深睡的決定，與低電量關機的規則。沒有 ESP-IDF、FreeRTOS、Molt、時間來源——輸入全由
 * 呼叫端給，所以主機上可以逐條測（tests/test_metalio_power.py），裝置上由 main/power_main.cpp 接硬體。
 * 規則（SPEC-METALIO §4.2、計畫 T4）：
 *   1. OTA 進行中、或前景 app 要求保持清醒：一律 STAY（不因閒置進待機、不睡）。這只管政策自己的決定；使用者按電源鍵是明確的鎖定，不經政策（ew_system_power_click），所以不受它擋。
 *   2. 還沒待機：閒置滿 standby_min 分鐘（預設 3）→ ENTER_STANDBY（畫面換成待機頁）。電源鍵短按不是政策的輸入：系統層依當下的鎖定狀態決定鎖或解（ew_system.h）。
 *   3. In standby (the lock screen):
 *      - USB attached: STAY (light sleep drops the built-in USB-Serial/JTAG, so on USB sleeping saves nothing and the maintainer needs the serial port; the minute tick runs anyway: the ui task wakes at the minute).
 *      - The lock screen is not drawn yet (lock_ready = 0): STAY (rule 3a). The system layer still has a tick, a redraw or input to handle (screen_busy): STAY.
 *      - After a wake from light sleep, woken by the user (touch; wake = EW_WAKE_USER, or an input after the timer wake) or a boot from deep sleep (EW_WAKE_BOOT): stays until the last input is EW_POWER_TOUCH_IDLE_MS (4 s) old
 *        (the Hub marker does not count: the user is still sliding); a boot from deep sleep stays at least EW_POWER_BOOT_LOCK_MS. A touch that is not a slider drag lets the device sleep again 4 s after it and does not bring up Wi-Fi.
 *      - Deep sleep happens only when it pays off (ew_power_deep_due): the battery is below EW_POWER_DEEP_BATT_PCT percent, or the lock has lasted EW_POWER_DEEP_IDLE_MS (8 h). Otherwise the device stays in the minute-clock loop
 *        for as long as it likes. The clock cannot tick in deep sleep, so before it the lock screen must say so: PAUSE_CLOCK once (the time becomes --:--, a partial refresh), and only when that is drawn, DEEP_SLEEP (waking is a reboot).
 *        If the deep sleep condition goes away while the clock is paused (a charger is plugged in), RESUME_CLOCK once.
 *      - Then, by the sync mode (the system setting under 省電; EW_SYNC_*):
 *          LIVE: MODEM_SLEEP (the Wi-Fi link is kept up in modem sleep, the CPU sleeps by itself, the minute tick is the ui task's own timer; no explicit light sleep, no windows).
 *          15 minutes, hourly: the minute-clock loop of light sleep:
 *          a. a wake of the minute timer that opened no sync window (tier T0): sleep again as soon as the system layer has drawn the minute (screen_busy = 0). Nothing waits for the radio, because it is off.
 *          b. a sync window (sync_window = 1: the wake that comes sync period after the last one, ew_power_sync_due; tier T1): stays until the Hub says nothing more is queued (hub_settled) or EW_POWER_SYNC_CAP_MS (old Hubs never say it),
 *             except while an OTA download runs (rule 1). Then END_SYNC once (the lock screen is redrawn from what the window brought; lock_redrawn = 1 afterwards), and sleep when that is drawn.
 *      - The sleep timer: the next minute boundary (ms_to_minute, when the clock is trusted; every wake then draws the minute; the wake that comes sync period after the last window is also a sync window), otherwise the sync period.
 *        The last sleep is cut to end exactly at the long idle deep sleep time.
 *   4. USB 接著永遠不深睡（規則 3 的第一句；SPEC §4.2「插 USB 時不深睡」）。原廠沒有深睡（待機 30 分鐘直接關機，[CZ] power_policy_priv.h:28-33），偏差見 SOURCE.md 41。
 * 低電量關機（ew_power_low_battery）照原廠 battery_uv_shutdown.cc:21-24,86-104。 */
#ifndef EW_POWER_POLICY_H
#define EW_POWER_POLICY_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EW_POWER_STANDBY_MIN_DEFAULT 3u     /* 待機分鐘的預設（系統設定之後可選 1／3／10） */
#define EW_POWER_STANDBY_MIN_MAX 120u       /* 超過就夾住（輸入來自設定值，不信任） */
#define EW_POWER_SYNC_15MIN_MS 900000u      /* T1: the period of the sync mode "every 15 minutes" (the default). It is a multiple of the minute, so with a trusted clock every fifteenth tick is also a sync window. */
#define EW_POWER_SYNC_HOURLY_MS 3600000u    /* T1: the period of the sync mode "every hour" (also the longest a light sleep can last, board::light_sleep clamps to one hour) */
#define EW_POWER_SYNC_SLACK_MS 30000u       /* a minute wake counts as the sync wake when the last window began this much less than the period ago (jitter of the wake) */
#define EW_POWER_TICK_MARGIN_MS 30u         /* the minute timer ends this long after the boundary: the clock has certainly carried over to the new minute */
#define EW_POWER_NO_CLOCK 0xFFFFFFFFu       /* ms_to_minute when the clock is not trusted: no minute tick, sleep by the sync period */
#define EW_POWER_SYNC_CAP_MS 20000u         /* 同步窗口（計時器醒來）的硬上限：Wi-Fi 重連（約 3–5 秒）＋連 Hub、宣告、收完排隊的東西；Hub 沒送 settled（舊 Hub、連不上）就用它收尾 */
#define EW_POWER_TOUCH_IDLE_MS 4000u        /* 使用者叫醒（碰螢幕）之後，最後一次輸入起算閒置這麼久才再睡：一次拖動解鎖用不到這麼久，輕點、短拖、碰一下就放的，4 秒後回去睡（舊版 15 秒） */
#define EW_POWER_BOOT_LOCK_MS 15000u        /* 深睡醒來的開機（落在鎖定畫面）：至少醒著這麼久（開機、畫待機頁要幾秒，使用者要看得到滑桿） */
#define EW_POWER_NEVER_SLEPT 0xFFFFFFFFu    /* since_wake_ms 的「從沒睡過」 */
#define EW_POWER_DEEP_BATT_PCT 15u          /* deep sleep pays off below this battery percent (not charging): the minute clock would drain what is left */
#define EW_POWER_DEEP_IDLE_MS 28800000u     /* ... or when the lock has lasted this long (8 hours: a night on the desk): nobody is reading the clock */
#define EW_OTA_MIN_BATT_PCT 30u             /* a pushed OTA is accepted only above this battery percent, or on USB (ew_power_ota_allowed) */

/* 低電量關機（照原廠 battery_uv_shutdown.cc，括號是原廠常數名）：電壓在 [VALID_MIN, SHUTDOWN) 且沒有在充電。 */
#define EW_BATT_SHUTDOWN_MV 3200u           /* kShutdownThresholdMv：低於它就關機 */
#define EW_BATT_VALID_MIN_MV 2500u          /* kValidVbatMinMv：低於它當成讀壞了，不關機 */
#define EW_BATT_CHARGING_MA 5               /* kChargingCurrentMa：電流「大於」它才算在充電 */
#define EW_BATT_NOTICE_MS 2000u             /* kWarningHoldMs：低電量畫面停多久再進關機流程 */
#define EW_BATT_CHECK_MS 1000u              /* 原廠每秒檢查一次（esp_timer 的 1 秒評估計時器） */

/* The sync mode: the option index of the system setting `sync` (prov_settings.c, 設定 › 省電; the only place that names the options). */
enum { EW_SYNC_LIVE = 0, EW_SYNC_15MIN = 1, EW_SYNC_HOURLY = 2, EW_SYNC_MODES = 3 };
#define EW_SYNC_DEFAULT EW_SYNC_15MIN

typedef struct {
    uint32_t idle_ms;          /* 距離最後一次輸入（觸控、任何一顆鍵）多久 */
    uint32_t since_wake_ms;    /* 距離最近一次 light sleep 醒來多久；沒睡過給 EW_POWER_NEVER_SLEPT */
    uint32_t standby_min;      /* 待機分鐘；0＝預設 */
    int on_usb;                /* VBUS 有輸入 */
    int ota_active;            /* OTA 進行中 */
    int keep_awake;            /* 前景 app 要求保持清醒 */
    int in_standby;            /* 目前鎖著（待機頁已請求；系統層擁有這個狀態，電源迴圈只問不記） */
    int wake;                  /* 這次醒來是誰叫的：EW_WAKE_TIMER（計時器）、EW_WAKE_USER（碰螢幕；light sleep 之後鎖定畫面等他拖滑桿）、EW_WAKE_BOOT（深睡醒來的開機） */
    int lock_ready;            /* 鎖定畫面（待機頁）已經在畫面上；請求了還沒畫好＝0（只在 in_standby 時有意義） */
    int hub_settled;           /* 這次醒來之後，Hub 已經送了 node.sleep.settled（沒有更多東西要送）；舊 Hub 永遠是 0 */
    int screen_busy;           /* the system layer still has something to draw or handle for a wake (ew_system_busy): the minute tick, the redraw after a sync window, queued input */
    int sync_window;           /* this wake of the minute timer opened a sync window (the radio is on): ew_power_sync_due said so when it woke */
    int lock_redrawn;          /* this sync window's redraw of the lock screen was already asked for (END_SYNC returned once) */
    int sync_mode;             /* EW_SYNC_* (the system setting; an unknown value counts as the default) */
    int battery_pct;           /* battery percent; -1 when the gauge cannot be read */
    int clock_paused;          /* the lock screen shows --:-- instead of the time (the system layer owns it: ew_system_lock_clock_paused) */
    uint32_t ms_to_minute;     /* ms until the next minute boundary plus EW_POWER_TICK_MARGIN_MS (ew_power_ms_to_minute); EW_POWER_NO_CLOCK when the clock is not trusted */
    uint32_t standby_ms;       /* 進待機到現在多久（含睡著的時間）；還沒待機給 0 */
} ew_power_input;

enum { EW_WAKE_TIMER = 0, EW_WAKE_USER = 1, EW_WAKE_BOOT = 2 };

/* END_SYNC: the sync window is over; ask the system layer to redraw the lock screen (ew_system_lock_redraw), then sleep when it is drawn. Returned once per window (lock_redrawn).
 * PAUSE_CLOCK / RESUME_CLOCK: ask the system layer to show --:-- instead of the time (a partial refresh) before a deep sleep, or to take it back when the deep sleep is no longer due; returned once (clock_paused follows at once).
 * MODEM_SLEEP: the sync mode is LIVE: keep the Wi-Fi link up (modem sleep) and let the CPU sleep by itself; no explicit light sleep. */
typedef enum {
    EW_POWER_STAY = 0, EW_POWER_ENTER_STANDBY = 1, EW_POWER_LIGHT_SLEEP = 2, EW_POWER_DEEP_SLEEP = 3, EW_POWER_END_SYNC = 4,
    EW_POWER_PAUSE_CLOCK = 5, EW_POWER_RESUME_CLOCK = 6, EW_POWER_MODEM_SLEEP = 7
} ew_power_action;

typedef struct {
    ew_power_action action;
    uint32_t timer_ms;         /* the wake timer of LIGHT_SLEEP in milliseconds, 0 for the other actions */
} ew_power_decision;

ew_power_decision ew_power_next(const ew_power_input *in);

/* Milliseconds until the next minute boundary (epoch_ms is the wall clock in UTC; the boundary is the same in every zone with whole-minute offsets) plus EW_POWER_TICK_MARGIN_MS. Never 0. */
uint32_t ew_power_ms_to_minute(int64_t epoch_ms);
/* The sync period of a mode in milliseconds; 0 for EW_SYNC_LIVE (the link is kept, there are no windows). An unknown mode counts as EW_SYNC_DEFAULT. The one place that knows the numbers: the power loop, the lock screen and the
 * net.http window all ask here, and nobody keeps a copy. */
uint32_t ew_power_sync_period_ms(int mode);
/* Is the wake that is happening now the sync window: the last window began at least the mode's period minus EW_POWER_SYNC_SLACK_MS ago. Never for EW_SYNC_LIVE. */
int ew_power_sync_due(int mode, uint32_t since_sync_ms);
/* Does a deep sleep pay off now: not on USB, and the battery is below EW_POWER_DEEP_BATT_PCT percent (an unreadable battery does not count), or the lock has lasted EW_POWER_DEEP_IDLE_MS. */
int ew_power_deep_due(int battery_pct, int on_usb, uint32_t standby_ms);
/* May a pushed OTA be accepted now: on USB, or the battery is above EW_OTA_MIN_BATT_PCT percent (an unreadable battery on battery power is refused). */
int ew_power_ota_allowed(int battery_pct, int on_usb);

/* Which tier the awake time is counted in (the four awake_ms fields of the power record; docs/design/metalio-power.md): T0 the minute tick, T1 sync, T2 the user, T3 maintenance (OTA).
 * An OTA download -> T3; not in standby (the user is using it) -> T2; woken by the user in standby -> T2; woken by the timer in standby -> T1 when it is the sync window, else T0. */
#define EW_TIER_T0 0
#define EW_TIER_T1 1
#define EW_TIER_T2 2
#define EW_TIER_T3 3
int ew_power_tier(int in_standby, int wake_user, int ota_active, int sync_window);

/* 各層的 CPU 頻率（MHz），和原廠 power_policy.cc ApplyLocked 同一套：滿頻（Full／NetActive／StandbyUi）＝原廠 CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ＝240；
 * 只有「關 Wi-Fi 的空閒」（原廠 AppIdle）用設定值 idle_mhz（80／160／240，其他值當預設 240，原廠 NormalizeIdleMhz；原廠預設 240）。
 * 我們的 T0（第 2 階段）才是關 Wi-Fi 的醒著；T1 開著 Wi-Fi（原廠 NetActive）、T2 使用者在用、T3 OTA 一律滿頻。 */
#define EW_CPU_MHZ_FULL 240
#define EW_CPU_MHZ_IDLE_DEFAULT 240
int ew_power_cpu_mhz(int tier, int idle_mhz);

/* ---- 開機鎖定的規則（唯一的地方；系統層 ew_system_start 在選第一個前景 app 時用它）。
 * 這次開機的原因（平台從晶片的重置原因換算）：EW_BOOT_UNKNOWN（不知道）、POWER_ON（斷電之後上電：使用者關機後第一次開機、插上電源）、
 * SOFTWARE（軟體要求重開機：韌體更新、遠端重開機）、DEEP_SLEEP（從深睡醒來）、CRASH（當機、看門狗、欠壓）。
 * 規則：裝置一律鎖著開機（落在待機頁＝鎖定畫面，要拖滑桿才進首頁），只有兩種例外——使用者關機後的第一次上電（POWER_ON），
 * 和韌體更新那種軟體重開機、而且重開機之前就沒鎖（SOFTWARE 且 saved_lock＝0；saved_lock＝重開機前最後的鎖定狀態，1 鎖著、0 沒鎖、-1 不知道）。
 * 深睡醒來是重開機，不是解鎖：它不能變成繞過鎖定的路；當機重開機也一樣鎖著。理由：鎖定是「裝置在使用者手上之前的狀態」，只有人主動的電源動作（關機再開機）、
 * 或人正在用的時候發生的更新，才算使用者在場。 */
enum { EW_BOOT_UNKNOWN = 0, EW_BOOT_POWER_ON = 1, EW_BOOT_SOFTWARE = 2, EW_BOOT_DEEP_SLEEP = 3, EW_BOOT_CRASH = 4 };
int ew_boot_locked(int boot, int saved_lock);

/* 經過的時間（毫秒，32 位元會繞回）：now - then，但絕不為負。輸入與觸控 task 會在另一個執行緒更新時間戳，呼叫端讀到的 then 可能比 now 新幾毫秒，
 * 直接相減會繞成約 4294967 秒的「閒置」讓政策立刻進待機（v0.2.6 真機：使用者正在碰螢幕卻被踢進待機）。有號差 > 0 才回 now - then，否則 0；
 * 繞回（now 已越過 2^32、then 在繞回之前）照常算對。then 比 now 新超過約 24 天的差距無法分辨，當成「剛剛才發生」＝0。 */
uint32_t ew_power_elapsed_ms(uint32_t now, uint32_t then);

/* 該不該低電量關機：vbat_mv 是電量計的電壓（讀不到給 0）；current_known＝電流讀到了；current_ma 正＝充電。
 * 原廠 IsCharging 讀不到電流就當沒在充（回 false），這裡一樣。 */
int ew_power_low_battery(uint32_t vbat_mv, int current_known, int current_ma);

#ifdef __cplusplus
}
#endif

#endif
