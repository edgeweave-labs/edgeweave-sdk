/* Debug Mode 的額度與 flash 節流（可攜純函式）：sys.debug 的狀態主人是裝置，開關、電池額度、誰開的存裝置的持久層
 * （板子層的 NVS），這裡只管「Now 怎麼算」：接電源時額度暫停、用電池才扣，扣到 0 或電量低於門檻自己關。
 * 沒有 ESP-IDF、沒有時間來源（秒數全由呼叫端給）、沒有大域記憶體，所以主機上可以逐條測（tests/test_ew_debugmode.py）。
 *
 * 持久化的是一個 ew_db_state 的純值（板子層自己決定怎麼存）：enabled、left_s、by／from、opened_at_s，
 * 外加 flash 每小時節流的桶（hour_bucket、sectors_this_hour）。重開機後板子層把存的值載回來餵給 ew_db_init，
 * 本模組接著同一份額度扣（板子層每 5 分鐘與電源切換時存一次，最多差 5 分鐘，規格接受）。
 *
 * flash 節流：每小時最多抹 12 個 sector（EW_DB_FLASH_SECTORS_PER_HOUR），跨重開機計算（桶存在持久值裡）；
 * 超過就不再寫 flash（RAM 的 sys.log 照收），回復在下一桶。板子層在真的抹 sector 前先問 ew_db_flash_allow。 */
#ifndef EW_DEBUGMODE_H
#define EW_DEBUGMODE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EW_DB_DEFAULT_MINUTES 30u        /* enable 沒給 minutes（或 ≤0）時的電池額度 */
#define EW_DB_MAX_MINUTES 240u           /* 電池額度上限（4 小時） */
#define EW_DB_LOW_BATT_PCT 20            /* 用電池時電量低於它就自動關（百分比；-1＝讀不到，不關） */
#define EW_DB_FLASH_SECTORS_PER_HOUR 12u /* flash 除錯 log 每小時最多抹幾個 sector */
#define EW_DB_BY_CAP 32u                 /* by 的容量（含 NUL）：主機使用者名、來源位址或「裝置本機」 */
#define EW_DB_FROM_CAP 16u               /* from 的容量（含 NUL）：cli／workbench／device */

#define EW_DB_FROM_DEVICE "device"       /* 在裝置上實體操作打開的（設定頁）：這個值只有裝置自己寫得進來，node_core 拒絕網路來的 enable 用它 */

typedef struct {
    int enabled;                     /* 現在開著嗎 */
    int32_t left_s;                  /* 電池額度剩幾秒（接電源時停在這裡不扣） */
    char by[EW_DB_BY_CAP];           /* 上次打開的人（從沒打開過是空字串） */
    char from[EW_DB_FROM_CAP];       /* 來源：cli／workbench／device（沒開過是空字串） */
    uint32_t opened_at_s;            /* 上次打開的時間（呼叫端給的秒：epoch 或單調秒，板子層一致即可） */
    int have_opener;                 /* by／from／opened_at_s 有沒有意義（從沒打開過＝0） */
    int last_on_power;               /* 上一次 tick 判定接電源與否，給「電源切換」偵測（板子層在切換時存一次） */
    uint32_t hour_bucket;            /* 現在是哪一個小時桶（now_s / 3600，呼叫端給的秒） */
    uint32_t sectors_this_hour;      /* 這一桶已經抹過幾個 sector（flash 節流） */
    int dirty;                       /* 有變動、該存回持久層了（enable／disable／電源切換／走到整分鐘） */
    int usb;                         /* USB 線上的電腦可以控制這台（usb_remote.c）：只有在裝置上開的（from＝EW_DB_FROM_DEVICE）才是 1；從 Hub 開的只有 log。關閉、到期都清掉；開著時 Hub 再 enable 一次不影響它 */
} ew_db_state;

/* 本次 tick 的結果。 */
enum {
    EW_DB_OK = 0,                    /* 還開著 */
    EW_DB_NONE = 1,                  /* 本來就沒開著 */
    EW_DB_EXPIRED_BUDGET = 2,        /* 電池額度扣到 0：已自動關（ew_db_state.enabled 已清） */
    EW_DB_EXPIRED_LOW_BATTERY = 3    /* 用電池時電量低於門檻：已自動關 */
};

/* 用持久層存的值把狀態裝起來（全零＝從沒開過）。 */
void ew_db_init(ew_db_state *st, const ew_db_state *persisted);

/* 打開（或覆蓋重開：重新給滿、紀錄改成這次的人）。minutes ≤0 用預設 30，>240 夾到 240。
 * 回剩餘額度（分鐘，向上取整）。 */
uint32_t ew_db_enable(ew_db_state *st, int32_t minutes, const char *by, const char *from, uint32_t now_s);

/* 關閉（誰開的都能關）；已關著也回 1。by／from 是關的人，留進紀錄。 */
int ew_db_disable(ew_db_state *st, const char *by, const char *from, uint32_t now_s);

/* 推進 dt_s 秒。on_vbus＝裝置判定的「接電源」（偵測不到由呼叫端給 0，當用電池）：
 * 接電源時額度暫停、不倒數；用電池才扣。扣到 0 或（用電池且電量 < EW_DB_LOW_BATT_PCT）就自動關並回原因。
 * 電源在這段時間內切換過（跟上次 tick 判定不同）標 dirty，板子層存一次。
 * batt_pct＜0＝讀不到電量，不因電量關。 */
int ew_db_tick(ew_db_state *st, uint32_t dt_s, int on_vbus, int batt_pct);

/* 剩餘額度（分鐘，向上取整；沒開著回 0）。 */
uint32_t ew_db_left_minutes(const ew_db_state *st);

/* flash 節流：這一桶還能不能再抹一個 sector？now_s 換桶時自動歸零（跨重開機：桶與計數都在持久值裡）。
 * 板子層真的抹之前呼叫 ew_db_flash_take（回 1＝准了、計數已加；0＝這一小時用完了，先不寫 flash）。 */
int ew_db_flash_allow(const ew_db_state *st, uint32_t now_s);
int ew_db_flash_take(ew_db_state *st, uint32_t now_s);

/* 小幫手：把字串抄進定長欄位（截斷、補 NUL）—板子層與測試共用同一份。 */
void ew_db_copy(char *dst, size_t cap, const char *src);

#ifdef __cplusplus
}
#endif

#endif /* EW_DEBUGMODE_H */
