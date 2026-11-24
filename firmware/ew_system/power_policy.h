/* 電源政策（可攜純函式）：閒置 → 待機 → light sleep → 深睡的決定，與低電量關機的規則。沒有 ESP-IDF、FreeRTOS、Molt、時間來源——輸入全由
 * 呼叫端給，所以主機上可以逐條測（tests/test_metalio_power.py），裝置上由 main/power_main.cpp 接硬體。
 * 規則（SPEC-METALIO §4.2、計畫 T4）：
 *   1. OTA 進行中、或前景 app 要求保持清醒：一律 STAY（不進待機、不睡）。
 *   2. 還沒待機：閒置滿 standby_min 分鐘（預設 3），或電源鍵短按 → ENTER_STANDBY（畫面保留最後一頁，T8 起顯示待機頁）。
 *   3. 已在待機：USB 接著 → STAY（light sleep 會讓內建 USB-Serial/JTAG 斷線，插著 USB 省電沒有意義，主控者也要序列埠）；
 *      待機滿 deep_sleep_min 分鐘（預設 30；SPEC §4.2「再閒置 M 分鐘」）→ DEEP_SLEEP（醒來＝重開機）。先於下一條：到點就睡，不再等重連的保護時間；
 *      剛從 light sleep 醒來：計時器醒來（同步窗口，docs/design/metalio-power.md 的 T1）→ 沒有固定的「保護時間」，改成「Hub 說沒有更多了就睡」：
 *      收到 Hub 的 node.sleep.settled 標記（hub_settled）而且已經醒著 EW_POWER_REDRAW_MS（讓待機頁重畫時鐘）→ LIGHT_SLEEP；
 *      舊 Hub 從不送標記，所以醒著超過 EW_POWER_SYNC_CAP_MS 一律睡（OTA 下載中例外：規則 1）。
 *      使用者叫醒的（碰螢幕；wake＝EW_WAKE_USER，或計時器醒來之後有過輸入）→ 醒來已滿而且最後一次輸入之後閒置也滿 EW_POWER_TOUCH_IDLE_MS（4 秒）才睡（標記不算數：使用者還在滑）；
 *      拖滑桿的接觸夠長，不需要更多時間，沒解鎖的碰觸 4 秒後回去睡，而且不為它開 Wi-Fi（電源迴圈：Wi-Fi 跟著鎖定狀態，解鎖才開）。
 *      深睡醒來的開機（EW_WAKE_BOOT）：至少醒著 EW_POWER_BOOT_LOCK_MS，之後同上。
 *      鎖定畫面還沒畫好（lock_ready＝0）：不睡（規則 3a）。
 *      計時器每 10 分鐘醒一次，最後一次被截短成剛好到深睡的時間點（睡醒就是 30 分鐘整，不會多睡到下一個 10 分鐘）。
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
#define EW_POWER_SLEEP_TIMER_S 600u         /* light sleep 的計時器：每 10 分鐘醒一次（待機頁時鐘每 10 分鐘更新一次） */
#define EW_POWER_SYNC_CAP_MS 20000u         /* 同步窗口（計時器醒來）的硬上限：Wi-Fi 重連（約 3–5 秒）＋連 Hub、宣告、收完排隊的東西；Hub 沒送 settled（舊 Hub、連不上）就用它收尾 */
#define EW_POWER_REDRAW_MS 4000u            /* 計時器醒來後至少醒著這麼久才能因為 settled 睡：待機頁要在這段時間重畫時鐘（排版＋電子紙刷新；睡前板子層會等面板鎖，刷新不會被切斷） */
#define EW_POWER_TOUCH_IDLE_MS 4000u        /* 使用者叫醒（碰螢幕）之後，最後一次輸入起算閒置這麼久才再睡：一次拖動解鎖用不到這麼久，輕點、短拖、碰一下就放的，4 秒後回去睡（舊版 15 秒） */
#define EW_POWER_BOOT_LOCK_MS 15000u        /* 深睡醒來的開機（落在鎖定畫面）：至少醒著這麼久（開機、畫待機頁要幾秒，使用者要看得到滑桿） */
#define EW_POWER_NEVER_SLEPT 0xFFFFFFFFu    /* since_wake_ms 的「從沒睡過」 */
#define EW_POWER_DEEP_MIN_DEFAULT 30u       /* 待機之後再閒置這麼久 → 深睡（SPEC §4.2 的 M，預設 30） */
#define EW_POWER_DEEP_MIN_MAX 1440u         /* 超過就夾住（輸入來自設定值，不信任）：一天 */
#define EW_POWER_DEEP_NEVER 0xFFFFFFFFu     /* deep_sleep_min 的「不深睡」（除錯或之後的設定用；light sleep 照舊） */

/* 低電量關機（照原廠 battery_uv_shutdown.cc，括號是原廠常數名）：電壓在 [VALID_MIN, SHUTDOWN) 且沒有在充電。 */
#define EW_BATT_SHUTDOWN_MV 3200u           /* kShutdownThresholdMv：低於它就關機 */
#define EW_BATT_VALID_MIN_MV 2500u          /* kValidVbatMinMv：低於它當成讀壞了，不關機 */
#define EW_BATT_CHARGING_MA 5               /* kChargingCurrentMa：電流「大於」它才算在充電 */
#define EW_BATT_NOTICE_MS 2000u             /* kWarningHoldMs：低電量畫面停多久再進關機流程 */
#define EW_BATT_CHECK_MS 1000u              /* 原廠每秒檢查一次（esp_timer 的 1 秒評估計時器） */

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
    int power_click;           /* 這一輪收到電源鍵短按（只在還沒待機時有意義；待機中的短按由呼叫端當成「叫醒」處理） */
    uint32_t standby_ms;       /* 進待機到現在多久（含睡著的時間）；還沒待機給 0 */
    uint32_t deep_sleep_min;   /* 待機之後多久深睡（分鐘）；0＝預設 30；EW_POWER_DEEP_NEVER＝不深睡 */
} ew_power_input;

enum { EW_WAKE_TIMER = 0, EW_WAKE_USER = 1, EW_WAKE_BOOT = 2 };

typedef enum { EW_POWER_STAY = 0, EW_POWER_ENTER_STANDBY = 1, EW_POWER_LIGHT_SLEEP = 2, EW_POWER_DEEP_SLEEP = 3 } ew_power_action;

typedef struct {
    ew_power_action action;
    uint32_t timer_s;          /* LIGHT_SLEEP 時的喚醒計時器（秒），其他為 0 */
} ew_power_decision;

ew_power_decision ew_power_next(const ew_power_input *in);

/* 醒著的時間算在哪一層（電源紀錄的 awake_ms 四個欄位；docs/design/metalio-power.md）：T0 時鐘每分鐘（第 2 階段才有）、T1 同步、T2 使用者、T3 維護（OTA）。
 * OTA 下載中 → T3；不在待機（使用者在用）→ T2；待機中使用者叫醒的 → T2；待機中計時器叫醒的 → T1。 */
#define EW_TIER_T0 0
#define EW_TIER_T1 1
#define EW_TIER_T2 2
#define EW_TIER_T3 3
int ew_power_tier(int in_standby, int wake_user, int ota_active);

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
