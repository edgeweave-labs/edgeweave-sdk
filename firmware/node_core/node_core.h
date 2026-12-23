#ifndef NODE_CORE_H
#define NODE_CORE_H
/*
 * EdgeWeave 節點核心（可攜 C）。不含任何 ESP-IDF／FreeRTOS／socket 標頭、不配置 heap：
 * 所有平台相關的事都經由 node_platform 這一張函式表。Linux 版（firmware/host）與 ESP-IDF 版（firmware/idf/epd154g）
 * 編同一份。連線層用 BorrowLink（deps/borrowlink：session、Message profile、stream binding、adapters/common/bl_driver）；
 * display.scene 的 validate／render 直接用 scene/weave_scene.c（和模擬器同一份原始碼）。
 *
 * 一次「醒來」是 node_run_cycle()：連線 → 認證 → 能力宣告 → 發布「醒了」→ 等 app 的 show／hint → 回覆 → 睡。
 * 規則見 docs/sleep-cycle.md。
 */
#include <stddef.h>
#include <stdint.h>

#include <bl_driver.h>
#include <weave_contract.h>
#include <weave_scene.h>

#include "node_refresh.h"
#include "node_sha256.h"
#include "touch_cal.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NODE_RECV_TIMEOUT (-2)

/* 醒來的原因（和契約的 WakeReason 同順序：first_boot、timer、button、other） */
enum { NODE_WAKE_FIRST_BOOT = 0, NODE_WAKE_TIMER = 1, NODE_WAKE_BUTTON = 2, NODE_WAKE_OTHER = 3 };
/* 電池模式（owner 裁示 R10）：螢幕亮著就不收尾這一輪、不深睡，連線一直開著（供電來源不影響：USB 與電池一樣），
 * 直到螢幕滅（閒置到時或 off）；閒置設成永不（0）時，只有靠電池（wired_present 回 0）才封頂在這個秒數，忘了關的螢幕不會把電池耗光。 */
#define NODE_BATTERY_IDLE_CAP_S 300u
/* 會睡的螢幕在 hold 中收到 show 之後，等多久沒有新的請求才上屏（node_config.present_settle_ms 的預設）。
 * 要比 Hub 換頁時「show 之後的 hold」那一則晚（它在 show 回覆之後幾毫秒內就到）、也要比連按幾下鍵時 Hub 連續送 show 的間隔久一點，
 * 又不能讓畫面等太久（相對於約 20 秒的整頁刷新，不到 1 秒可以忽略）。 */
#define NODE_PRESENT_SETTLE_MS 800u
/* display.backlight.idle 實際用的秒數：req_s 是 app 設的值（0＝永不）；on_battery 為真且 cap_s 不為 0 時，0 換成 cap_s，其他照舊。
 * 純函式，平台層（韌體、主機版）的閒置計時都用它，封頂規則只有這一處。 */
static inline uint32_t node_idle_effective_s(uint32_t req_s, int on_battery, uint32_t cap_s)
{
    return (req_s == 0u && on_battery && cap_s != 0u) ? cap_s : req_s;
}

/* 場景的來源與閘門（scene_gate）：REMOTE＝Hub 經網路送來的 display.scene.show；LOCAL＝本機經 node_local_call 呼叫 */
enum { NODE_ORIGIN_REMOTE = 0, NODE_ORIGIN_LOCAL = 1 };
/* scene_gate 的回傳：PASS＝照常渲染；STASH＝照常驗證、回覆成功，但不渲染，原始場景交給 scene_stash */
enum { NODE_GATE_PASS = 0, NODE_GATE_STASH = 1 };

/* 感測器種類（BATTERY_MV 是同一個電池能力的原始毫伏數給校準用） */
enum { NODE_SENSOR_TEMP = 0, NODE_SENSOR_HUMIDITY = 1, NODE_SENSOR_BATTERY = 2, NODE_SENSOR_BATTERY_MV = 3 };

/* ---- 板子描述（由 firmware/tools/gen_board.py 從 boards 目錄的 toml 產生；板子資料只有那一份） */
typedef struct {
    const char *id;
    const char *kind;
    const uint8_t *spec;              /* 這個能力的 spec，CBOR map（node.sleep 例外：核心依設定自己寫） */
    size_t spec_len;
    const char *const *data;          /* 數據點名稱（依契約的順序），topic 由核心從 0x0100 起依序分配 */
    unsigned ndata;
    const char *const *methods;       /* 韌體實作的方法 */
    unsigned nmethods;
} node_cap_desc;

typedef struct {
    const char *board;                /* 宣告裡的 board 欄 */
    const node_cap_desc *caps;
    unsigned ncaps;
    weave_spec scene;                 /* display.scene 的規格（渲染用） */
    const char *screen_cap_id;        /* NULL＝這塊板子沒有螢幕（scene 全 0） */
    int emissive;                     /* 1＝螢幕自己發光（LCD／OLED）：開機畫面是黑的，framebuffer 的空白色用 black（boards toml 的 spec.emissive） */
    unsigned ghost_low;               /* 殘影債的低門檻：大更新時全螢幕最大的格子債到這裡就搭便車整頁（boards toml 的 spec.ghost_low，契約 display.scene.spec.ghost_low；node_refresh.h） */
    unsigned ghost_hard;              /* 殘影債的高門檻：小更新碰到的格子債到這裡就整頁；0＝這塊板子不支援局部刷新（spec.ghost_hard） */
    int partial_clean;                /* 1＝沒變但債到了低門檻，醒來時整頁一次洗掉（給不會在使用者眼前更新的板子；spec.partial_clean）；0＝沒變就不刷 */
    unsigned partial_area_pct;        /* 單次局部的改變外框最多佔整頁幾％（spec.partial_area_pct）；0＝預設 50；100 以上＝不限 */
    int clean_fast;                   /* 1＝清殘影的整頁用快速整頁（spec.clean_fast；板子的 display_present_ex 看 node_present.fast） */
    const char *sdk_version;          /* Manifest.sdk_version：編譯這塊板子標頭時的 SDK 版別（gen_board 從 SDK git 短雜湊讀；NULL＝不送）；Hub 只記錄不用於門禁，能力以 caps 宣告為準 */
    int keeps_picture;                /* 1 = the picture of the panel is kept in flash (the store "fb" and its marker). Decided in one place, board_build.py picture_bytes, which also gives the board the partition for it
                                       * (EW_HAS_FBSTORE): a screen that lights itself is dark after a restart, so nothing is kept for it, and nothing may be written where there is no room made */
} node_board;

/* ---- sys.log 的讀取結果（平台的 log_tail 填；欄位語意同契約 sys.log.tail） */
typedef struct {
    uint32_t seq;
    uint16_t off;                     /* 在 text 區的位置 */
    uint16_t len;                     /* 不含結尾 NUL */
} node_logline;

typedef struct {
    uint32_t count;                   /* 這次給了幾行 */
    uint32_t epoch;
    uint32_t next;
    uint32_t dropped;
    int more;
    int reset;
} node_logread;

/* ---- sys.firmware.last_crash 的讀取結果（平台的 crash_last 填；文字由 firmware/ew_system/panic_record.c 的 ew_panic_format 編，容量與它一樣） */
#define NODE_CRASH_LINES 6u              /* = EW_PANIC_LINES */
#define NODE_CRASH_LINE 120u             /* = EW_PANIC_LINE（含結尾 NUL） */
typedef struct {
    uint32_t id;                      /* 這一次當機的身分（不為 0，ew_panic_id）；ack_crash 帶它回來 */
    int same_image;                   /* 1＝當機的映像就是正在跑的；0＝是別的映像（新版當機、bootloader 退回舊版）；-1＝不知道 */
    uint32_t count;                   /* lines 有幾行 */
    char lines[NODE_CRASH_LINES][NODE_CRASH_LINE];
} node_crash;

/* ---- sys.firmware.trial_log 的讀取結果（平台的 trial_read 填；格式與容量由 firmware/ew_system/ew_triallog.h 管，欄位一一對應 ew_tl_page） */
#define NODE_TRIAL_VERSION 32u           /* = EW_TL_VERSION */
#define NODE_TRIAL_APP 12u               /* = EW_TL_APP */
#define NODE_TRIAL_RESET 16u             /* = EW_TL_RESET */
typedef struct {
    uint32_t id;                      /* 這份證據的身分（不為 0）；ack_trial_log 帶它回來 */
    char version[NODE_TRIAL_VERSION]; /* 試開機那個映像的版本 */
    char app[NODE_TRIAL_APP];         /* 它的 ELF sha256 前綴 */
    char reset[NODE_TRIAL_RESET];     /* 這次試開機怎麼結束的（之後那次開機的重置原因）；不知道是空字串 */
    uint32_t size;                    /* 整份 log 的位元組數 */
    uint32_t omitted;                 /* 中間被環蓋掉的位元組數 */
    uint32_t len;                     /* 這一頁文字的位元組數（整行，每行以 \n 結尾） */
    uint32_t next;                    /* 下一頁的 offset */
    int more;
} node_trial;

/* ---- sys.debug 的狀態與除錯 log 讀取結果（平台的 debug_* 填；形狀同 node_trial，boot 取代 version／app／reset）---- */
#define NODE_DEBUG_BY 32u                /* by 的容量（含 NUL） */
#define NODE_DEBUG_FROM 16u              /* from 的容量（含 NUL） */
typedef struct {
    int enabled;                     /* 現在開著嗎 */
    int on_power;                    /* 平台判定的接電源與否（偵測不到給 0） */
    uint32_t budget_left_min;        /* 電池額度剩幾分鐘 */
    char by[NODE_DEBUG_BY];          /* 上次打開的人；have_opener＝0 時是空字串 */
    char from[NODE_DEBUG_FROM];      /* 來源 */
    uint32_t at;                     /* 上次打開的時間（epoch 秒或單調秒，平台一致即可） */
    int have_opener;
    int have_flash;                  /* flash_used／flash_size 有意義時＝1 */
    uint32_t flash_used, flash_size;
    int usb;                         /* USB 線上的電腦現在可以控制這台（只有在裝置上開的才會）；只回給本機呼叫：舊 Hub 的嚴格驗證不認識這個欄位 */
} node_debug_status;

typedef struct {
    uint32_t id;                      /* 這一段的身分（不為 0）；ack_log 帶它回來 */
    uint32_t boot;                    /* 這一次開機的序號（boots） */
    uint32_t size;                    /* 整段 log 的位元組數 */
    uint32_t omitted;                 /* 中間被環蓋掉的位元組數 */
    uint32_t len;                     /* 這一頁文字的位元組數（整行，每行以 \n 結尾） */
    uint32_t next;                    /* 下一頁的 offset */
    int more;
} node_debug_log;

/* ---- display_present_ex 的刷新指示（node_refresh_decide 的結果）：整頁或局部 */
typedef struct {
    int partial;                      /* 1＝只驅動 rect 這個視窗；0＝整頁（rect 就是整頁） */
    node_rect rect;                   /* 改變的外框（沒對齊；板子自己依面板的限制放大，例如 E1002 的 x 要 8 的倍數） */
    unsigned ghost;                   /* 這一次刷新之後，全螢幕最大的格子殘影債（整頁＝0；log 用） */
    int fast;                         /* 整頁時：1＝清殘影，板子可以用快速整頁（只有板子宣告 clean_fast 才會是 1）；板子沒有快速整頁就當一般整頁 */
    int late_end;                     /* 1 = the person turned the quick start off (node_set_quick_start): a panel layer that cleans up as soon as the panel stops leaves that to the next refresh. A layer that has no such step ignores it */
    int nowait;                       /* 1 = the panel may still be moving when the call returns (only for a platform with display_settle): the pixels are taken over, the caller goes on, display_settle says how it ended */
} node_present;

/* 最近一次交給面板的刷新的紀錄（node_last_present）：量測「輸入→畫完→刷新開始→刷新結束」用 */
#define NODE_LIT_KEEP 8u              /* how many finished pictures node_shown_at remembers */
typedef struct {
    unsigned seq;                     /* 第幾次刷新（開機算起，每次交給面板加一） */
    uint32_t t_draw;                  /* 平台 now_ms：app 的畫面（場景）剛畫進 framebuffer 的時間（本機 show 回來；沒有就等於 t_start） */
    uint32_t t_start, t_end;          /* 平台 now_ms：呼叫 display_present 之前、面板刷完。面板還在動的時候（node_panel_moving）t_end 先等於交給面板的時間 */
    int partial;                      /* 1＝局部 */
    int why;                          /* NODE_WHY_* */
    int fast;                         /* 快速整頁 */
    unsigned area_pct;                /* 改變的外框佔整頁幾％ */
    unsigned ghost;                   /* 決策當下全螢幕最大的格子殘影債 */
    node_rect rect;
} node_present_stat;

/* ---- sys.clock.now 的結果（欄位語意同契約 sys.clock.now）；source 是字串常數："rtc"、"sntp"、"none" */
typedef struct {
    int64_t epoch;                    /* UTC 的 Unix 秒 */
    int tz_offset_min;                /* 時區，東為正 */
    int y, mo, d, h, mi, s;           /* 換成該時區的本地時間（mo 1–12、d 1–31） */
    int wday;                         /* 0＝星期日 … 6＝星期六 */
    const char *source;
} node_clock;

/* 一個種類（契約 LatKind）一個階段（LatPhase）的延遲直方圖：hist[i] 是落在第 i 桶的次數（桶界在契約 [latency] bounds_ms，WEAVE_LAT_BOUNDS_MS），max 是最長的一次（毫秒）。
 * 節點端只記直方圖與最大值，百分位由 Hub 合併各筆之後才算（直方圖可以相加，百分位不行）。 */
typedef struct {
    uint32_t hist[WEAVE_LAT_BUCKETS];
    uint32_t max;
} node_lat_stat;

typedef struct {
    node_lat_stat stat[WEAVE_LATKIND__COUNT][WEAVE_LATPHASE__COUNT];
    uint32_t why[WEAVE_LATKIND__COUNT][WEAVE_LATWHY__COUNT];   /* how many refreshes of each kind of interaction were of each class (contract LatWhy: partial, debt, piggyback, page) */
} node_lat_record;

#define NODE_IP_LOG 8u                  /* the windows' time-to-IP records one power record carries (PowerRecord.ip) */

/* 電源紀錄（node.sleep.woke 的 power 欄位，契約 PowerRecord）：自開機起累計的值，Hub 用同一次開機裡相鄰兩筆相減。
 * awake_ms 分四層：[0]＝T0 時鐘每分鐘、[1]＝T1 同步、[2]＝T2 使用者、[3]＝T3 維護（OTA 等）。pct、vbus 為 -1＝讀不到。 */
typedef struct {
    uint32_t mv;
    int pct;
    int vbus;
    uint32_t awake_ms[4];
    uint32_t asleep_ms;
    uint32_t ticks;
    uint32_t syncs;
    uint32_t wakes;                   /* 自開機起從 light sleep 醒來的次數（契約 PowerRecord.wakes） */
    uint32_t wifi_ms;                 /* 自開機起 Wi-Fi 無線電開著的毫秒（契約 PowerRecord.wifi_ms） */
    int has_win;                      /* 1＝平台回報同步窗口的統計（下面三項）：syncs_ok 與 ip 這兩個欄位才送；0（預設）＝舊平台，record 照舊 */
    uint32_t syncs_ok;                /* 自開機起，同步窗口（syncs）之中有幾個真的連上了 Hub（契約 PowerRecord.syncs_ok） */
    uint32_t ip_n;                    /* 自上一次成功回報以來，最近幾個窗口拿到 IP 的紀錄（契約 PowerRecord.ip；最舊的在前，最多 NODE_IP_LOG） */
    uint32_t ip_ms[NODE_IP_LOG];      /* 無線電啟動到拿到 IP 花的毫秒 */
    int ip_direct[NODE_IP_LOG];       /* 1＝直連上次的基地台（沒有掃描） */
    node_lat_record lat;              /* 互動延遲（契約 PowerRecord.lat）：不是累計值，是自上一次成功回報以來的量；全 0＝這段期間沒有互動，woke 不帶 lat */
    int has_current;                  /* 1＝這次量到了電池電流（current_ma 有意義；契約 PowerRecord.current_ma，放電為負、充電為正） */
    int current_ma;
} node_power_record;

/* ---- 一輪連線沒成功的原因（woke 的 fail_log，契約 FailCode／FailEntry）：RAM 裡最近幾筆，不寫 flash；成功送出 woke 之後清掉（Hub 已經收到）。
 * code 是 WEAVE_FAILCODE_*，ms 是那一輪從開始到失敗花了幾毫秒。failures（持久）數的是失敗的輪數，這裡是「這一次開機、自上次回報以來」的原因，所以兩者的數目可以不同。 */
#define NODE_FAIL_LOG 8u
typedef struct {
    uint8_t code;
    uint8_t step;                     /* WEAVE_FAILSTEP_*: how far the round got (WEAVE_FAILSTEP_UNKNOWN = the platform did not say) */
    int32_t raw;                      /* the raw reason code (the radio's disconnect reason, an errno); 0 = none */
    uint32_t ms;
} node_fail;

#define NODE_GATE_WAIT_MS 1000           /* node_cycle_once asks net_gate for at most this long at the start of a round */

/* ---- 平台函式表 */
/* ---- 向別的節點與 Hub 借能力（裝置上的 app 用的）
 * node_core 是裝置上唯一和 Hub 說話的地方：app 要呼叫別的節點（或 Hub 自己）的能力、訂閱別的節點的數據點，系統層（firmware/ew_system/remote.c）把請求交給 node_core，
 * node_core 照契約的 RpcRequest 與 BorrowLink 的 SUBSCRIBE 送出，收到的回覆與數據點再交還。node_core 不知道請求是誰的、為什麼：綁定、權限、離線的判斷都在 Hub 與系統層。 */
enum { NODE_REMOTE_CALL = 1, NODE_REMOTE_SUBSCRIBE = 2, NODE_REMOTE_UNSUBSCRIBE = 3 };
#define NODE_REMOTE_PENDING 8            /* 同時等回覆的呼叫最多幾個（滿了就不再取下一個請求，留在系統層排隊） */
#define NODE_REMOTE_TIMEOUT_MS 120000u   /* 呼叫等回覆的上限（Hub 自己有逾時，這是節點端的保險） */
typedef struct {
    int op;                           /* NODE_REMOTE_* */
    uint32_t token;                   /* 系統層自己的識別（CALL 的回覆帶回來；訂閱不用） */
    uint64_t node;                    /* CALL：目標節點（Hub 自己也是一個節點）；SUBSCRIBE／UNSUBSCRIBE：數據點的來源節點 */
    const char *cap;                  /* CALL：能力 id */
    const char *method;               /* CALL */
    const uint8_t *args;              /* CALL：CBOR map（沒有就是空 map） */
    size_t args_len;
    const char *app_id;               /* CALL：發出呼叫的 app 的身分（NULL 或 ""＝系統自己的，不帶）；Hub 的權限以 app 為單位 */
    const char *app_version;
    uint32_t app_contract;
    uint16_t topic;                   /* SUBSCRIBE／UNSUBSCRIBE：數據點的 topic */
    int latest;                       /* SUBSCRIBE：1＝LATEST（新訂閱立刻拿到最後一筆），0＝ONLINE_ONLY（輸入事件，不補舊的） */
} node_remote_req;

typedef struct {
    void *ctx;
    /* 網路：net_connect 做完「連上區網＋連上 Hub 的 TCP」；0 成功。 */
    int (*net_connect)(void *ctx);
    /* net_fail（可為 NULL＝原因不明，記成 WEAVE_FAILCODE_OTHER）：net_connect 回非 0 之後問一次，回 WEAVE_FAILCODE_*（為什麼連不上：沒有網路、密碼不對、沒拿到 IP、Hub 拒絕或沒回應、同步窗口到了…）。
     * 連線之後的失敗（session、認證、宣告、中途斷線）node_core 自己知道，不問平台。node_core 只記下來隨 woke 送出，不依它做任何決定。 */
    int (*net_fail)(void *ctx);
    /* net_fail_detail（可為 NULL＝平台不說）：net_connect 回非 0 之後和 net_fail 一起問：這一輪做到哪一步（WEAVE_FAILSTEP_*：掃描、連基地台、拿 IP、連 Hub）與原始原因碼（無線電的斷線原因碼、連線的 errno；沒有填 0）。
     * 連上網路之後的步驟（session、認證、宣告、中途斷線）node_core 自己知道，不問平台。node_core 只記下來隨 woke 送出，不依它做任何決定。 */
    int (*net_fail_detail)(void *ctx, int *step, int *raw);
    /* net_window（可為 NULL＝每一輪各算一個窗口）：這一輪是在哪個同步窗口裡（不透明的編號，不同的窗口編號不同；電池板子給無線電這一次開著的編號）。試用中的新映像要退回時，證據算的是「幾個窗口」，不是「幾輪」：
     * 一個窗口裡試了好幾輪也只是一個窗口。 */
    uint32_t (*net_window)(void *ctx);
    /* trial_busy（可為 NULL＝隨時可以）：試用中的新映像要退回時，先問平台現在可不可以重開機：0＝可以；非 0＝使用者正在用，這一輪先不動（下一次失敗再問）。 */
    int (*trial_busy)(void *ctx);
    /* net_gate（可為 NULL＝連線隨時可以用）：「現在可不可以碰網路」只有平台說了算（電池板子上是電源迴圈：無線電關著、同步窗口之外就是不可以）。
     * node_core 每一輪開頭問一次：回 0（最多等 timeout_ms，等無線電開）＝這一輪不開始，node_cycle_once 什麼都不動就回 0——不連線、不記失敗（failures、woke.fail_log、試用映像的失敗輪數都不加）、不退避、
     * 不動畫面。回 1＝開始這一輪，從這裡起的失敗都是真的失敗（無線電開著，試過了）。沒有「連線核心自己每隔幾秒再試一輪」這回事：鎖定睡著時沒有無線電，這種一輪不是失敗，是不存在。
     * 平台在無線電開了之後要叫醒正在 wired_wait 裡等的核心（回 1），核心才馬上開始這一輪，不用等完它自己的待命時間。timeout_ms 是等的上限，平台可以回得更早。 */
    int (*net_gate)(void *ctx, int timeout_ms);
    int (*net_send)(void *ctx, const uint8_t *bytes, size_t n);                       /* 0 成功 */
    int (*net_recv)(void *ctx, uint8_t *buf, size_t cap, int timeout_ms);             /* >0 位元組、0 對方關閉、<0 錯誤、NODE_RECV_TIMEOUT */
    void (*net_close)(void *ctx);
    uint32_t (*now_ms)(void *ctx);                                                    /* 單調時間（毫秒，會繞回） */
    int (*random)(void *ctx, void *buf, size_t n);                                    /* 0 成功 */
    /* 把 framebuffer（每像素 1 byte，palette 索引）交給面板；會阻塞到刷新完成。 */
    int (*display_present)(void *ctx, const uint8_t *fb, int width, int height);
    /* 同上，但帶刷新指示（可為 NULL＝不支援局部刷新）：給了就一律用它（整頁也是），info 一定有；沒給就用 display_present、一律整頁。
     * 板子宣告了 spec.ghost_hard 卻沒給這個函式，核心不會要求局部刷新。局部時 fb 仍是完整的新畫面，rect 是要驅動的外框。 */
    int (*display_present_ex)(void *ctx, const uint8_t *fb, int width, int height, const node_present *info);
    /* A panel that can move on its own while the caller goes on (may be NULL: every present blocks until the panel is done). Then display_present_ex with info->nowait returns once the pixels are handed over, and
     * this tells about that refresh: 1 = still moving (only when wait is 0), 0 = it ended well, or there was none, -1 = it failed (told once: the next refresh is a full one). wait = 1 blocks until it ended.
     * *ended (may be NULL) = the now_ms at which the panel stopped. Every other thing the platform does with the panel (a present, a sleep, the power-off screen) waits for a refresh in flight by itself. */
    int (*display_settle)(void *ctx, int wait, uint32_t *ended);
    /* The picture in pieces, for a self-lit screen on a chip that has no room for a whole framebuffer (width*height bytes): rows y to y+rows-1, one byte per pixel, from the top down; blocks until the pixels are
     * no longer needed. 0 = sent. node_core uses it, and neither of the two above, when node_init got a framebuffer smaller than the screen (at least one row): a scene is drawn and sent when it is shown,
     * and no picture is kept, so display.scene.snapshot is not announced and the offline marker is not drawn. NULL = this board has a whole framebuffer. */
    int (*display_rows)(void *ctx, const uint8_t *px, int width, int y, int rows);
    /* 小量持久資料（NVS）：get 回傳長度或 -1；put 回傳 0 成功。 */
    int (*store_get)(void *ctx, const char *key, void *buf, size_t cap);
    int (*store_put)(void *ctx, const char *key, const void *buf, size_t len);
    int (*read_sensor)(void *ctx, int which, double *value);                          /* 0 成功 */
    int (*wake_reason)(void *ctx);                                                    /* NODE_WAKE_* */
    /* 這次開機的診斷資訊（可為 NULL＝不回報；woke 就不帶 reset／boot）。*reset 填契約 ResetReason 裡的名字
     * （字串常數，不知道就填 NULL）；*boot 填第幾次開機（裝置上保存 log 的記憶體斷電後歸 1，之後每開機加 1；0＝不知道）。 */
    void (*boot_info)(void *ctx, const char **reset, uint32_t *boot);
    /* 電源紀錄（可為 NULL＝不回報；woke 就不帶 power）：填 *out 並回 0，讀不到回非 0。每次發布 woke 時呼叫一次。 */
    int (*power_record)(void *ctx, node_power_record *out);
    /* 上面那筆電源紀錄已經送出（woke 發布成功）之後呼叫一次（可為 NULL）：紀錄裡「這一段」的量（lat）在這之後才可以歸零；woke 沒送成就不呼叫，下一次的紀錄會連這一段一起帶。 */
    void (*power_record_sent)(void *ctx);
    int (*poll_button)(void *ctx);                                                    /* 0 沒有；否則 1 down、2 up、3 click、4 long（可為 NULL） */
    /* 多顆按鍵（可為 NULL）：板子宣告了幾個 input.button 能力就有幾顆，key 是依宣告順序從 0 起算的第幾顆，
     * 事件發在那個能力自己的 topic 上。有事件回 1 並填 *key 與 *code（同 poll_button：1 down、2 up、3 click、4 long），否則回 0。
     * 給了 poll_key 就不再呼叫 poll_button。 */
    int (*poll_key)(void *ctx, int *key, int *code);
    /* 按鍵喚醒（wake_reason＝NODE_WAKE_BUTTON）時是哪一顆叫醒的（可為 NULL）：0 起算；-1＝不知道（當作第 0 顆）。
     * 核心在醒來之後補發那一顆的 down、up、click（板子醒來時按鍵多半已經放開，平台看不到它）。 */
    int (*wake_key)(void *ctx);
    /* actuator.led（可為 NULL；板子寫了 actuator.led 卻沒給：不宣告給 Hub，本機叫到回 no_led）：color 已由核心對能力 spec 的 colors 檢查過，on 是 1／0。0 成功。 */
    int (*led_set)(void *ctx, const char *color, int on);
    /* audio.tone（可為 NULL；板子寫了 audio.tone 卻沒給：不宣告給 Hub，本機叫到回 no_tone）：hz（NODE_TONE_HZ_MIN 到 NODE_TONE_HZ_MAX）、
     * ms（1 到 NODE_TONE_MS_MAX）已由核心檢查。阻塞到響完。0 成功。 */
    int (*tone_play)(void *ctx, int hz, int ms);
    /* 觸控：0 沒有事件；否則 kind 是 1 tap、2 down、3 move、4 up（和契約的 TouchKind 同順序），x、y 是觸控座標。 */
    int (*poll_touch)(void *ctx, int *kind, int *x, int *y);                        /* 可為 NULL（沒有觸控的板子） */
    /* 傳輸層一個 frame 的 payload 上限（BLE 這種小 MTU 用）：回 0 就用預設 NODE_MY_MAX_RX。
     * 同時拿來宣告 max_rx 和切小 tx_buf（記憶體照大的配，只用小的）；宣告的還會切到 net_recv 一次收得下一整筆（NODE_IN_BYTES）為止。回傳值不得小於 14（契約下限）。 */
    uint16_t (*transport_max_frame)(void *ctx);                                     /* 可為 NULL */
    /* 睡到某時：裝置上不會返回；Linux 版只是回報，讓測試可以接著模擬下一次醒來。 */
    void (*deep_sleep)(void *ctx, uint32_t seconds);
    /* Wait without sleeping: the RAM stays, returns after ms (it may return earlier). Only a node that sleeps (config.deep) and can be updated needs it: between two rounds of an image that is on trial (node_config.trial_awake_s).
     * NULL = the platform cannot wait: those rounds follow each other at once and there are only a few of them (NODE_TRIAL_ROUNDS). */
    void (*wait_ms)(void *ctx, uint32_t ms);
    void (*log)(void *ctx, const char *line);                                         /* 可為 NULL。不要把金鑰或密碼寫進去 */
    /* 有線待命（A，可為 NULL）：USB 接著時不深睡，改在 wired_wait 裡等喚醒。
     * wired_present：1＝USB host 在（供電與列舉都在）。wired_wait：等 timeout_ms，
     *   1＝收到喚醒（序列魔術字或按鈕）、0＝逾時、-1＝USB 已離開。 */
    int (*wired_present)(void *ctx);
    int (*wired_wait)(void *ctx, int timeout_ms);
    /* OTA（B，可為 NULL；全 NULL 表示這台不支援 OTA，begin 會被拒絕）：
     * ota_begin/write 寫「非目前執行」的槽；ota_finish 切換開機分區（還不重開機）；
     * ota_abort 放棄並清掉未完成寫入；ota_info 回目前分區名、是否有待驗證新版、執行中映像自己的版本字串（建置時蓋的，通常是 git hash）、
     * 以及上一次更新是不是沒留住、退回來了（rejected；一次斷電也算。「這一版不用再送」是另一件事，不放進這裡）。會讀 flash：呼叫的 task 堆疊要在內部 RAM；
     * ota_mark_valid 在新版第一次成功連上 Hub 並完成宣告後呼叫（取消 bootloader 回滾）；回 0＝留住了（或本來就沒在試用），其他＝寫不進去：映像還在試用、下次重開機會退回上一版，node_core 照實說（pending 仍是 true、log 一行），下一次連上再試；
     * restart 在 finish 回覆送出後呼叫（裝置上不返回）。它是一般的重開機：試用中的映像會被 bootloader 退回，但只算試了一次（三次才算這一版不行），所以連不上 Hub、使用者選舊版都走它；
     * 「映像本身有毛病」的判決不經過 node_core（膠合層的 ew_compat_give_up）。 */
    int (*ota_begin)(void *ctx, uint32_t size);
    int (*ota_write)(void *ctx, uint32_t offset, const uint8_t *data, size_t len);
    int (*ota_finish)(void *ctx);
    void (*ota_abort)(void *ctx);
    void (*ota_info)(void *ctx, char *slot, size_t slot_cap, int *pending, char *image, size_t image_cap, int *rejected);
    int (*ota_mark_valid)(void *ctx);
    void (*restart)(void *ctx);
    /* sys.firmware.rescue 的第二步（可為 NULL＝這台沒有 factory 救援映像，rescue 會被拒絕）：把開機分區指到 factory，不重開機
     * （重開機由 node_core 在回覆送出之後呼叫 restart）。回 0＝已指到 factory；其他＝沒切成（沒有 factory 分區、本來就在 factory、寫入失敗）。 */
    int (*ota_boot_factory)(void *ctx);
    /* ota_gate（可為 NULL＝隨時接受）：sys.firmware.begin 收下之前問一次，0＝可以；非 0＝平台現在不要（例如電量太低），理由（一句話）寫進 why（容量 cap）。
     * node_core 回 `ota_deferred: <why>` 並什麼都不開始；Hub 把它當「晚點再來」而不是失敗。要不要、為什麼不要是平台的事，node_core 不認識電池。 */
    int (*ota_gate)(void *ctx, char *why, size_t cap);
    /* ota_ask（可為 NULL＝從不問）：在 ota_gate 之前問一次，帶上 Hub 要推的版本與大小、以及使用者是不是已經在裝置上說過好（begin 的 confirmed）；0＝繼續；
     * 非 0＝平台要先問使用者（系統設定「更新方式」是「先問我」）：node_core 回 `ota_deferred: ask`（結果的 defer＝ask）並什麼都不開始。
     * 平台可以趁這一次記下「有新版」（發通知）；node_core 不知道什麼是設定、什麼是通知。 */
    int (*ota_ask)(void *ctx, const char *version, uint32_t size, int confirmed);
    /* display.backlight（可為 NULL＝這台沒有調光；板子宣告了 display.backlight 卻沒給，set／get 不宣告給 Hub，本機叫到回 no_backlight）：
     * level 已由 node_core 檢查過（spec.min_level 到 100）；backlight_set 回 0 成功並且之後 backlight_get 要回同一個值
     * （深睡醒來沿用是平台的事）；backlight_get 回目前亮度，不知道回 -1。 */
    int (*backlight_set)(void *ctx, int level);
    int (*backlight_get)(void *ctx);
    /* display.backlight 的螢幕亮滅（可為 NULL＝這台不管亮滅；宣告了 display.backlight 卻沒給，off／idle 不宣告給 Hub，本機叫到回 no_backlight）：
     * screen_off：馬上關螢幕，回 0 成功（已經關著也回 0）。關著之後「下一次接觸只叫醒」（吃掉那次接觸、開螢幕）是平台的事。
     * screen_idle：閒置 seconds 秒沒有接觸就自己關（0＝不自動關；範圍 node_core 已檢查 0 到 86400），回 0 成功；沒設過是 60 秒。
     * screen_poll：有一則亮滅的變化還沒報過就回 1、填 on（0／1）與 why（WEAVE_SCREENWHY_*）並清掉它，否則回 0。
     *   node_core 在連線中每一圈問一次並發布 state；沒有連線時發生的變化留在平台，連上後的第一圈補發最新的一則。 */
    int (*screen_off)(void *ctx);
    int (*screen_idle)(void *ctx, int seconds);
    int (*screen_poll)(void *ctx, int *on, int *why);
    /* screen_wake（可為 NULL；宣告了 display.backlight 卻沒給，wake 回 no_backlight）：app 要螢幕亮（緊急通知），回 0 成功。
     *   關著就點亮並留一則 why＝WEAVE_SCREENWHY_APP 的 state；已經亮著就什麼都不做（不發布、閒置計時不重數），也回 0。 */
    int (*screen_wake)(void *ctx);
    /* screen_is_on（可為 NULL）：螢幕現在亮不亮（1／0）。電池模式（cfg.battery_mode）用它決定這一輪要不要繼續開著：
     *   螢幕亮著＝不收尾、不深睡；螢幕一滅就照常收尾。沒給就不會有電池模式的「亮著不睡」。 */
    int (*screen_is_on)(void *ctx);
    /* audio.mic／audio.speaker 串流版（lite 節點；可為 NULL＝這台不提供：不宣告給 Hub，本機叫到回 no_microphone／no_speaker。錄音要 mic_start、mic_read、mic_stop 三個，播音要 speaker_chunk、speaker_stop）：
     * 精簡版沒有 ew_system，app 跑在 Hub：錄音由 Hub 每 ~100ms 取一塊（read），播音由 Hub 一塊一塊送下來（chunk）。
     * mic_start：開始錄音（max_seconds 上限秒數，0＝用平台預設）；回 0 成功、-1 忙或打不開（busy 由 node_core 先判，不必平台分）。
     * mic_read：取一塊（1600 樣本 s16le＝3200 bytes；和契約 CHUNK 同）；回 1600（滿一塊）／0（timeout_ms 內沒滿）／<0（錯）。
     * mic_level：最新音量 0-100（峰值佔比）；mic_stop：停。chunk：送一塊下去播（samples 樣本數）；回 0 成功、-1 失敗。
     * stop 停播（永遠成功）；set_volume 記住＋套用（關著也記）。平台不必管 blob：位元組只經過，不存放。 */
    int (*mic_start)(void *ctx, uint32_t max_seconds);
    int (*mic_read)(void *ctx, int16_t *pcm1600, uint32_t timeout_ms);
    int (*mic_level)(void *ctx, int *level_0_100);
    int (*mic_stop)(void *ctx);
    int (*speaker_chunk)(void *ctx, const int16_t *pcm, size_t samples);
    int (*speaker_stop)(void *ctx);
    int (*speaker_set_volume)(void *ctx, int vol_0_100);
    /* sys.log（可為 NULL＝這台不提供 tail；板子寫了 sys.log 卻沒給：不宣告給 Hub，本機叫到回 no_log_buffer）：
     * 從平台的 log 緩衝讀行。緩衝本身（環形、序號、溢位、色碼清理）不在 node_core：它在 Molt（molt/logring.h，
     * ESP-IDF 版由 molt/remote_log.hpp 從 ESP_LOG 餵進去），node_core 不認識 Molt，只認這個函式。
     * 參數與結果的語意見契約 sys.log.tail；成功回 0。text 區放各行文字（以 NUL 結尾），lines[i] 指出序號與位置。 */
    int (*log_tail)(void *ctx, int has_after, uint32_t after, uint32_t epoch, uint32_t max_lines,
                    char *text, size_t text_cap, node_logline *lines, uint32_t lines_cap, node_logread *res);
    /* 當機證據（可為 NULL＝這台不留當機紀錄；sys.firmware 的 last_crash／ack_crash 會回 not_supported）：證據的主人是平台（ESP-IDF 板子是 flash 的 coredump 分區），node_core 只轉述。
     * crash_last：有一份還沒被 ack 的當機紀錄就填 *out 並回 1；沒有回 0；讀不出來回 -1。不清除任何東西：Hub 讀完、存好之後才 ack。
     * crash_ack：清掉 id 對得上的那一份，回 1；現在沒有紀錄、或現在的是另一份（id 對不上）回 0，什麼都不動；清不掉回 -1。 */
    int (*crash_last)(void *ctx, node_crash *out);
    int (*crash_ack)(void *ctx, uint32_t id);
    /* 試開機的 log（可為 NULL＝這台不留；sys.firmware 的 trial_log／ack_trial_log 不宣告給 Hub，萬一被呼叫回 not_supported）：新映像在試用（沒被標成有效）的整段時間，平台把這次開機的 log 另外存進
     * 自己的 flash（firmware/ew_system/ew_triallog.h），映像被標成有效（ota_mark_valid）就作廢；證據的主人是平台，node_core 只轉述，也不決定什麼時候寫。
     * trial_read：有一份還沒被 ack 的就填 *out、把從 offset 起的整行文字放進 text（最多 cap 位元組，out->len 是實際長度）並回 1；沒有（沒有、作廢、已 ack、還在試用中）回 0；讀不出來回 -1。不清除任何東西。
     * trial_ack：清掉 id 對得上的那一份，回 1；現在沒有、或現在的是另一份（id 對不上）回 0，什麼都不動；清不掉回 -1。 */
    int (*trial_read)(void *ctx, uint32_t offset, char *text, size_t cap, node_trial *out);
    int (*trial_ack)(void *ctx, uint32_t id);
    /* Debug Mode（sys.debug；各 hook 可為 NULL＝這台不支援那個方法，不宣告、不假裝）：
     * debug_status：填 *out 回 0。debug_enable（minutes≤0＝預設 30、用平台的上限夾住）：打開或覆蓋重開，回 0；*left_min 填剩餘額度（分鐘）。
     * debug_disable：關閉（已關著也回 0）。debug_read／debug_ack 的語意同 trial_read／trial_ack（一段已收尾的開機 log；還在寫回 0＝沒有）。 */
    int (*debug_status)(void *ctx, node_debug_status *out);
    int (*debug_enable)(void *ctx, int32_t minutes, const char *by, const char *from, uint32_t *left_min);
    int (*debug_disable)(void *ctx, const char *by, const char *from);
    int (*debug_read)(void *ctx, uint32_t offset, char *text, size_t cap, node_debug_log *out);
    int (*debug_ack)(void *ctx, uint32_t id);
    /* ble_addr（可為 NULL＝這台不報）：這台在藍牙上廣播用的位址，寫進 out（"AA:BB:CC:DD:EE:FF"：大寫、冒號，cap 至少 18 位元組含結尾的 NUL），回 0；給不出（沒有藍牙、位址是會變的隨機位址）回非 0。
     * manifest 的選填欄位 ble 帶它：主機的藍牙橋靠 Hub 清單裡的位址找裝置，裝置自己報到就不必手動登記。只有位址固定的平台該給：會變的位址登記了也找不到。每次宣告（每個 session）問一次，不能依賴藍牙已經在跑。 */
    int (*ble_addr)(void *ctx, char *out, size_t cap);
    /* ---- 本機入口（系統層用；全部可為 NULL＝行為和以前完全一樣）
     * lock／unlock：兩個 task（網路 task 跑 node_run_cycle、UI task 呼叫 node_local_call）共用 node 的工作區（out、els、pool、fb…）時的互斥。
     *   node_core 在「處理一則收到的訊息、發布、node_local_call、node_local_sample、狀態存取與上屏」全程持鎖；
     *   在 net_recv 等待期間、等 ACK 期間絕不持鎖（持鎖等網路，UI 會跟著網路卡住）。不是遞迴鎖：node_core 不會巢狀取鎖。 */
    void (*lock)(void *ctx);
    void (*unlock)(void *ctx);
    /* on_publish：node_core 每發布一個數據點（連線中）就同時交給它；node_local_sample 在沒有連線時也交。
     * cap_id 是板子宣告的能力 id、data_name 是數據點名稱、cbor 是和送給 Hub 的完全相同的 payload。在持鎖狀態下被呼叫：不要在裡面呼叫 node_local_*。 */
    void (*on_publish)(void *ctx, const char *cap_id, const char *data_name, const uint8_t *cbor, size_t len);
    /* scene_gate：每一份通過解碼的 display.scene.show 要渲染之前問一次（origin＝NODE_ORIGIN_*）；回 NODE_GATE_STASH 就不渲染。 */
    int (*scene_gate)(void *ctx, int origin);
    /* scene_stash：gate 回 STASH 時，把原始場景的 CBOR（show 的 args 裡 scene 的那一段，已通過驗證）交出；位元組只在呼叫期間有效，要自己複製。 */
    void (*scene_stash)(void *ctx, const uint8_t *cbor, size_t len);
    /* scene_drawn (may be NULL): a scene was just drawn into the framebuffer (fb: one palette index per pixel), whoever sent it, and nothing of it is on the panel yet: the platform may draw over it (the mark
     * of Debug Mode, which has to be on every picture). Called with plat.lock held: no node_local_* in it. node_local_paint changes the picture between two scenes. */
    void (*scene_drawn)(void *ctx, uint8_t *fb, int w, int h);
    /* scene_lift (may be NULL: this platform draws nothing over a scene): display.scene.snapshot with scene=true wants the scene as it was drawn. up = 1: take what scene_drawn put over the picture off
     * the framebuffer (1 = done, 0 = there is nothing over it, -1 = it cannot be taken off); up = 0 (only after a 1): put it back. Both under one hold of plat.lock, so the panel never shows the picture without it. */
    int (*scene_lift)(void *ctx, uint8_t *fb, int w, int h, int up);
    /* sys.clock（可為 NULL＝這台沒有時鐘；板子寫了 sys.clock 卻沒給：不宣告給 Hub，本機叫到回 no_clock）：填 *out 並回 0。
     * 平台負責換算（UTC 秒、時區、本地時間欄位）；來源不可信（還沒有時間）時 source 填 "none"、數字欄位填 0，仍回 0。 */
    int (*clock_now)(void *ctx, node_clock *out);
    /* ext_call（可為 NULL＝這種能力不宣告給 Hub、一律 no_such_method）：板子宣告了、但 node_core 自己不處理的能力種類（ui.widget：首頁的小工具；sys.install：Hub 推送安裝 app）
     * 的呼叫交給平台的系統層。kind 是能力種類，args 是 CBOR map；平台把「回覆的 result map」寫進 out 並設 *out_len，回 0；
     * 回非 0＝這個方法不支援（node_core 回 no_such_method）。在持有 plat.lock 的狀態下被呼叫（網路 task）：不要在裡面呼叫 node_local_*。 */
    int (*ext_call)(void *ctx, const char *kind, const char *method, const uint8_t *args, size_t args_len, uint8_t *out, size_t out_cap, size_t *out_len);
    /* hub_link（可為 NULL）：和 Hub 的連線可以用了（1：BorrowLink 連上、認證過、宣告被接受）或沒了（0）。每次翻轉呼叫一次，不持 plat.lock。
     * 裝置上的 app 向 Hub 借來的能力靠它判斷在線或離線（TCP 連上但宣告還沒被接受的時候，請求送不出去）。 */
    void (*hub_link)(void *ctx, int up);
    /* ---- 向別的節點與 Hub 借能力（可全為 NULL＝這台不借）。三個都在 node_core 的主迴圈（網路 task）裡呼叫：
     * remote_next：沒有持 plat.lock；有下一個要送的請求就填 *out 並回 1（out 裡的指標只要在這次呼叫之後 node_core 送完之前有效：node_core 馬上編碼送出），沒有回 0。
     *   同時等回覆的呼叫滿了（NODE_REMOTE_PENDING）就不問。送不出去（連線有問題）時 node_core 對這個 token 呼叫 remote_done（ok＝0）。
     * remote_done：每一個交出去的 CALL，正好呼叫一次：ok＝1，result 是回覆的 result map（CBOR）；ok＝0，error 是原因（"offline: …"、"denied: …"、"timeout: …"…）。
     *   通常在持有 plat.lock 的狀態下被呼叫（和 on_publish 一樣；連線結束時的 offline 不一定持鎖）：不要在裡面呼叫 node_local_*；result 只在呼叫期間有效。連線結束時還沒回覆的呼叫在這裡以 offline 結束。
     * remote_data：訂閱了的數據點來了（source 是來源節點、topic 是它的 topic、cbor 是 payload）。持鎖、payload 只在呼叫期間有效。 */
    int (*remote_next)(void *ctx, node_remote_req *out);
    void (*remote_done)(void *ctx, uint32_t token, int ok, const uint8_t *result, size_t result_len, const char *error);
    void (*remote_data)(void *ctx, uint64_t source, uint16_t topic, const uint8_t *cbor, size_t len);
} node_platform;

/* ---- 設定 */
typedef struct {
    const node_board *board;
    const char *name;                 /* 節點名稱；node_id 由它決定（sha256("edgeweave:node:"+name) 前 8 bytes），和 Hub 的 hub/ids.py 一致 */
    const uint8_t *key;               /* 每個節點一把的金鑰（HMAC 模式）；NULL＝用明文 token（只給本機 Hub） */
    size_t key_len;
    const char *token;
    int trust_unproven_hub;           /* A node without a key has a peer that proved nothing: whoever answers at the Hub's address. It is not told about, and not given, the methods that write firmware or
                                       * belong to Debug Mode (sys.firmware begin/chunk/finish/abort/restart/rescue; sys.debug all but status); the device itself still calls them (a local call).
                                       * 1 = give them to that peer all the same: a simulation or a test on this machine, which says so here. Without meaning on a node with a key. Default 0. */
    int deep;                         /* node.sleep 的 deep：1＝真的會睡、由「醒了」驅動 */
    int awake_forever;                /* 1＝不睡、也不發「醒了」，連著等指令（Linux 版當 C 版模擬節點用）；連線結束才返回 */
    uint32_t wait_ms;                 /* 醒來後等 app 回 show／hint 的時間（預設 20000） */
    uint32_t linger_ms;               /* 收到回覆之後再多等多久才睡（讓 hold 之類來得及；預設 1000） */
    uint32_t default_interval_s;      /* 沒人給過間隔時睡多久（預設 900） */
    uint32_t backoff_base_s, backoff_max_s;   /* 連不上時的指數退避（預設 60、3600） */
    uint32_t offline_after;           /* 連續失敗幾次才畫離線標記（預設 3） */
    uint32_t min_sleep_s;             /* 睡眠下限（扣掉醒著的時間之後；預設 30） */
    uint32_t max_hold_s;              /* hold 的上限（預設 600） */
    const char *fw_version;           /* 目前韌體版本（sys.firmware.status 回報；NULL＝"unknown"） */
    uint32_t ota_idle_ms;             /* OTA 進行中多久沒收到下一塊就放棄（預設 180000） */
    int battery_mode;                 /* 1＝電池模式（R10）：螢幕亮著（screen_is_on）時這一輪不收尾、不深睡（不論有沒有 USB），
                                       * 連線與 app 一直開著，螢幕滅了（閒置或 off）才收尾並照常睡；平台沒給 screen_is_on 就不生效。預設 0，由板子打開 */
    uint32_t battery_idle_cap_s;      /* 電池上 display.backlight.idle＝0（永不）封頂的秒數（node_idle_effective_s）；0＝不封頂（預設 NODE_BATTERY_IDLE_CAP_S） */
    int touch_calibration;            /* 1＝poll_touch 回的是晶片的原始座標（不是螢幕座標）：node_core 套用持久的校準（touch_cal.h）再發布，
                                       * 並提供 input.touch 的 calibration_get／set／reset；0（預設）＝座標原樣發布，三個方法回 no_calibration。由板子打開 */
    uint32_t standby_checkin_s;       /* 有線待命時最久多久自己再跑一輪 check-in（預設 300；0＝不跑）。
                                       * 和深睡共用「下次醒來」的時間（result.sleep_seconds：hint／上次間隔／失敗退避），
                                       * 只是待命時被它封頂，免得 Hub 公告的 OTA 和新畫面等到有人碰才送進來。不低於 min_sleep_s */
    uint32_t present_settle_ms;       /* 會睡的螢幕在 hold 生效中（連線確定還會開著）收到 show：等這麼久沒有新的請求進來才上屏（預設 NODE_PRESENT_SETTLE_MS）。
                                       * 上屏會阻塞主迴圈（電子紙約 20 秒、這段時間不回 RPC），所以要讓緊接著 show 之後的 hold 等請求先處理完、
                                       * 連續的幾張 show 也合併成最後一張，不是每張都刷。0＝收到就刷 */
    /* 試用中的新映像要不要自己退回（誰擁有試用狀態、為什麼看證據不看時間：docs/design/firmware-layers.md「The trial state」）：新映像開機後處於 pending verify，連上 Hub 並宣告成功才標成有效；
     * 沒當機、沒重開機的話會一直停在試用。證據是「網路明明在、這個映像卻用不了」的失敗輪：連得上已知的基地台卻失敗（不是密碼）、拿不到 IP、session、認證、宣告沒過；看不到基地台、主機連不上、說不清楚的都不算。
     * 證據在 trial_windows 個不同的同步窗口（net_window）出現就做一次計畫內的重開機（plat.restart，會經過試開機 log 的收尾），bootloader 就退回舊版；不看時間，也不數輪數。
     * trial_windows＝0 （預設）＝不退回，行為和以前一樣。平台沒有 ota_info／ota_mark_valid（沒有回滾機制）也不會生效。 */
    uint32_t trial_windows;
    /* An image on trial does not sleep (a node that sleeps, config.deep): the wake is a restart, and the bootloader answers it with the old image, so one round that failed, for whatever reason, would decide about it. It stays
     * awake and tries again every backoff_base_s, for at most this many seconds of the trial (default 600: what it costs the battery), or until trial_windows said so. Then it goes back by a planned restart, with the reason in
     * the log (NODE_TRIAL_BACK_TAG). 0 = after the first round that failed. */
    uint32_t trial_awake_s;
} node_config;

void node_config_defaults(node_config *cfg);

/* ---- 一次醒來的結果 */
typedef struct {
    int connected;                    /* 連上 Hub 且宣告被接受 */
    int answered;                     /* 收到 show 或 hint */
    uint32_t sleep_seconds;
    uint32_t missed, failures;        /* 這次結束之後的值（持久） */
    int offline;
    int presented;                    /* 這次有沒有刷新面板（跳過＝沒變＝0） */
    int present_mode;                 /* NODE_PRESENT_NONE／SKIP／FULL／PARTIAL：這次面板怎麼處理（沒變就不刷新、局部刷新） */
    node_rect present_rect;           /* 局部時是驅動的外框，整頁時是整頁，其他是空的 */
    unsigned ghost_max;               /* 這次之後全螢幕最大的格子殘影債（持久，跨深睡；整頁＝0） */
    int wake_reason;
    char boot_id[17];
} node_result;

/* 容量上限。預設值給小螢幕的板子；大螢幕的板子（E1002 的 800×480）在編譯時用 -include 一個板子自己的標頭覆寫
 * （firmware/idf/e1002/node_limits.h：Makefile 的主機建置與 ESP-IDF 專案都帶同一個檔案）。沒覆寫的板子行為不變。
 * 平台層編 node_core.c 與用 node 結構的程式（app_main）一定要看到同一組值，不然結構大小對不上。 */
#ifndef NODE_MAX_ELEMENTS
#define NODE_MAX_ELEMENTS 64            /* 一份場景最多幾個元素（板子宣告的 max_elements 不能超過它） */
#endif
#ifndef NODE_POOL_BYTES
#define NODE_POOL_BYTES 2048            /* 場景裡文字的暫存池 */
#endif
#ifndef NODE_RPC_MAX
#define NODE_RPC_MAX 16384              /* 一則請求（例如 display.scene.show）最大的位元組數：收訊緩衝；大螢幕的整張圖要放得下 */
#endif
#define NODE_STATE_LEN 12u               /* the state blob (store "state") */
#define NODE_MY_MAX_RX 1024u
#define NODE_IN_BYTES 512u               /* what net_recv is given at most. A carriage of whole records (transport_max_frame) needs room for its largest record in it, so the payload the node announces there is at most
                                          * NODE_IN_BYTES - 6 (session_start): 506, exactly what an ATT_MTU of 512 carries. A byte stream does not care. */
#define NODE_TONE_HZ_MIN 20
#define NODE_TONE_HZ_MAX 20000
#define NODE_TONE_MS_MAX 2000            /* 阻塞的：連線上的其他事要等它，所以不讓一次響太久 */
#define NODE_LOG_TAIL_MAX 40u            /* sys.log.tail 一次最多幾行（和平台 hostnode/node.py 的 LOG_TAIL_MAX_LINES 同一個數字） */
#define NODE_LOG_TEXT_BYTES 2400u        /* 一次回覆的文字量上限（BLE 上每 ~500 bytes 一個 indication，別放太大） */
#ifndef NODE_FB_MAX
#define NODE_FB_MAX 131072              /* framebuffer 最大的位元組數（每像素 1 byte）：支援到 640×172 的橫條（3.49 Touch LCD 要 110080 bytes） */
#endif
#define NODE_MSG_WINDOW 16u             /* 還沒收到 ACK 的訊息最多幾則（連線的窗口，和能力數無關） */
#ifndef NODE_MAX_CAPS
#define NODE_MAX_CAPS 32u               /* 一塊板子最多宣告幾條能力（node_init 的上限，topic_base 依此大小）。算的是 gen_board.py 寫進板子標頭的條數，不是 board.toml 的條數：只給系統層的能力（sys.overlay 等）不在裡面。
                                         * 全能力的板子 toml 22 條、標頭 17 條（tests/test_node_caps.py）。 */
#endif

typedef struct node node;

struct node {
    node_config cfg;
    node_platform plat;
    uint8_t *fb;                      /* 呼叫者給的 framebuffer（width*height bytes） */
    size_t fb_size;
    int band_rows;                    /* 0 = fb is the whole screen; otherwise fb holds this many rows and the picture goes to the panel in pieces (display_rows) */
    volatile unsigned ghost_scale_pct;    /* node_set_ghost_scale：殘影債門檻的比例（％）；0＝照板子 */
    volatile int slow_start;              /* node_set_quick_start(0): the accounting before the panel, the end of a refresh with the next one */
    node_ghost ghost;                     /* 殘影債的帳本：刷新層唯一的一份（node_refresh.h）；ghost_ok＝這塊板子有帳本（不是發光螢幕、支援局部、放得下） */
    int ghost_ok;
    node_present_stat lat;                /* 最近一次交給面板的刷新（node_last_present） */
    int present_nowait;                   /* node_present_nowait: a local show does not wait for the panel */
    int handing;                          /* the refresh that is being decided comes from a local show that must not wait */
    uint32_t mark_next, mark;             /* node_show_mark: the caller's number for the next local picture; the number of the one in the framebuffer */
    uint32_t mark_open;                   /* ... and of the one the panel was given last */
    struct { uint32_t mark, t; } lit[NODE_LIT_KEEP];     /* the pictures that were finished on the panel, the newest last, and when */
    unsigned lit_n;
    volatile int panel_open;              /* a refresh was handed over without waiting and nobody has seen its end yet */
    int present_due;                      /* a local show was drawn while the panel moved: the framebuffer is ahead of the panel, node_present_due_now sends it */
    int due_req;                          /* the strongest refresh request (NODE_REFRESH_*) of the pictures that wait */
    uint32_t draw_ms;                     /* 本機 show 剛把場景畫進 framebuffer 的時間（0＝這一輪沒有） */
    int fb_scratch_warned;            /* the warning "no room for the baseline" was printed (once per boot) */
    size_t fb_spare;                  /* the bytes given behind the framebuffer (what node_init got beyond width*height): the room of base and stage */
    /* The panel picture in RAM and its persistence (node_core.c, "The picture of the panel in RAM, and its persistence") */
    uint8_t *base;                    /* the last presented frame, packed: the baseline of the next diff; NULL = no room, no baseline */
    uint8_t *stage;                   /* the picture + ledger as the store holds it: filled by the flush (under the lock), written without it; fb_restore reads the store into it */
    int base_valid;                   /* base is the picture on the panel (restored from the store, or committed by a present) */
    volatile int persist_dirty;       /* the store is behind base or the ledger: a flush is due (read without the lock by node_persist_pending) */
    int persist_busy;                 /* a flush is writing stage */
    int store_stale;                  /* the marker "fbmark" is set on flash: the store is not (or may not be) the panel */
    int boot_unsure;                  /* the marker was found at boot: the next present is a full refresh (n->panel_unsure keeps it until one succeeded) */
    unsigned persist_gen;             /* presents committed since boot: a flush that raced a present must not clear the marker */
    uint8_t state_saved[NODE_STATE_LEN];   /* the bytes of the state blob that are on flash: state_save writes only when they would differ */
    int state_saved_ok;
    node_result result;

    /* 連線 */
    bl_driver drv;
    uint8_t tx[NODE_MY_MAX_RX + 3u];
    uint8_t wire[NODE_MY_MAX_RX + 6u];
    uint8_t rx[NODE_MY_MAX_RX + 3u];
    uint16_t pending[NODE_MSG_WINDOW];
    bl_msg_client client;
    uint8_t in[NODE_IN_BYTES];
    size_t in_len, in_off;
    int opened, finished;
    int peer_ok;                          /* this session's peer may command the node: it proved the key (do_auth), or the node has none (cfg.key == NULL, the token mode of a local Hub).
                                           * An open session alone is not that: anybody who answers at the Hub's address can open one. Cleared with every new session and when the link goes. */
    uint8_t end_type, end_reason;
    uint64_t hub_id;
    uint64_t node_id;
    char boot_id[17];

    /* 正在組裝的訊息 */
    bl_msg_header cur;
    uint8_t cur_payload[NODE_RPC_MAX];
    size_t cur_len;
    int cur_overflow;
    int deliver_ready;
    int ack_rejected;
    uint8_t auth_chal[96];            /* 認證挑戰的 payload */
    size_t auth_chal_len;
    int auth_chal_ready;

    /* 輸出緩衝 */
    uint8_t out[4096];
    uint16_t topic_base[NODE_MAX_CAPS];          /* 每個能力的第一個數據點 topic */

    /* 場景解碼的工作區 */
    weave_element els[NODE_MAX_ELEMENTS];
    int32_t pts[WEAVE_MAX_POINT_INTS];
    char pool[NODE_POOL_BYTES];

    /* 這次醒來的狀態 */
    uint32_t t_start, t_wake, answer_t;
    int answered;
    uint32_t answer_sleep_s;          /* 0＝沒人給間隔 */
    int fb_dirty;
    int refresh_req;                  /* 這一輪 show 帶的 refresh（NODE_REFRESH_*；多次 show 取最強的：full > partial > auto） */
    uint32_t hold_until;              /* 0＝沒有 */
    int hint_set;
    uint32_t hint_s, hint_at;

    /* 持久的狀態（store "state"） */
    uint32_t failures, missed, last_interval;
    int offline;
    ew_tcal tcal;                     /* 觸控校準（store "tcal"；node_init 讀進來）：預設是板子的預設，tcal_stored＝存過 */
    int tcal_stored;
    int panel_unsure;                 /* 1＝面板上現在是什麼不確定（上次刷新失敗，或畫了離線標記但存檔沒跟上）：下一次一定整頁（state 的第 12 個 byte） */

    /* OTA 進行中（不持久；斷電或逾時就放棄，舊版照常） */
    int ota_active, ota_restart, ota_rescue, wired_again;
    /* 串流錄音進行中（不持久；斷線就停，Hub 下次 start 重來）：
     * rec_active＝錄音中；rec_t0＝開始的毫秒；rec_max_s＝上限秒；rec_ended_sent＝max 到時已發布 ended；
     * rec_last_level_ms＝上次發布 level 的毫秒。播音 chunk 隨到隨吃：spk_active＝有一段在播；
     * spk_expect_seq＝下一塊的 seq；spk_last_ms＝最近一塊交給驅動的毫秒（一陣子沒有下一塊＝播完，發布 ended）。 */
    int rec_active, rec_ended_sent;
    uint32_t rec_t0, rec_max_s, rec_last_level_ms;
    int spk_active;
    uint32_t spk_expect_seq, spk_last_ms;
    int hub_settled;                  /* node.sleep.settled 收到了（node_hub_settled）；每輪開頭歸零 */
    int fb_live;                      /* RAM 裡的 framebuffer 就是面板上現在的畫面（同一次開機）：之後每一輪不要再從存檔還原（沒存檔的板子會被歸成空白） */
    uint32_t deliver_t;               /* 最近一次處理完一則 Hub 送來的訊息的時間（會睡的螢幕在 hold 中等請求停下來才上屏，見 present_settle_ms） */
    uint32_t hold_t;                  /* 電池模式：最近一次還看到「螢幕亮著、不該收尾」的時間（0＝沒有）；收尾的等待從它起算 */
    int checkin_pending;              /* 有線待命的定時 check-in 觸發的這一輪：醒來原因記 timer（用過就清） */
    uint32_t ota_size, ota_received, ota_last, ota_progress, ota_t0;
    int ota_finished, ota_failed, ota_cancelled;     /* finish 驗過、等著重開機／最近一次推送沒成功（node_ota_view 的狀態；下一次 begin 或 node_ota_ack 清掉）／使用者在裝置上取消了（下一塊 chunk 回 ota_cancelled，下一次 begin 清掉） */
    node_fail fail_log[NODE_FAIL_LOG];                /* 最近幾輪沒連上的原因（最舊的在前；滿了擠掉最舊的）：woke 的 fail_log；RAM，不持久 */
    unsigned fail_n;
    int fail_code;                                    /* 下一次 finish_failed 要記的原因（WEAVE_FAILCODE_*）；記完設回 OTHER */
    int fail_step, fail_raw;                          /* ... and how far the round got (WEAVE_FAILSTEP_*) and the raw code; reset the same way */
    uint32_t rounds_ok;                               /* 自開機起，連上 Hub 的輪數（平台問 node_rounds_ok 來知道一個同步窗口有沒有連上） */
    uint32_t trial_bad;                               /* 這一次開機、映像還在試用的期間，出現證據的同步窗口數（RAM；開機歸零） */
    uint32_t trial_window;                            /* the window the last counted evidence was in (net_window) */
    int trial_why;                                    /* what the last counted evidence was about (NODE_TRIAL_WHY_*): the reason the log carries when the image goes back */
    uint32_t trial_t0;                                /* when the trial began (node_init): what trial_awake_s counts from */
    uint32_t trial_rounds;                            /* rounds of a sleeping node that ended with the image still on trial */
    int trial_unkept;                                 /* the Hub accepted the image (or the owner did) and the bootloader could not be told: it is still on trial */
    uint32_t trial_seq;                               /* without net_window every round is its own window: a number that is different each time */
    int fw_pending;                                  /* 跑的是剛更新來的映像、還沒標成有效（node_init 從 ota_info 讀一次，ota_mark_valid 之後清掉）：node_ota_view.pending_verify */
    char ota_to[32];                  /* 這一次推送的目標版本（begin 帶的 version） */
    node_sha256 ota_sha;
    uint8_t ota_expect[32];

    /* 向別的節點與 Hub 借能力（網路 task 專用，不需要鎖）：等回覆的呼叫 */
    struct { uint32_t token; uint64_t id; uint32_t t0; } rp[NODE_REMOTE_PENDING];
    unsigned nrp;
    int link_up;                      /* hub_link 報過「可以用了」：連線結束時報一次「沒了」 */
    uint64_t rpc_seq;                 /* 這個節點發出的 RPC 的編號 */

    /* 本機入口（node_local_call）的狀態：origin 是目前這次 dispatch 的來源；cap_* 是回覆的攔截緩衝（非 NULL 時 publish 不送出，改寫進它） */
    int call_origin;
    uint8_t *cap_buf;
    size_t cap_cap, cap_len;
    int cap_overflow;
    int state_valid;                  /* state_load 做過了（node_local_call 要在 state_save 之前確保，免得把沒讀過的零值寫回去） */

    /* sys.log.tail 的工作區（不放 stack：ESP-IDF 的 main task 堆疊不大） */
    char log_text[NODE_LOG_TEXT_BYTES];
    node_logline log_lines[NODE_LOG_TAIL_MAX];
    node_crash crash;                 /* sys.firmware.last_crash 的工作區（同上，不放 stack） */
    node_trial trial;                 /* sys.firmware.trial_log 的結果欄位（文字放 log_text：同一把鎖下的 RPC 不會同時用） */
    node_debug_log dbglog;            /* sys.debug.log 的結果欄位（文字一樣放 log_text） */
    node_debug_status dbgstat;        /* sys.debug.status 的結果（同上，RPC 期間用） */
};

/* How many bytes the framebuffer of this board needs: width*height (one byte per pixel), plus the room of the panel picture in RAM: the packed frame the next present is compared with (1, 2, 4 or
 * 8 bits per pixel by the size of the palette) and the staging copy a flush writes to the store (the same frame and the ghost ledger). Without the extra bytes there is no baseline (every present
 * is a full refresh) and the picture does not survive a sleep. A board that keeps no picture (keeps_picture = 0) needs width*height only. A platform normally puts this block in PSRAM. */
size_t node_fb_needed(const node_board *board);

/* fb 要給 node_fb_needed(board) 位元組（至少 width*height，且 width*height 不大於 NODE_FB_MAX；自己發光的螢幕加上 plat.display_rows 可以只給幾列）。沒有螢幕的板子（screen_cap_id 是 NULL）給 NULL、0。
 * 回 -1：參數不對，或平台少了每一輪都要用的 callback：net_connect、net_send、net_recv、net_close、now_ms、random、store_get、store_put、wake_reason、deep_sleep，有螢幕的板子還要 display_present、display_present_ex 或（自己發光的螢幕）display_rows。
 * 其他的 callback 都可以是 NULL；沒有的就不宣告給 Hub。 */
int node_init(node *n, const node_config *cfg, const node_platform *plat, uint8_t *fb, size_t fb_size);

/* Persistence of the panel picture. A present only updates the picture in RAM (the baseline); the store "fb" is written by a flush, never on the path that waits for the panel.
 *   node_persist_pending: 1 = the store is behind (a present since the last flush). Any task, takes no lock (it can be asked every tick while a refresh holds the lock).
 *   node_persist_flush:   write the picture and the ghost ledger to the store and clear the "the store is behind the panel" marker. 0 = the store is current (nothing to do, or done);
 *                         -1 = another flush is running, or the store refused (it stays pending, call again). The slow write runs without the node lock, so it can be called from a low
 *                         priority task; call it from the product's power loop when the device has been idle a while (EW_POWER_PERSIST_IDLE_MS, power_policy.h), and without waiting for idle
 *                         before a light or deep sleep, an OTA or software reboot, and a shutdown. node_run_cycle flushes before its own deep sleep and restart. */
int node_persist_pending(node *n);
int node_persist_flush(node *n);

/* 做一次完整的醒來。回傳 0（結果在 n->result）；平台出錯（例如沒有 fb 空間）回 -1。
 * 結束時呼叫 plat.deep_sleep（awake_forever 時除外）。 */
int node_run_cycle(node *n);

/* Change the picture that is in the framebuffer and send the change to the panel now, without a new scene: `paint` runs with plat.lock held, so it never meets a scene that is being drawn. 0, or -1 (no framebuffer). */
int node_local_paint(node *n, void (*paint)(void *ctx, uint8_t *fb, int w, int h), void *ctx);

/* ---- 本機入口（T2）：同一個進程裡的呼叫端（裝置端 app host、系統層）不經網路用本機的能力。
 * 走和網路 RPC 同一個 dispatch，所以行為與回覆形狀完全一樣；不需要連線（node_init 之後就能呼叫）。可以從任何 task 呼叫（內部持 plat.lock）。
 *
 * node_local_call：args 是 CBOR map（NULL／0＝空 map）。out 收「回覆的 result map」（和遠端回覆裡的 result 一樣的位元組）；
 *   失敗時 out 是 {ok=false, error=text}（錯誤字串和遠端回覆的 error 一樣，只有「不認識的能力或方法」不同：本機回 "not_supported: <cap>.<method>"）。
 *   回傳 0＝out 有內容（成功或失敗都看 out 裡的 ok）；-1＝呼叫本身出錯（參數不對、out 放不下、node 沒初始化）。
 *   display.scene.show 當場渲染並上屏（照 node_refresh_decide 決定整頁或局部），不等一輪結束；來源是 NODE_ORIGIN_LOCAL，
 *   不會記成「Hub 的 app 回覆了」（不影響睡眠週期），hint 也不採用。
 * node_local_sample：沒有連線時取一次感測器並經 plat.on_publish 交出（不送給 Hub）。回傳交出的數據點數；沒有 on_publish 回 -1。 */
int node_local_call(node *n, const char *cap_id, const char *method, const uint8_t *args, size_t args_len,
                    uint8_t *out, size_t out_cap, size_t *out_len);
int node_local_sample(node *n);
/* 1 = this capability of the board can do `method` on this boot (the platform gave what it needs): the same answer the Hub's manifest is made from. */
int node_can(const node *n, const node_cap_desc *cap, const char *method);

/* Hub 已經說「這次同步沒有更多東西要送」（node.sleep.settled）了嗎：每次連上 Hub（一輪開始）歸零，收到 settled 設 1。
 * 電源迴圈在待機的計時器醒來時，拿它決定能不能提早睡（舊 Hub 從不送它，電源政策退回時間上限）。任何 task 都可以呼叫。 */
int node_hub_settled(node *n);
/* How many rounds reached the Hub (the manifest accepted and the woke out) since boot. A platform that counts its sync windows asks before and after a window to know whether it reached the Hub. Any task may call it. */
uint32_t node_rounds_ok(node *n);

/* The owner's answer to "the new image has not been to the Hub yet" (the system layer's sys.update.accept and revert): accept marks the image valid now (plat.ota_mark_valid) and it is no longer on trial (-2: the bootloader could not be told, the image is still on trial and the owner may say it again); revert restarts at
 * once (plat.restart, through the trial boot log) so the bootloader goes back to the old image. Both return 0, or -1 (nothing done) when the image is not on trial or the platform has no way to do it. Called from the ui task. */
int node_trial_accept(node *n);
/* 1 while the running image is on trial (new, not marked valid): any restart sends it back, and waking from a deep sleep is one. For the power policy (ew_power_input.trial). Any task may call it. */
int node_on_trial(node *n);
int node_trial_revert(node *n);
/* Why the image that was on trial went back, as the old image reads it after the rollback. The new image writes one line before its planned restart ("trial: back why=<word> ...": NODE_TRIAL_BACK_TAG); this reads the
 * trial boot log (plat.trial_read: whatever the Hub has not acknowledged yet) and returns that word: 1 with the word in why (a short NUL-ended string, cap at least 8) and the trial's id (the log's, to remember that this
 * one was seen), 0 when there is no evidence or the log says nothing of the kind (an image that crashed or lost power wrote no such line), -1 when the log cannot be read. The word is one of NODE_TRIAL_WHY_AP_WORD
 * (the network was there and the image could not join it or get an address: "the access point") and NODE_TRIAL_WHY_HOST_WORD (anything else: "the host"; also what the owner's own answer says, the image had not been
 * to the host). Takes the node's lock; call it from the ui task, outside the system layer's lock. */
int node_trial_back(node *n, char *why, size_t cap, uint32_t *id);
#define NODE_TRIAL_BACK_TAG "trial: back why="
#define NODE_TRIAL_WHY_AP_WORD "ap"
#define NODE_TRIAL_WHY_HOST_WORD "host"
enum { NODE_TRIAL_WHY_NONE = 0, NODE_TRIAL_WHY_AP, NODE_TRIAL_WHY_HOST };
/* 把 settled 旗標歸零（電源迴圈每次醒來時呼叫：上一條連線留下的旗標不能算數）。 */
void node_hub_settled_clear(node *n);

/* 本機的救援入口（系統層的開機組合鍵用；和 sys.firmware.rescue 同一件事，只是不經網路、不等一輪結束）：
 * 丟掉進行中的 OTA、把開機分區指到 factory（plat.ota_boot_factory）、重開機（plat.restart）。成功時裝置上不返回；
 * 回 -1＝這台沒有救援映像或切不過去（留 log，維持原狀）。 */
int node_request_rescue(node *n);

/* 殘影債門檻的比例（系統設定「殘影清除」：少／平衡／多＝200／100／50）：板子宣告的 ghost_low、ghost_hard 乘上 pct％（node_ghost_limit）；0＝照板子。
 * 這只是 node_refresh_decide 輸入的門檻的縮放（沒有第二份決策）；板子不支援局部刷新時沒有作用。可以從任何 task 呼叫（只是一個整數）。 */
void node_set_ghost_scale(node *n, unsigned pct);
/* What is done while a person waits for the panel to start. On (the default): the panel is told first, the ghost accounting comes after it, and the panel layer cleans up as soon as the panel stops. Off: the order
 * from before that change, accounting first and the clean-up at the start of the next refresh. Which refreshes happen, and what is counted, is the same either way: this is a way back on a device, for a person who
 * sees something wrong on the panel. Any task may call it (it is one int); it holds from the next refresh on. */
void node_set_quick_start(node *n, int on);
/* 目前生效的兩個門檻（已套用比例）：給系統層與測試看；板子沒有帳本時都是 0。 */
void node_ghost_limits(const node *n, unsigned *low, unsigned *hard);
/* The panel moves for 0.5 to 1 s per refresh. With nowait on (the system layer, while somebody operates the screen) a local show hands its picture over and returns; a show that is drawn while the panel still moves
 * is kept in the framebuffer, a later one replaces it, and the owner of the loop sends the newest one when the panel has stopped (node_present_due_now). Off (the default): every show returns when the panel is done.
 * It needs plat.display_settle; without it nothing changes. */
void node_present_nowait(node *n, int on);
/* What did somebody see at a moment? The caller numbers its pictures: the next local show carries `mark` (0 = nobody counts). node_shown_at gives the number of the newest picture that was finished on the panel
 * at `t` (now_ms of the platform): 0 and `*mark`; `*mark` = 0 when it is older than the last NODE_LIT_KEEP. -1 = not known: no local picture was finished yet (no panel, or one that is drawn in bands). A picture that
 * changed no pixel was on the panel as long as the one before it. */
void node_show_mark(node *n, uint32_t mark);
int node_shown_at(node *n, uint32_t t, uint32_t *mark);
int node_panel_moving(node *n);              /* 1 = a refresh that was not waited for is still running; 0 = the panel stands still (and node_last_present has its real t_end) */
int node_present_due(node *n);               /* 1 = a drawn picture waits for the panel */
void node_present_due_now(node *n);          /* sends the waiting picture, if there is one and the panel stands still */
void node_present_finish(node *n);           /* blocks until the panel shows what was drawn last (before a restart, before slow work that must not hold the picture back) */
/* 最近一次交給面板的刷新（量測互動延遲用）：seq 每次加一；t_start／t_end 是平台的 now_ms（呼叫 display_present 前後）。 */
void node_last_present(node *n, node_present_stat *out);

/* 工具：node_id 由名稱決定（和 hub/ids.py 的 node_id_for 一致） */
uint64_t node_id_for_name(const char *name);

/* 韌體 OTA 現在做到哪（任何 task 都可以呼叫）：畫面讀這一份，Hub 的 ota-status 是 Hub 自己推送的紀錄，不是它的來源。
 * DOWNLOADING 收到的比總數少；CHECKING 收滿了、等 Hub 的 finish（驗 sha256）；REBOOTING 驗過、切好槽、等重開機；FAILED 最近一次推送沒成功（連線斷、逾時、寫入或驗證失敗），
 * 舊版照常；使用者取消不算（abort 帶 reason＝cancelled）。FAILED 留到 node_ota_ack 或下一次 begin 通過。 */
enum { NODE_OTA_IDLE = 0, NODE_OTA_DOWNLOADING, NODE_OTA_CHECKING, NODE_OTA_REBOOTING, NODE_OTA_FAILED };
typedef struct {
    int state;
    char to[32];                      /* 目標版本（IDLE 時空字串） */
    uint32_t received, size;
    uint32_t elapsed_ms;              /* 從 begin 到現在（DOWNLOADING 與 CHECKING） */
    int pending_verify;               /* 1＝現在跑的是剛更新來的映像、還沒被標成有效（要等連上 Hub 並宣告成功，ota_mark_valid）：這時重開機 bootloader 會退回上一版，「更新成功」還不能說。平台沒有回滾機制（ota_info 為 NULL）時是 0 */
} node_ota_view;
void node_ota_view_get(node *n, node_ota_view *out);
void node_ota_ack(node *n);          /* 失敗的結果看過了：FAILED 變回 IDLE */
/* 使用者在裝置上取消下載（任何 task 都可以呼叫）：放掉收到一半的映像（舊版不動）、不算失敗；Hub 在下一塊 chunk 的回覆聽到 `ota_cancelled:`。
 * 只有 DOWNLOADING 做得到：回 0；CHECKING 之後（收滿了）回 -1（too_late）、沒有進行中的回 -2（not_active）。 */
int node_ota_cancel(node *n);


#ifdef __cplusplus
}
#endif
#endif
