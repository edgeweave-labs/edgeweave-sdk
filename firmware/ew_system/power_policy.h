/* 電源政策（可攜純函式）：閒置 → 待機 → light sleep → 深睡的決定，與低電量關機的規則。沒有 ESP-IDF、FreeRTOS、Molt、時間來源——輸入全由
 * 呼叫端給，所以主機上可以逐條測，裝置上由板子層接硬體。
 * 所有的數字（待機分鐘、各同步模式的週期、深睡的門檻、OTA 的最低電量、電量門檻、CPU 頻率）都在 ew_power_profile：板子（shell）自己給，這裡一個都不寫死；政策函式只讀輸入與 profile。
 * 規則：
 *   1. OTA 進行中、或前景 app 要求保持清醒：一律 STAY（不因閒置進待機、不睡）。這只管政策自己的決定；使用者按電源鍵是明確的鎖定，不經政策（ew_system_power_click），所以不受它擋。
 *   2. 還沒待機：閒置滿 standby_min 分鐘（0＝profile 的預設）→ ENTER_STANDBY（畫面換成待機頁）。電源鍵短按不是政策的輸入：系統層依當下的鎖定狀態決定鎖或解（ew_system.h）。
 *   3. In standby (the lock screen):
 *      - USB attached: STAY (light sleep drops the built-in USB-Serial/JTAG, so on USB sleeping saves nothing and the maintainer needs the serial port; the minute tick runs anyway: the ui task wakes at the minute).
 *      - The lock screen is not drawn yet (lock_ready = 0): STAY (rule 3a). The system layer still has a tick, a redraw or input to handle (screen_busy): STAY.
 *      - After a wake from light sleep, woken by the user (touch; wake = EW_WAKE_USER, or an input after the timer wake) or a boot from deep sleep (EW_WAKE_BOOT): stays until the last input is profile.touch_idle_ms old
 *        (the Hub marker does not count: the user is still sliding); a boot from deep sleep stays at least profile.boot_lock_ms. A touch that is not a slider drag lets the device sleep again profile.touch_idle_ms after it and does not bring up Wi-Fi.
 *        A touch during a sync window does not end the window: when the user has gone, it goes on as in b (its cap still counts from the wake).
 *      - Deep sleep happens only when it pays off (ew_power_deep_due): the battery is below profile.deep_batt_pct percent, or the lock has lasted profile.deep_idle_ms. Otherwise the device stays in the minute-clock loop
 *        for as long as it likes. The clock cannot tick in deep sleep, so before it the lock screen must say so: PAUSE_CLOCK once (the time becomes --:--, a partial refresh), and only when that is drawn, DEEP_SLEEP (waking is a reboot).
 *        If the deep sleep condition goes away while the clock is paused (a charger is plugged in), RESUME_CLOCK once.
 *      - An image on trial (trial = 1: a new image that is not marked valid yet) never goes into deep sleep: waking is a restart, and the bootloader answers a restart of an unproven image with the old one, so a good image would
 *        go back because its owner went to bed. When a deep sleep is due it saves what it can and stays alive: the clock is paused as for a deep sleep and the light sleeps run from one sync window to the next (no minute wakes),
 *        and each window is the image's chance to reach the Hub. The moment it is valid the next look is the deep sleep.
 *        What this costs is battery, and the battery wins: the shutdown at batt_shutdown_mv (ew_power_low_battery) does not ask about the trial. The image goes back then; an empty cell is damage, a second push is not.
 *      - Then, by the sync mode (the system setting under 省電; EW_SYNC_*):
 *          LIVE: MODEM_SLEEP (the Wi-Fi link is kept up in modem sleep, the CPU sleeps by itself, the minute tick is the ui task's own timer; no explicit light sleep, no windows).
 *          15 minutes, hourly: light sleep, timed by the next sync window when the lock screen is 省電 (static: no clock to tick, so no minute wakes), otherwise the minute-clock loop:
 *          a. a wake of the minute timer that opened no sync window (tier T0): sleep again as soon as the system layer has drawn the minute (screen_busy = 0). Nothing waits for the radio, because it is off.
 *          b. a sync window (sync_window = 1: the wake that comes sync period after the last one, ew_power_sync_due; tier T1): stays until the Hub says nothing more is queued (hub_settled) or profile.sync_cap_ms (old Hubs never say it),
 *             except while an OTA download runs (rule 1). Then END_SYNC once (the lock screen is redrawn from what the window brought; lock_redrawn = 1 afterwards), and sleep when that is drawn.
 *      - The sleep timer: the next minute boundary (ms_to_minute, when the clock is trusted; every wake then draws the minute; the wake that comes sync period after the last window is also a sync window), otherwise the sync period.
 *        The last sleep is cut to end exactly at the long idle deep sleep time.
 *   4. USB 接著永遠不深睡（規則 3 的第一句）。
 * 低電量關機（ew_power_low_battery）：電壓與電流的門檻都在 profile。 */
#ifndef EW_POWER_POLICY_H
#define EW_POWER_POLICY_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EW_POWER_NO_CLOCK 0xFFFFFFFFu       /* ms_to_minute when the clock is not trusted: no minute tick, sleep by the sync period */
#define EW_POWER_NEVER_SLEPT 0xFFFFFFFFu    /* since_wake_ms 的「從沒睡過」 */

/* The sync mode: the option index of the system setting `sync` (prov_settings.c, 設定 › 省電; the only place that names the options). */
enum { EW_SYNC_LIVE = 0, EW_SYNC_15MIN = 1, EW_SYNC_HOURLY = 2, EW_SYNC_MODES = 3 };
#define EW_SYNC_DEFAULT EW_SYNC_15MIN

/* The numbers of the policy. They belong to the device (its battery, its radio, its panel), so the device's shell gives them (ew_shell.h) and the policy only reads them. A pointer to one is part of every ew_power_input
 * and the argument of every function below that needs a number; it is never NULL. */
typedef struct {
    uint32_t standby_min_default;   /* 待機分鐘的預設（ew_power_input.standby_min＝0 時用它） */
    uint32_t standby_min_max;       /* 超過就夾住（輸入來自設定值，不信任） */
    uint32_t sync_period_ms[EW_SYNC_MODES];   /* T1: the period of each sync mode (0 for EW_SYNC_LIVE: the link is kept, no windows). A multiple of the minute, so with a trusted clock every n-th tick is also a sync window. */
    uint32_t sync_slack_ms;         /* a minute wake counts as the sync wake when the last window began this much less than the period ago (jitter of the wake) */
    uint32_t tick_margin_ms;        /* the minute timer ends this long after the boundary: the clock has certainly carried over to the new minute. Also the shortest light sleep the policy asks for (a timer of 1 ms ends before the chip is asleep) */
    uint32_t sync_cap_ms;           /* 同步窗口（計時器醒來）的硬上限：Wi-Fi 重連、連 Hub、宣告、收完排隊的東西；Hub 沒送 settled（舊 Hub、連不上）就用它收尾 */
    uint32_t touch_idle_ms;         /* 使用者叫醒（碰螢幕）之後，最後一次輸入起算閒置這麼久才再睡 */
    uint32_t boot_lock_ms;          /* 深睡醒來的開機（落在鎖定畫面）：至少醒著這麼久（使用者要看得到滑桿） */
    uint32_t deep_batt_pct;         /* deep sleep pays off below this battery percent (not charging): the minute clock would drain what is left */
    uint32_t deep_idle_ms;          /* ... or when the lock has lasted this long: nobody is reading the clock */
    uint32_t ota_min_batt_pct;      /* a pushed OTA is accepted only above this battery percent, or on USB (ew_power_ota_allowed) */
    /* 低電量關機：電壓在 [batt_valid_min_mv, batt_shutdown_mv) 且沒有在充電 */
    uint32_t batt_shutdown_mv;      /* 低於它就關機 */
    uint32_t batt_valid_min_mv;     /* 低於它當成讀壞了，不關機 */
    int batt_charging_ma;           /* 電流「大於」它才算在充電 */
    uint32_t batt_notice_ms;        /* 低電量畫面停多久再進關機流程（板子層用） */
    uint32_t batt_check_ms;         /* 多久檢查一次電壓（板子層用） */
    /* 各層的 CPU 頻率（MHz）：滿頻用在 T1／T2／T3 與待機畫面；只有「關 Wi-Fi 的空閒」（T0）用設定值 idle_mhz（80／160／240，其他值當 cpu_mhz_idle_default） */
    int cpu_mhz_full;
    int cpu_mhz_idle_default;
    /* How long the device must have been without input before the picture of the panel is written to flash (node_persist_flush): the write is slow and stalls the flash cache, so it waits for a pause. */
    uint32_t persist_idle_ms;
} ew_power_profile;

typedef struct {
    const ew_power_profile *profile;   /* 這台裝置的數字（shell 給的；不可為 NULL） */
    uint32_t idle_ms;          /* 距離最後一次輸入（觸控、任何一顆鍵）多久 */
    uint32_t since_wake_ms;    /* 距離最近一次 light sleep 醒來多久；沒睡過給 EW_POWER_NEVER_SLEPT */
    uint32_t standby_min;      /* 待機分鐘；0＝預設 */
    int on_usb;                /* VBUS 有輸入 */
    int ota_active;            /* OTA 進行中 */
    int keep_awake;            /* 前景 app 要求保持清醒 */
    int debug_active;          /* Debug Mode（sys.debug）開著：不進待機、不深睡，和 keep_awake 同一層（電源政策的「除錯中」輸入） */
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
    uint32_t ms_to_minute;     /* ms until the next minute boundary plus the tick margin of the profile (ew_power_ms_to_minute); EW_POWER_NO_CLOCK when the clock is not trusted */
    uint32_t standby_ms;       /* 進待機到現在多久（含睡著的時間）；還沒待機給 0 */
    int lock_static;           /* 鎖定畫面顯示＝省電（系統設定 lockshow）：不畫時鐘、每分鐘不更新，待機睡眠直接睡到下一個同步窗口 */
    uint32_t since_sync_ms;    /* 距離上一個同步窗口開始多久（含睡著的時間，呼叫端算；lock_static、或試用中時鐘暫停時，政策用它算睡眠計時） */
    int trial;                 /* the running image is on trial (node_on_trial): no deep sleep, which is a restart and sends it back */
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

/* The decision while Debug Mode lets the device sleep for a while (usb.debug.sleep: the sleep of a device in use is tested with the cable in it): what ew_power_next says of the same device on battery and
 * not in Debug Mode, for the `left_ms` that are left of it. It never becomes a deep sleep (that is a restart: whoever tests would lose the device), and a timer never goes past the end. left_ms 0, or too little for a sleep (p->tick_margin_ms) = ew_power_next. */
ew_power_decision ew_power_next_nap(const ew_power_input *in, uint32_t left_ms);

/* Is it time to write the picture of the panel to flash (node_persist_flush)? pending = node_persist_pending(); when = which moment asks; idle_ms = time since the last input; locked = the device is in standby (the lock screen).
 * The write erases flash sectors, so it is rationed:
 *   EW_PERSIST_IDLE:        the user has paused for p->persist_idle_ms, and the device is not locked. A locked device is not "idle" in this sense: the lock screen is redrawn every minute, and writing
 *                           the picture for each of those would wear the flash for a picture nobody will miss (a power loss is covered by the marker: the next boot refreshes in full). What piled up while
 *                           locked is written at the next idle moment after the user came back, or before a deep sleep.
 *   EW_PERSIST_LIGHT_SLEEP: the device is about to light sleep: not when it is locked (the minute tick: see above); an unlocked light sleep does not happen today, but if it does the picture goes first.
 *   EW_PERSIST_RAM_LOST:    the RAM is about to be lost (deep sleep, shutdown): always.
 * OTA and rescue reboots flush inside node_run_cycle. A profile with persist_idle_ms = 0 flushes as soon as anything is pending (when not locked). */
enum { EW_PERSIST_IDLE = 0, EW_PERSIST_LIGHT_SLEEP = 1, EW_PERSIST_RAM_LOST = 2 };
int ew_power_persist_due(const ew_power_profile *p, int pending, int when, uint32_t idle_ms, int locked);

/* Milliseconds until the next minute boundary (epoch_ms is the wall clock in UTC; the boundary is the same in every zone with whole-minute offsets) plus p->tick_margin_ms. Never 0. */
uint32_t ew_power_ms_to_minute(const ew_power_profile *p, int64_t epoch_ms);
/* The sync period of a mode in milliseconds; 0 for EW_SYNC_LIVE (the link is kept, there are no windows). An unknown mode counts as EW_SYNC_DEFAULT. The one place that knows the numbers: the power loop, the lock screen and the
 * net.http window all ask here, and nobody keeps a copy. */
uint32_t ew_power_sync_period_ms(const ew_power_profile *p, int mode);
/* Is the wake that is happening now the sync window: the last window began at least the mode's period minus p->sync_slack_ms ago. Never for EW_SYNC_LIVE. */
int ew_power_sync_due(const ew_power_profile *p, int mode, uint32_t since_sync_ms);
/* Milliseconds until the next sync window is due (the timer a static lock screen sleeps for: no minute wakes). 0 for EW_SYNC_LIVE (no windows); never less than p->tick_margin_ms otherwise, also when already due. */
uint32_t ew_power_ms_to_sync(const ew_power_profile *p, int mode, uint32_t since_sync_ms);
/* Does a deep sleep pay off now: not on USB, and the battery is below p->deep_batt_pct percent (an unreadable battery does not count), or the lock has lasted p->deep_idle_ms. */
int ew_power_deep_due(const ew_power_profile *p, int battery_pct, int on_usb, uint32_t standby_ms);
/* May a pushed OTA be accepted now: on USB, or the battery is above p->ota_min_batt_pct percent (an unreadable battery on battery power is refused). */
int ew_power_ota_allowed(const ew_power_profile *p, int battery_pct, int on_usb);

/* Which tier the awake time is counted in (the four awake_ms fields of the power record): T0 the minute tick, T1 sync, T2 the user, T3 maintenance (OTA).
 * An OTA download -> T3; not in standby (the user is using it) -> T2; woken by the user in standby -> T2; woken by the timer in standby -> T1 when it is the sync window, else T0. */
#define EW_TIER_T0 0
#define EW_TIER_T1 1
#define EW_TIER_T2 2
#define EW_TIER_T3 3
int ew_power_tier(int in_standby, int wake_user, int ota_active, int sync_window);

/* 各層的 CPU 頻率（MHz）：T0（關 Wi-Fi 的醒著）用設定值 idle_mhz（80／160／240，其他值當 profile 的預設）；T1 開著 Wi-Fi、T2 使用者在用、T3 OTA 一律滿頻（profile 的 cpu_mhz_full）。 */
int ew_power_cpu_mhz(const ew_power_profile *p, int tier, int idle_mhz);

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
 * 直接相減會繞成約 4294967 秒的「閒置」讓政策立刻進待機（v0.2.6 真機：使用者正在碰螢幕卻被踢進待機）。then 比 now 新、差距在 2^20 ms（約 17 分鐘；實際只有幾毫秒）以內＝「剛剛才發生」＝0；
 * 其他一律是過去，最長算到約 49.7 天（32 位元毫秒的一圈）。繞回（now 已越過 2^32、then 在繞回之前）照常算對。 */
uint32_t ew_power_elapsed_ms(uint32_t now, uint32_t then);

/* 該不該低電量關機：vbat_mv 是電量計的電壓（讀不到給 0）；current_known＝電流讀到了；current_ma 正＝充電。
 * 讀不到電流（current_known＝0）就當沒在充。 */
int ew_power_low_battery(const ew_power_profile *p, uint32_t vbat_mv, int current_known, int current_ma);

#ifdef __cplusplus
}
#endif

#endif
