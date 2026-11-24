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
    const char *screen_cap_id;
    int emissive;                     /* 1＝螢幕自己發光（LCD／OLED）：開機畫面是黑的，framebuffer 的空白色用 black（boards toml 的 spec.emissive） */
    unsigned partial_max;             /* 連續局部刷新的上限；0＝這塊板子不支援局部刷新（boards toml 的 spec.partial_max，契約 display.scene.spec.partial_max） */
    int partial_clean;                /* 1＝上一次刷新是局部，下一次醒來就算內容沒變也整頁一次洗掉殘色（boards toml 的 spec.partial_clean，契約 display.scene.spec.partial_clean）；0＝沒變就不刷 */
    unsigned partial_area_pct;        /* 單次局部的改變外框最多佔整頁幾％（spec.partial_area_pct）；0＝預設 50；100 以上＝不限 */
    unsigned partial_budget_pct;      /* 局部累積改變的面積到整頁幾％就整頁（spec.partial_budget_pct）；0＝不用 */
    unsigned full_after_s;            /* 距離上一次整頁幾秒就整頁（spec.full_after_s）；0＝不用 */
    int clean_fast;                   /* 1＝清殘影的整頁用快速整頁（spec.clean_fast；板子的 display_present_ex 看 node_present.fast） */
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

/* ---- display_present_ex 的刷新指示（node_refresh_decide 的結果）：整頁或局部 */
typedef struct {
    int partial;                      /* 1＝只驅動 rect 這個視窗；0＝整頁（rect 就是整頁） */
    node_rect rect;                   /* 改變的外框（沒對齊；板子自己依面板的限制放大，例如 E1002 的 x 要 8 的倍數） */
    unsigned partial_n;               /* 這一次之後的連續局部次數（整頁＝0） */
    int fast;                         /* 整頁時：1＝清殘影，板子可以用快速整頁（只有板子宣告 clean_fast 才會是 1）；板子沒有快速整頁就當一般整頁 */
} node_present;

/* 最近一次交給面板的刷新的紀錄（node_last_present）：量測「輸入→畫完→刷新開始→刷新結束」用 */
typedef struct {
    unsigned seq;                     /* 第幾次刷新（開機算起，每次交給面板加一） */
    uint32_t t_draw;                  /* 平台 now_ms：app 的畫面（場景）剛畫進 framebuffer 的時間（本機 show 回來；沒有就等於 t_start） */
    uint32_t t_start, t_end;          /* 平台 now_ms：呼叫 display_present 之前、之後（刷新是同步的：t_end 就是面板刷完） */
    int partial;                      /* 1＝局部 */
    int why;                          /* NODE_WHY_* */
    int fast;                         /* 快速整頁 */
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
} node_power_record;

/* ---- 平台函式表 */
typedef struct {
    void *ctx;
    /* 網路：net_connect 做完「連上區網＋連上 Hub 的 TCP」；0 成功。 */
    int (*net_connect)(void *ctx);
    int (*net_send)(void *ctx, const uint8_t *bytes, size_t n);                       /* 0 成功 */
    int (*net_recv)(void *ctx, uint8_t *buf, size_t cap, int timeout_ms);             /* >0 位元組、0 對方關閉、<0 錯誤、NODE_RECV_TIMEOUT */
    void (*net_close)(void *ctx);
    uint32_t (*now_ms)(void *ctx);                                                    /* 單調時間（毫秒，會繞回） */
    int (*random)(void *ctx, void *buf, size_t n);                                    /* 0 成功 */
    /* 把 framebuffer（每像素 1 byte，palette 索引）交給面板；會阻塞到刷新完成。 */
    int (*display_present)(void *ctx, const uint8_t *fb, int width, int height);
    /* 同上，但帶刷新指示（可為 NULL＝不支援局部刷新）：給了就一律用它（整頁也是），info 一定有；沒給就用 display_present、一律整頁。
     * 板子宣告了 spec.partial_max 卻沒給這個函式，核心不會要求局部刷新。局部時 fb 仍是完整的新畫面，rect 是要驅動的外框。 */
    int (*display_present_ex)(void *ctx, const uint8_t *fb, int width, int height, const node_present *info);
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
    int (*poll_button)(void *ctx);                                                    /* 0 沒有；否則 1 down、2 up、3 click、4 long（可為 NULL） */
    /* 多顆按鍵（可為 NULL）：板子宣告了幾個 input.button 能力就有幾顆，key 是依宣告順序從 0 起算的第幾顆，
     * 事件發在那個能力自己的 topic 上。有事件回 1 並填 *key 與 *code（同 poll_button：1 down、2 up、3 click、4 long），否則回 0。
     * 給了 poll_key 就不再呼叫 poll_button。 */
    int (*poll_key)(void *ctx, int *key, int *code);
    /* 按鍵喚醒（wake_reason＝NODE_WAKE_BUTTON）時是哪一顆叫醒的（可為 NULL）：0 起算；-1＝不知道（當作第 0 顆）。
     * 核心在醒來之後補發那一顆的 down、up、click（板子醒來時按鍵多半已經放開，平台看不到它）。 */
    int (*wake_key)(void *ctx);
    /* actuator.led（可為 NULL；宣告了 actuator.led 卻沒給，set 回 no_led）：color 已由核心對能力 spec 的 colors 檢查過，on 是 1／0。0 成功。 */
    int (*led_set)(void *ctx, const char *color, int on);
    /* audio.tone（可為 NULL；宣告了 audio.tone 卻沒給，play 回 no_tone）：hz（NODE_TONE_HZ_MIN 到 NODE_TONE_HZ_MAX）、
     * ms（1 到 NODE_TONE_MS_MAX）已由核心檢查。阻塞到響完。0 成功。 */
    int (*tone_play)(void *ctx, int hz, int ms);
    /* 觸控：0 沒有事件；否則 kind 是 1 tap、2 down、3 move、4 up（和契約的 TouchKind 同順序），x、y 是觸控座標。 */
    int (*poll_touch)(void *ctx, int *kind, int *x, int *y);                        /* 可為 NULL（沒有觸控的板子） */
    /* 傳輸層一個 frame 的 payload 上限（BLE 這種小 MTU 用）：回 0 就用預設 NODE_MY_MAX_RX。
     * 同時拿來宣告 max_rx 和切小 tx_buf（記憶體照大的配，只用小的）。回傳值不得小於 14（契約下限）。 */
    uint16_t (*transport_max_frame)(void *ctx);                                     /* 可為 NULL */
    /* 睡到某時：裝置上不會返回；Linux 版只是回報，讓測試可以接著模擬下一次醒來。 */
    void (*deep_sleep)(void *ctx, uint32_t seconds);
    void (*log)(void *ctx, const char *line);                                         /* 可為 NULL。不要把金鑰或密碼寫進去 */
    /* 有線待命（A，可為 NULL）：USB 接著時不深睡，改在 wired_wait 裡等喚醒。
     * wired_present：1＝USB host 在（供電與列舉都在）。wired_wait：等 timeout_ms，
     *   1＝收到喚醒（序列魔術字或按鈕）、0＝逾時、-1＝USB 已離開。 */
    int (*wired_present)(void *ctx);
    int (*wired_wait)(void *ctx, int timeout_ms);
    /* OTA（B，可為 NULL；全 NULL 表示這台不支援 OTA，begin 會被拒絕）：
     * ota_begin/write 寫「非目前執行」的槽；ota_finish 切換開機分區（還不重開機）；
     * ota_abort 放棄並清掉未完成寫入；ota_info 回目前分區名、是否有待驗證新版、執行中映像自己的版本字串（建置時蓋的，通常是 git hash）、
     * 以及是否有更新被 bootloader 拒絕過（回滾的痕跡）；
     * ota_mark_valid 在新版第一次成功連上 Hub 並完成宣告後呼叫（取消 bootloader 回滾）；
     * restart 在 finish 回覆送出後呼叫（裝置上不返回）。 */
    int (*ota_begin)(void *ctx, uint32_t size);
    int (*ota_write)(void *ctx, uint32_t offset, const uint8_t *data, size_t len);
    int (*ota_finish)(void *ctx);
    void (*ota_abort)(void *ctx);
    void (*ota_info)(void *ctx, char *slot, size_t slot_cap, int *pending, char *image, size_t image_cap, int *rejected);
    void (*ota_mark_valid)(void *ctx);
    void (*restart)(void *ctx);
    /* sys.firmware.rescue 的第二步（可為 NULL＝這台沒有 factory 救援映像，rescue 會被拒絕）：把開機分區指到 factory，不重開機
     * （重開機由 node_core 在回覆送出之後呼叫 restart）。回 0＝已指到 factory；其他＝沒切成（沒有 factory 分區、本來就在 factory、寫入失敗）。 */
    int (*ota_boot_factory)(void *ctx);
    /* display.backlight（可為 NULL＝這台沒有調光；板子宣告了 display.backlight 卻沒給，set／get 會回 no_backlight）：
     * level 已由 node_core 檢查過（spec.min_level 到 100）；backlight_set 回 0 成功並且之後 backlight_get 要回同一個值
     * （深睡醒來沿用是平台的事）；backlight_get 回目前亮度，不知道回 -1。 */
    int (*backlight_set)(void *ctx, int level);
    int (*backlight_get)(void *ctx);
    /* display.backlight 的螢幕亮滅（可為 NULL＝這台不管亮滅；宣告了 display.backlight 卻沒給，off／idle 回 no_backlight）：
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
    /* sys.log（可為 NULL＝這台不提供 tail；宣告了 sys.log 卻沒給，tail 會回 no_log_buffer）：
     * 從平台的 log 緩衝讀行。緩衝本身（環形、序號、溢位、色碼清理）不在 node_core：它在 Molt（molt/logring.h，
     * ESP-IDF 版由 molt/remote_log.hpp 從 ESP_LOG 餵進去），node_core 不認識 Molt，只認這個函式。
     * 參數與結果的語意見契約 sys.log.tail；成功回 0。text 區放各行文字（以 NUL 結尾），lines[i] 指出序號與位置。 */
    int (*log_tail)(void *ctx, int has_after, uint32_t after, uint32_t epoch, uint32_t max_lines,
                    char *text, size_t text_cap, node_logline *lines, uint32_t lines_cap, node_logread *res);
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
    /* sys.clock（可為 NULL＝這台沒有時鐘；宣告了 sys.clock 卻沒給，now 回 no_clock）：填 *out 並回 0。
     * 平台負責換算（UTC 秒、時區、本地時間欄位）；來源不可信（還沒有時間）時 source 填 "none"、數字欄位填 0，仍回 0。 */
    int (*clock_now)(void *ctx, node_clock *out);
    /* ext_call（可為 NULL＝這種能力一律 no_such_method）：板子宣告了、但 node_core 自己不處理的能力種類（現在只有 ui.widget：首頁的小工具）
     * 的呼叫交給平台的系統層。kind 是能力種類，args 是 CBOR map；平台把「回覆的 result map」寫進 out 並設 *out_len，回 0；
     * 回非 0＝這個方法不支援（node_core 回 no_such_method）。在持有 plat.lock 的狀態下被呼叫（網路 task）：不要在裡面呼叫 node_local_*。 */
    int (*ext_call)(void *ctx, const char *kind, const char *method, const uint8_t *args, size_t args_len, uint8_t *out, size_t out_cap, size_t *out_len);
} node_platform;

/* ---- 設定 */
typedef struct {
    const node_board *board;
    const char *name;                 /* 節點名稱；node_id 由它決定（sha256("edgeweave:node:"+name) 前 8 bytes），和 Hub 的 hub/ids.py 一致 */
    const uint8_t *key;               /* 每個節點一把的金鑰（HMAC 模式）；NULL＝用明文 token（只給本機 Hub） */
    size_t key_len;
    const char *token;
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
    unsigned partial_n;               /* 這次之後的連續局部刷新次數（持久，跨深睡） */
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
#define NODE_MY_MAX_RX 1024u
#define NODE_TONE_HZ_MIN 20
#define NODE_TONE_HZ_MAX 20000
#define NODE_TONE_MS_MAX 2000            /* 阻塞的：連線上的其他事要等它，所以不讓一次響太久 */
#define NODE_LOG_TAIL_MAX 40u            /* sys.log.tail 一次最多幾行（和 sim/node.py 的 LOG_TAIL_MAX_LINES 同一個數字） */
#define NODE_LOG_TEXT_BYTES 2400u        /* 一次回覆的文字量上限（BLE 上每 ~500 bytes 一個 indication，別放太大） */
#ifndef NODE_FB_MAX
#define NODE_FB_MAX 131072              /* framebuffer 最大的位元組數（每像素 1 byte）：支援到 640×172 的橫條（3.49 Touch LCD 要 110080 bytes） */
#endif

typedef struct node node;

struct node {
    node_config cfg;
    node_platform plat;
    uint8_t *fb;                      /* 呼叫者給的 framebuffer（width*height bytes） */
    size_t fb_size;
    volatile unsigned partial_override;   /* node_set_partial_max：0＝用板子的 partial_max */
    volatile unsigned quiet_after_ms;     /* node_set_quiet_clean：互動中延後洗殘影；0＝不延後 */
    volatile uint32_t last_input_ms;      /* node_note_input：使用者最後一次輸入的 now_ms */
    volatile int has_input;
    int clean_owed;                       /* 有一次洗殘影因為互動而延後，還欠著（整頁刷新會清掉） */
    node_present_stat lat;                /* 最近一次交給面板的刷新（node_last_present） */
    uint32_t draw_ms;                     /* 本機 show 剛把場景畫進 framebuffer 的時間（0＝這一輪沒有） */
    int fb_scratch_warned;            /* 存檔沒有暫存區的警告已經印過（每次開機一次） */
    size_t fb_spare;                  /* fb 後面多給的位元組數（node_init 的 fb_size 超過 width*height 的部分）：存檔／還原畫面時當打包用的暫存區 */
    node_result result;

    /* 連線 */
    bl_driver drv;
    uint8_t tx[NODE_MY_MAX_RX + 3u];
    uint8_t wire[NODE_MY_MAX_RX + 6u];
    uint8_t rx[NODE_MY_MAX_RX + 3u];
    uint16_t pending[16];
    bl_msg_client client;
    uint8_t in[512];
    size_t in_len, in_off;
    int opened, finished;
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
    uint16_t topic_base[16];          /* 每個能力的第一個數據點 topic */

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
    long partial_area;                /* 上一次整頁以來，局部刷新的外框面積總和（像素；只在 RAM，開機歸零：partial_budget_pct 的記帳） */
    uint32_t full_ms;                 /* 上一次整頁（或開機）的 now_ms：full_after_s 的記帳 */
    unsigned partial_n;               /* 連續局部刷新次數（state 的第 11 個 byte）：整頁歸零；面板上累積了幾次局部刷新，不能只靠 RAM */
    int panel_unsure;                 /* 1＝面板上現在是什麼不確定（上次刷新失敗，或畫了離線標記但存檔沒跟上）：下一次一定整頁（state 的第 12 個 byte） */

    /* OTA 進行中（不持久；斷電或逾時就放棄，舊版照常） */
    int ota_active, ota_restart, ota_rescue, wired_again;
    int hub_settled;                  /* node.sleep.settled 收到了（node_hub_settled）；每輪開頭歸零 */
    int fb_live;                      /* RAM 裡的 framebuffer 就是面板上現在的畫面（同一次開機）：之後每一輪不要再從存檔還原（沒存檔的板子會被歸成空白） */
    uint32_t deliver_t;               /* 最近一次處理完一則 Hub 送來的訊息的時間（會睡的螢幕在 hold 中等請求停下來才上屏，見 present_settle_ms） */
    uint32_t hold_t;                  /* 電池模式：最近一次還看到「螢幕亮著、不該收尾」的時間（0＝沒有）；收尾的等待從它起算 */
    int checkin_pending;              /* 有線待命的定時 check-in 觸發的這一輪：醒來原因記 timer（用過就清） */
    uint32_t ota_size, ota_received, ota_last, ota_progress;
    node_sha256 ota_sha;
    uint8_t ota_expect[32];

    /* 本機入口（node_local_call）的狀態：origin 是目前這次 dispatch 的來源；cap_* 是回覆的攔截緩衝（非 NULL 時 publish 不送出，改寫進它） */
    int call_origin;
    uint8_t *cap_buf;
    size_t cap_cap, cap_len;
    int cap_overflow;
    int state_valid;                  /* state_load 做過了（node_local_call 要在 state_save 之前確保，免得把沒讀過的零值寫回去） */

    /* sys.log.tail 的工作區（不放 stack：ESP-IDF 的 main task 堆疊不大） */
    char log_text[NODE_LOG_TEXT_BYTES];
    node_logline log_lines[NODE_LOG_TAIL_MAX];
};

/* 這塊板子的 framebuffer 要給多少位元組：width*height（每像素 1 byte），加上存檔／還原畫面時打包用的暫存區（依調色盤大小壓成 1／2／4／8 bpp）。
 * 打包後放得進 NODE_RPC_MAX 的小螢幕不需要暫存區，所以回的就是 width*height；大螢幕（800×480 的 192,000 bytes）放不進，要多給這一段，
 * 否則睡前的存檔會被略過、醒來的畫面是空白（平台通常把大的 framebuffer 放 PSRAM）。 */
size_t node_fb_needed(const node_board *board);

/* fb 要給 node_fb_needed(board) 位元組（至少 width*height，且 width*height 不大於 NODE_FB_MAX）。 */
int node_init(node *n, const node_config *cfg, const node_platform *plat, uint8_t *fb, size_t fb_size);

/* 做一次完整的醒來。回傳 0（結果在 n->result）；平台出錯（例如沒有 fb 空間）回 -1。
 * 結束時呼叫 plat.deep_sleep（awake_forever 時除外）。 */
int node_run_cycle(node *n);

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

/* Hub 已經說「這次同步沒有更多東西要送」（node.sleep.settled）了嗎：每次連上 Hub（一輪開始）歸零，收到 settled 設 1。
 * 電源迴圈在待機的計時器醒來時，拿它決定能不能提早睡（舊 Hub 從不送它，電源政策退回時間上限）。任何 task 都可以呼叫。 */
int node_hub_settled(node *n);
/* 把 settled 旗標歸零（電源迴圈每次醒來時呼叫：上一條連線留下的旗標不能算數）。 */
void node_hub_settled_clear(node *n);

/* 本機的救援入口（系統層的開機組合鍵用；和 sys.firmware.rescue 同一件事，只是不經網路、不等一輪結束）：
 * 丟掉進行中的 OTA、把開機分區指到 factory（plat.ota_boot_factory）、重開機（plat.restart）。成功時裝置上不返回；
 * 回 -1＝這台沒有救援映像或切不過去（留 log，維持原狀）。 */
int node_request_rescue(node *n);

/* 連續局部刷新的上限換成 max（系統設定「殘影清除」：少／平衡／多＝8／4／2）；0＝用板子宣告的預設。
 * 這只是 node_refresh_decide 輸入的 partial_max 的覆寫（沒有第二份決策）：板子宣告的 partial_budget_pct 也按比例跟著放大縮小（max 等於板子的 partial_max 時完全不變）。
 * 板子不支援局部刷新（partial_max＝0）時沒有作用；比板子的預設大也照給（使用者選的）。可以從任何 task 呼叫（只是一個整數）。 */
void node_set_partial_max(node *n, unsigned max);

/* 互動中不洗殘影（node_refresh.h 的 quiet_after_ms）：平台（系統層）把「使用者碰過畫面」告訴節點，節點決定刷新時就知道使用者還在操作。
 * node_set_quiet_clean：使用者最後一次輸入之後要安靜 ms 毫秒才洗殘影；0＝不延後（預設，行為照舊）。node_note_input：現在有輸入（從任何 task 呼叫）。
 * node_idle_clean_wait_ms：欠著一次洗的話還要等幾毫秒（0＝現在可以洗；-1＝沒欠）。node_idle_clean：欠著而且已經閒置夠久就整頁洗一次（快速整頁若板子宣告 clean_fast），回 1＝洗了。 */
void node_set_quiet_clean(node *n, unsigned ms);
void node_note_input(node *n);
long node_idle_clean_wait_ms(node *n);
int node_idle_clean(node *n);
/* 最近一次交給面板的刷新（量測互動延遲用）：seq 每次加一；t_start／t_end 是平台的 now_ms（呼叫 display_present 前後）。 */
void node_last_present(node *n, node_present_stat *out);

/* 工具：node_id 由名稱決定（和 hub/ids.py 的 node_id_for 一致） */
uint64_t node_id_for_name(const char *name);


#ifdef __cplusplus
}
#endif
#endif
