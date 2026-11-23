/* 電源政策（可攜純函式）：閒置 → 待機 → light sleep 的決定。沒有 ESP-IDF、FreeRTOS、Molt、時間來源——輸入全由呼叫端給，
 * 所以主機上可以逐條測（tests/test_metalio_power.py），裝置上由 main/power_main.cpp 接硬體。T10 會在這裡加深睡與低電量規則。
 * 規則（SPEC-METALIO §4.2、計畫 T4）：
 *   1. OTA 進行中、或前景 app 要求保持清醒：一律 STAY（不進待機、不睡）。
 *   2. 還沒待機：閒置滿 standby_min 分鐘（預設 3），或電源鍵短按 → ENTER_STANDBY（畫面保留最後一頁，T8 起顯示待機頁）。
 *   3. 已在待機：USB 接著 → STAY（light sleep 會讓內建 USB-Serial/JTAG 斷線，插著 USB 省電沒有意義，主控者也要序列埠）；
 *      剛從 light sleep 醒來不到 EW_POWER_WAKE_GRACE_MS → STAY（給 Wi-Fi 重連、Hub 補推畫面的時間，有上界）；否則 LIGHT_SLEEP，計時器每 10 分鐘醒一次。 */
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

typedef struct {
    uint32_t idle_ms;          /* 距離最後一次輸入（觸控、任何一顆鍵）多久 */
    uint32_t since_wake_ms;    /* 距離最近一次 light sleep 醒來多久；沒睡過給 EW_POWER_NEVER_SLEPT */
    uint32_t standby_min;      /* 待機分鐘；0＝預設 */
    int on_usb;                /* VBUS 有輸入 */
    int ota_active;            /* OTA 進行中 */
    int keep_awake;            /* 前景 app 要求保持清醒 */
    int in_standby;            /* 目前已經在待機 */
    int power_click;           /* 這一輪收到電源鍵短按（只在還沒待機時有意義；待機中的短按由呼叫端當成「叫醒」處理） */
} ew_power_input;

typedef enum { EW_POWER_STAY = 0, EW_POWER_ENTER_STANDBY = 1, EW_POWER_LIGHT_SLEEP = 2 } ew_power_action;

typedef struct {
    ew_power_action action;
    uint32_t timer_s;          /* LIGHT_SLEEP 時的喚醒計時器（秒），其他為 0 */
} ew_power_decision;

ew_power_decision ew_power_next(const ew_power_input *in);

#ifdef __cplusplus
}
#endif

#endif
