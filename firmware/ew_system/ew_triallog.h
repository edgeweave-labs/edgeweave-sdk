/* 試開機的 log（可攜純函式）：新映像處於試用（pending verify：沒被標成有效就重開機，bootloader 會退回舊版）的整段時間，把這次開機的 log 另外存進一塊 flash 小區，
 * 不被遠端 log（RTC 的環形緩衝）擠掉。沒有 panic 的失敗（連不上 Wi-Fi 或 Hub、看門狗以外的軟體重開、斷電、驗證逾時）因此也留得下證據。
 *
 * 證據的主人是裝置：映像被標成有效（ew_tl_validate）就作廢；沒標成有效就重開機，之後（退回的）舊版開機讀得到，直到 Hub 存好、ack（ew_tl_ack）才清。
 * Hub 經契約的 sys.firmware.trial_log／ack_trial_log 讀（node_core 轉述）。這個檔案只管「log 文字 → flash 上的格式 → 讀回來」，沒有 ESP-IDF，主機上逐條測（tests/test_ew_triallog.py）：
 * flash 由呼叫者給（讀、寫＝只能把 1 寫成 0、抹一個 sector），板子層用 esp_flash，測試用會數次數的假 flash（NOR 的語意：寫不能把 0 變回 1）。
 *
 * 區域（呼叫者給的一塊 flash，4 KB 的整數倍，至少 5 個 sector）：
 *   sector 0   控制：page 0 這次試開機的標頭（身分、版本、映像 sha），page 1 有效章、page 2 結束章（含重置原因）、page 3 ack 章。每個章各占一個 page、只寫一次，所以「標成有效／結束／ack」
 *              都只是一次小寫入、沒有抹除。
 *   sector 1   開頭：這次開機最前面的 4080 位元組（一個 sector 的內容量），寫滿就不再動。
 *   sector 2…  環：其餘的 sector 輪流寫，寫到下一個 sector 才抹它；最後保存的量是（環的 sector 數 − 1）個 sector 以上。
 *   每個內容 sector 以 16 位元組的標頭開頭（魔術字、身分、序號、檢查碼）；內容是文字行（每行以 \n 結尾），沒寫的部分是 0xFF，所以 log 文字裡不會有 0xFF（寫入時換掉）。
 * 寫入量（壽命）：不是每一行都寫。RAM 暫存 EW_TL_BUF 位元組，湊滿一個 page（256 位元組）才寫一次，每個 page 只寫一次；整體用「權杖桶」限速：開機時有 EW_TL_BURST 位元組的額度（夠一次正常開機的 log），
 * 之後每秒補 EW_TL_RATE_BPS 位元組；額度用完就先不寫（log 留在遠端 log 的 RTC 環形緩衝，那裡一直在）。計畫內的重開機（ew_tl_pump 的 force）才無視額度把剩下的寫完。
 * 映像標成有效之後（ew_tl_validate）一個位元組都不再寫、也不再讀遠端 log。 */
#ifndef EW_TRIALLOG_H
#define EW_TRIALLOG_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EW_TL_SECTOR 4096u               /* flash 抹除單位 */
#define EW_TL_PAGE 256u                  /* 一次寫入的單位（同一個 page 只寫一次） */
#define EW_TL_HDR 16u                    /* 內容 sector 的標頭 */
#define EW_TL_PAYLOAD (EW_TL_SECTOR - EW_TL_HDR)
#define EW_TL_MIN_SECTORS 5u             /* 控制 1 ＋ 開頭 1 ＋ 環 3 */
#define EW_TL_MAX_SECTORS 16u
#define EW_TL_BUF 1024u                  /* RAM 暫存 */
#define EW_TL_VERSION 32u                /* 版本字串容量（含 NUL） */
#define EW_TL_APP 12u                    /* 映像 ELF sha256 前綴容量（含 NUL） */
#define EW_TL_RESET 16u                  /* 重置原因容量（含 NUL） */
#define EW_TL_BURST 32768u               /* 權杖桶容量（位元組）：開機時的額度 */
#define EW_TL_RATE_BPS 16u               /* 補充速率（位元組／秒）：卡住很久的試用，每天寫入量上限約 1.4 MB（約 340 次抹除，分散在環上） */
#define EW_TL_MARKER "=== boot #"        /* 遠端 log 每次開機的第一行（契約 sys.log）：只存這次開機的行，從它開始 */

typedef struct {
    void *ctx;
    int (*read)(void *ctx, uint32_t off, void *buf, size_t len);              /* 0＝成功；off 從這塊區域的開頭算 */
    int (*write)(void *ctx, uint32_t off, const void *buf, size_t len);       /* 0＝成功；只把 1 寫成 0，呼叫者保證寫的地方已抹過；一次不跨 page */
    int (*erase)(void *ctx, uint32_t off);                                   /* 0＝成功；抹 off 開始的一個 sector（off 是 EW_TL_SECTOR 的倍數） */
    uint32_t size;                                                           /* 區域大小（EW_TL_SECTOR 的整數倍） */
    int (*erase_gate)(void *ctx);                                          /* 可為 NULL：內容 sector 抹除前的閘（除錯 log 的每小時上限）。回 0＝這一輪先不抹、晚點再來（不算 io_error、不寫壞）；NULL＝永遠准。控制 sector 的抹除不經過這道閘。 */
} ew_tl_flash;

/* 遠端 log 的讀取（和 node_core 的 log_tail 同語意，文字是「整行、每行以 \n 結尾」串在一起）：回序號 after 之後的行（after＝0、epoch＝0 從最舊的開始）；has_after 永遠是 1。
 * 回 0＝成功。out 填：len（text 裡的位元組）、next（下一次的 after）、epoch、dropped（中間被蓋掉幾行）、more（後面還有）。 */
typedef struct {
    uint32_t len, next, epoch, dropped;
    int more;
} ew_tl_chunk;
typedef int (*ew_tl_source)(void *ctx, int has_after, uint32_t after, uint32_t epoch, char *text, size_t cap, ew_tl_chunk *out);

typedef struct ew_tl {
    ew_tl_flash fl;
    uint32_t ring_n;                    /* 環有幾個 sector */
    int active;                         /* 這次開機正在試用、log 還在寫 */
    uint32_t id;                        /* 這次試開機的身分（不為 0） */
    uint32_t wsec, wp, seq;             /* 正在寫的 sector 號、sector 內位置、序號（開頭 1，環從 2） */
    int need_erase;                     /* wsec 還沒抹（第一次寫它才抹，不白抹） */
    char buf[EW_TL_BUF];
    uint32_t buf_len;
    uint32_t tokens, acc;               /* 權杖桶：位元組、毫秒×速率的餘數 */
    uint32_t last_ms, last_data_ms;     /* 上一次 pump、上一次收到新文字的時間（毫秒，無號相減） */
    int have_ms;
    uint32_t phase;                     /* 0＝掃描遠端 log 找這次開機的分隔行；1＝從那裡複製 */
    int trim, mc_set;                   /* trim：下一頁要丟掉分隔行之前的；mc_set：掃描時找到了分隔行 */
    uint32_t after, epoch;              /* 遠端 log 的游標 */
    uint32_t mc_after, mc_epoch;        /* 最後一個分隔行所在那一頁的起點 */
    int io_error;                       /* flash 出過錯：這次不再寫（不拖垮系統） */
} ew_tl;

typedef struct {
    uint32_t id;
    char version[EW_TL_VERSION];
    char app[EW_TL_APP];
    char reset[EW_TL_RESET];            /* 這次試開機怎麼結束的（之後那次開機的重置原因）；不知道是空字串 */
    uint32_t size;                      /* 整份 log 的位元組數（含寫入時為了對齊 page 留的空洞，上限的估計） */
    uint32_t omitted;                   /* 中間被環蓋掉的位元組數；0＝全部都在 */
    uint32_t len;                       /* 這一頁 text 的位元組數 */
    uint32_t next;                      /* 下一頁的 offset */
    int more;
} ew_tl_page;

size_t ew_tl_sizeof(void);

/* 設定 flash；區域不合規格（大小不是 sector 的整數倍、小於 EW_TL_MIN_SECTORS、大於 EW_TL_MAX_SECTORS）回 -1，之後所有呼叫都是空操作。 */
int ew_tl_init(ew_tl *t, const ew_tl_flash *fl);

/* The running image is not on trial and app is its ELF sha256 prefix: call it before ew_tl_end_previous. A log that no boot has ended and that is about this very image is the log of a boot that went well: the
 * bootloader was told to keep the image and the power went before ew_tl_validate could say so here. It is void (1 = one was). A trial that failed is read by the image before it, which has another app. */
int ew_tl_running_valid(ew_tl *t, const char *app);

/* 開機時先呼叫：上一次試開機若沒被標成有效、沒結束過、沒被 ack，現在這次開機就是它的結局，把 reset（這次開機的重置原因）寫成結束章。回 1＝現在有一份證據在，0＝沒有。 */
int ew_tl_end_previous(ew_tl *t, const char *reset);

/* 這次開機是試用（映像還沒被標成有效）：開一份新的（取代舊的，不留兩份）。version、app 是這個映像的版本與 ELF sha256 前綴。回 0＝成功。 */
int ew_tl_begin(ew_tl *t, const char *version, const char *app, uint32_t now_ms);

/* 把遠端 log 新增的行存進 flash（受權杖桶限制）。force＝計畫內的重開機前：無視額度，把剩下的都寫完（仍是整頁寫、每頁一次）。沒在試用中什麼都不做（不讀 log、不寫 flash）。
 * 回這一次寫了幾個位元組（程式寫入的 page 數 × EW_TL_PAGE）。 */
uint32_t ew_tl_pump(ew_tl *t, uint32_t now_ms, ew_tl_source src, void *sctx, int force);

/* 映像被標成有效：這次開機成功，log 作廢（寫有效章）並停止。之後呼叫都是空操作。回 0＝成功或本來就沒在試用。 */
int ew_tl_validate(ew_tl *t);

/* 讀還沒被 ack 的證據。回 1＝有（pg 填好，buf 放從 offset 起的整行文字，最多 cap 位元組，pg->len 是實際長度）；0＝沒有（沒有、已作廢、已 ack、或這次開機還在試用中）；-1＝讀不出來。
 * offset 是整份 log 的位元組位置（用上一頁的 next）；超過尾端時回 1 與空的一頁。不改任何東西。 */
int ew_tl_read(ew_tl *t, uint32_t offset, char *buf, size_t cap, ew_tl_page *pg);

/* 清掉 id 對得上的那一份（寫 ack 章，沒有抹除）：回 1＝清了；0＝現在沒有、或現在的是另一份；-1＝寫不進去。 */
int ew_tl_ack(ew_tl *t, uint32_t id);

#ifdef __cplusplus
}
#endif

#endif
