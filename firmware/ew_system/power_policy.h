/* 電源政策（可攜純函式）：閒置 → 待機 → light sleep → 深睡的決定，與低電量關機的規則。沒有 ESP-IDF、FreeRTOS、Molt、時間來源——輸入全由
 * 呼叫端給，所以主機上可以逐條測（tests/test_metalio_power.py），裝置上由 main/power_main.cpp 接硬體。
 * 規則（SPEC-METALIO §4.2、計畫 T4）：
 *   1. OTA 進行中、或前景 app 要求保持清醒：一律 STAY（不進待機、不睡）。
 *   2. 還沒待機：閒置滿 standby_min 分鐘（預設 3），或電源鍵短按 → ENTER_STANDBY（畫面保留最後一頁，T8 起顯示待機頁）。
 *   3. 已在待機：USB 接著 → STAY（light sleep 會讓內建 USB-Serial/JTAG 斷線，插著 USB 省電沒有意義，主控者也要序列埠）；
 *      待機滿 deep_sleep_min 分鐘（預設 30；SPEC §4.2「再閒置 M 分鐘」）→ DEEP_SLEEP（醒來＝重開機）。先於下一條：到點就睡，不再等重連的保護時間；
 *      剛從 light sleep 醒來不到 EW_POWER_WAKE_GRACE_MS → STAY（給 Wi-Fi 重連、Hub 補推畫面的時間，有上界）；否則 LIGHT_SLEEP，計時器每 10 分鐘醒一次，
 *      最後一次被截短成剛好到深睡的時間點（睡醒就是 30 分鐘整，不會多睡到下一個 10 分鐘）。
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
#define EW_POWER_WAKE_GRACE_MS 45000u       /* 叫醒之後，至少醒著這麼久：Wi-Fi 重連（約 3–5 秒）＋連 Hub、宣告、讓 Hub 補推畫面或 OTA；萬一核心要等它的 30 秒重連間隔（醒來時系統計時沒有跳過睡眠時間的最壞情況）也夠 */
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
    int in_standby;            /* 目前已經在待機 */
    int power_click;           /* 這一輪收到電源鍵短按（只在還沒待機時有意義；待機中的短按由呼叫端當成「叫醒」處理） */
    uint32_t standby_ms;       /* 進待機到現在多久（含睡著的時間）；還沒待機給 0 */
    uint32_t deep_sleep_min;   /* 待機之後多久深睡（分鐘）；0＝預設 30；EW_POWER_DEEP_NEVER＝不深睡 */
} ew_power_input;

typedef enum { EW_POWER_STAY = 0, EW_POWER_ENTER_STANDBY = 1, EW_POWER_LIGHT_SLEEP = 2, EW_POWER_DEEP_SLEEP = 3 } ew_power_action;

typedef struct {
    ew_power_action action;
    uint32_t timer_s;          /* LIGHT_SLEEP 時的喚醒計時器（秒），其他為 0 */
} ew_power_decision;

ew_power_decision ew_power_next(const ew_power_input *in);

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
