/* ew_system 的內部結構（apphost.c、fgapp.c、prov_*.c 共用；不是對外介面）。 */
#ifndef EW_SYS_PRIV_H
#define EW_SYS_PRIV_H

#include <stdint.h>
#include <string.h>

#include "ew_latency.h"
#include "ew_inbox.h"
#include "ew_pivot.h"
#include "ew_swipe.h"
#include "ew_shell.h"
#include "ew_system.h"
#include "powerlog.h"
#include "node_cbor.h"
#include "node_sha256.h"
#include "ew_scene.h"

/* Capability gating (docs/design/capability-gating.md): the board's declared capabilities, as EW_CAP_<KIND> macros, from the file the build generates next to the board header
 * (-DEW_CAPS_HEADER='"board_<key>_caps.h"'). A macro that is not defined is 0: without a header no gated capability is compiled. */
#ifdef EW_CAPS_HEADER
#include EW_CAPS_HEADER
#endif
#ifndef EW_CAP_SYS_OVERLAY
#define EW_CAP_SYS_OVERLAY 0
#endif
#ifndef EW_CAP_SYS_INSPECT
#define EW_CAP_SYS_INSPECT 0
#endif
#ifndef EW_CAP_SYS_CAPTURE
#define EW_CAP_SYS_CAPTURE 0
#endif
#ifndef EW_CAP_AUDIO_MIC
#define EW_CAP_AUDIO_MIC 0
#endif
#ifndef EW_CAP_AUDIO_SPEAKER
#define EW_CAP_AUDIO_SPEAKER 0
#endif
#ifndef EW_CAP_CAMERA_STILL
#define EW_CAP_CAMERA_STILL 0
#endif
/* The blob store (blob.c) exists for a board that has something that makes or takes blobs: a picture of the screen, a recording, a playback, a camera picture. */
#define EW_HAS_BLOB (EW_CAP_SYS_CAPTURE || EW_CAP_AUDIO_MIC || EW_CAP_AUDIO_SPEAKER || EW_CAP_CAMERA_STILL)
#ifndef EW_CAP_SENSE_MOTION
#define EW_CAP_SENSE_MOTION 0
#endif
#ifndef EW_CAP_SYS_DEBUG
#define EW_CAP_SYS_DEBUG 0
#endif

#define EW_PAGE_MAX 32               /* sys.app.page: a page name has at most this many bytes (with the \0) */
#define EW_LAUNCH_MAX 64             /* the launch arguments of an app (a small CBOR map) */
#define EW_SYS_LCAPS 22              /* what ew_apphost_build_caps adds by itself when the platform gives every driver: 11 always, http, wifi, cellular, the 7 of CAPGATE.toml, haptic (tests/test_node_caps.py) */
#define EW_MAX_LCAPS (NODE_MAX_CAPS + EW_SYS_LCAPS)   /* 本機能力表：板子宣告的（node_init 的上限）加上系統層自己的，放得下全部 */
#define EW_MAX_HANDLES 28     /* 一個 app 最多綁幾個能力 */
#define EW_MAX_NEEDS 24
#define EW_MAX_SUBS 24
#define EW_APP_ID_MAX 28
#define EW_MAX_PENDING 12     /* 一輪事件裡最多排幾個還沒處理的呼叫 */
#define EW_REMOTE_Q 24
#define EW_OUT_MAX 65536u     /* 本機呼叫的回覆（result map）上限 */
#define EW_MSG_MAX (EW_OUT_MAX + 1024u)
#define EW_ARG_MAX ((size_t)NODE_RPC_MAX)
#define EW_SAMPLE_MS 60000u   /* 前景 app 訂閱電量時，每隔多久取一次樣 */
#define EW_MAX_APPS 56        /* 目錄裡最多幾個 app（內建加上各儲存的；測試版的模擬器帶 30 多個測試 app，系統 app 多一個就要多留幾個；1-12 今天 App 加入後 48 格被系統＋測試 app 占滿，SD 卡上的 app 進不來） */
#define EW_MANIFEST_MAX 12288u   /* app.cbor 最大這麼多位元組（和 runtime/app_manifest.py 的 MANIFEST_MAX 同一個數） */

enum { EW_PROV_NODE = 0, EW_PROV_RASTER, EW_PROV_APPS, EW_PROV_STATUS, EW_PROV_WIDGET, EW_PROV_NOTIFY, EW_PROV_SETTINGS, EW_PROV_SOFTKEYS,
       EW_PROV_CHROME, EW_PROV_APP, EW_PROV_NET, EW_PROV_HAPTIC, EW_PROV_UPDATE, EW_PROV_REMOTE, EW_PROV_OVERLAY, EW_PROV_INSPECT, EW_PROV_CAPTURE, EW_PROV_MIC, EW_PROV_SPEAKER, EW_PROV_CAMERA, EW_PROV_MOTION };

/* 外框（chrome.c）：狀態列與 app 標題列由系統畫在每個前景 app 的最上面 */
#define EW_CHROME_TITLE_H 60         /* 標題列的高：接在狀態列下面（full 才有），最下面 2 px 是細線。狀態列的高是 shell 的資料：ew_chrome_bar_h */
#define EW_CHROME_TITLE_MAX 64       /* 標題最多這麼多位元組（含 \0） */
#define EW_CHROME_ITEMS 40           /* 外框一次最多附加幾個場景元素 */

/* 網路請求佇列（prov_net.c）：net.http 的請求排隊等同步窗口，這一輪事件處理完（ew_system_step）才送 */
#define EW_HTTPQ 4
#define EW_KEEP_AWAKE_MAX_S 600u
#define EW_STORE_MAX 16384u          /* 一個 app 的 weave.store 整份（CBOR）最大這麼多位元組 */
#define EW_PERM_NET 0
#define EW_PERM_NOTIFY 1
#define EW_PERM_CONTROL 2
#define EW_PERM_OVERLAY 3            /* sys.overlay, sys.inspect, sys.capture (the contract's permission class `overlay`) */
#define EW_PERM_MIC 4                /* audio.mic (the contract's `mic`) */
#define EW_PERM_SPEAKER 5            /* audio.speaker (the contract's `speaker`) */
#define EW_PERM_CAMERA 6             /* camera.still (the contract's `camera`) */
#define EW_PERM_COUNT 7
enum { EW_PERM_AUTO = 0, EW_PERM_ASK = 1, EW_PERM_DENY = 2 };

/* App 自訂軟鍵（softkeys.c）：兩顆鍵（EW_SK_KEYS，編號 2 與 3，是哪兩顆實體鍵由 shell 決定）；窄帶高 36（最下面），標籤最多 8 個字 */
#define EW_SK_STRIP_H 36
#define EW_SK_LABEL_CHARS 8
#define EW_SK_LABEL_MAX 40

/* ---- 向 Hub 借能力（remote.c） */
#define EW_RCALLS 8                  /* 同時在路上的遠端呼叫（含綁定、含 blob 上傳的每一步）：滿了回 busy */
#define EW_ROPS 24                   /* 排著的訂閱／取消訂閱 */
#define EW_RDATAQ 4                  /* 排著等 ui task 處理的遠端數據點（滿了丟新的：數據點是盡力而為） */
#define EW_RDATA_MAX 8               /* 一個能力種類最多幾個數據點（契約目錄裡最多的是 touch 的 3 個）：遠端能力記每個數據點的 topic */
#define EW_RSPEC_MAX 192             /* 遠端能力的 spec（CBOR）最多這麼大；放不下就當空的 */
#define EW_RARGS_MAX 3600            /* 一個遠端呼叫的 args 上限（node_core 的送出緩衝是 4096，扣掉信封） */
#define EW_BIND_WAIT_MS 2500         /* 啟動 app 時等 Hub 回綁定的最久時間（之後當作離線） */

/* 啟動 app 時要不要等 Hub 的綁定（ew_apphost_bind）。等的時候整台沒反應（按鍵、觸控都排在後面），所以只有使用者自己打開的 app 等。 */
typedef enum {
    EW_BIND_WAIT = 0,                /* 等答案（最多 EW_BIND_WAIT_MS）：app 的 main 一跑，向 Hub 借的能力就在線；Hub 回來時也等 */
    EW_BIND_LATER,                   /* 首頁：馬上開，向 Hub 借的能力先是離線，答案到了再 found；Hub 回來時的重新綁定也一樣不等 */
    EW_BIND_NEVER                    /* 小工具的快照更新（pass）：只有一輪，等不到任何回覆，不問 */
} ew_bind_mode;

enum { RC_FREE = 0, RC_QUEUED, RC_SENT, RC_DONE };    /* ew_rcall.state */
typedef struct {
    uint8_t state;
    uint8_t sync;                    /* 綁定：ui task 站在那裡等（不走事件） */
    uint8_t orphan;                  /* 沒人要這個回覆了（app 停了、等逾時）：回來就丟掉 */
    uint8_t bind;                    /* 綁定的請求，ui task 沒有在等：回覆經事件到，ew_remote_drain 接上（bind_answered），不是 app 的呼叫 */
    uint8_t hold;                    /* queued but not to be sent yet: its arguments carry blob handles that are still being sent to the Hub (blob.c) */
    uint8_t bx;                      /* this slot is one step of a blob upload (hub.blob begin, chunk or commit), not a call of an app (blob.c) */
    uint32_t token;
    uint32_t gen;                    /* 發出時的前景代數（ew_system.fg_gen）：換過 app 的回覆不交給新的 app */
    int64_t lua_id;                  /* app 的呼叫編號 */
    uint64_t node;
    int perm;                        /* 這個呼叫用到的權限類別（EW_PERM_*；-1＝沒有）：Hub 回 ask 時問這一類 */
    char cap[28], method[40];
    char app_id[EW_APP_ID_MAX], app_ver[24];
    uint8_t *args;
    size_t args_len;
    int ok;
    uint8_t *res;
    size_t res_len;
    char err[96];
} ew_rcall;

typedef struct {
    uint8_t op;                      /* NODE_REMOTE_SUBSCRIBE／UNSUBSCRIBE */
    uint8_t latest;
    uint16_t topic;
    uint64_t node;
} ew_rop;

typedef struct {
    uint64_t node;
    uint16_t topic;
    uint8_t *data;                   /* ew_alloc 配的 */
    size_t len;
} ew_rdata;

/* 向 Hub 借來的一個能力（Hub 綁定的結果，或 Hub 還沒回答時的佔位）；ew_cap 的 id、kind、spec 指到這裡，app 綁著的期間有效 */
typedef struct {
    char node[24], id[28], kind[32];
    uint64_t node_id;
    uint16_t topic[EW_RDATA_MAX];    /* 契約裡這個種類的第 i 個數據點在來源節點上的 topic；0＝不知道 */
    uint8_t spec[EW_RSPEC_MAX];
    size_t spec_len;
    uint8_t bound;                   /* 1＝Hub 綁定過（可以呼叫）；0＝佔位（還沒問到 Hub） */
} ew_rcap;

typedef struct {
    const char *id;
    const char *kind;
    const uint8_t *spec;                 /* CBOR map */
    size_t spec_len;
    const ew_kind_def *def;              /* 契約目錄（數據點與方法參數名稱） */
    int provider;
    int role;                            /* input.button：對應的語意（EW_ROLE_*） */
    const char *const *methods;          /* 允許 app 呼叫的方法 */
    unsigned nmethods;
    int rid;                             /* 遠端能力的來源識別 */
} ew_cap;

typedef struct {
    ew_cap *cap;
    uint8_t online;
    uint8_t remote;
} ew_handle;

typedef struct {
    int handle;
    char name[16];
} ew_sub;

typedef struct {
    int64_t id;
    int handle;
    char method[40];
    uint8_t *args;                       /* app 給的 args（CBOR map，Lua 的字串還是 bytes）；plat.alloc 配的 */
    size_t args_len;
} ew_pending;


typedef struct {
    uint8_t role;
    uint8_t code;
} ew_rkey;
typedef struct {
    uint8_t kind;
    int16_t x, y;
} ew_rtouch;

/* ---- 安裝（install.c）：Hub 經 sys.install 推來的 app 套件，先收進 apps/<id>.new/，驗過才換上 */
#define EW_INST_MAX_FILES 16u        /* 一個套件最多幾個檔案（含 app.cbor）；和 runtime/app_manifest.py 的 FILES_MAX 同一個數（tests/test_app_install.py 核對） */
#define EW_INST_MAX_BYTES 1048576u   /* 一個套件最大位元組數（同 PACKAGE_MAX） */
#define EW_INST_CHUNK_MAX 8192u      /* 一塊最多這麼大：寫 SD 時網路 task 拿著鎖，塊小一點輸入才不會卡 */
#define EW_INST_IDLE_MS 60000u       /* 收到一半卻這麼久沒有新資料：下一次 begin 可以把它丟掉重來 */
#define EW_INST_PATH_MAX 48          /* 套件裡一個檔案的相對路徑最長（含 \0） */
#define EW_INST_REV_MAX 64
#define EW_INST_LIST_PAGE 5          /* list 一頁幾個 app（回覆放得進節點的 ext 緩衝） */
enum { INST_IDLE = 0, INST_STAGING, INST_READY, INST_QUEUED, INST_RUNNING, INST_DONE, INST_FAILED };   /* ew_inst.state */
enum { OP_NONE = 0, OP_INSTALL, OP_REMOVE, OP_ROLLBACK };                                              /* ew_inst.op */
typedef struct {
    char path[EW_INST_PATH_MAX];
    uint32_t size, got;
    uint8_t sha[32];
} ew_inst_file;
typedef struct {
    uint8_t state;                       /* install.c 的 INST_*（ew_lock 保護） */
    uint8_t op;                          /* 排好的動作（OP_*） */
    int store;                           /* 這次安裝裝到哪個儲存（EW_STORE_*） */
    int res_store;                       /* 最後一個動作做完之後 app 住在哪（-1＝不在外部儲存） */
    char id[EW_APP_ID_MAX];
    char rev[EW_INST_REV_MAX];
    int perms[EW_PERM_COUNT];            /* 安裝時選好的權限（EW_PERM_*；-1＝沒指定） */
    ew_inst_file files[EW_INST_MAX_FILES];
    unsigned nfiles, cur;                /* cur：正在收第幾個檔案 */
    uint32_t total, received, last_ms;
    node_sha256 sha;                     /* 正在收的那個檔案的雜湊 */
    char res_op[10], res_id[EW_APP_ID_MAX], error[96];   /* 最後一個動作的結果（done／failed 時有意義） */
} ew_inst;

/* ---- 小工具快照（prov_widget.c）：每個 app 一格（有快照或宣告了 [widget]），順序就是首頁的順序 */
#define EW_MAX_WIDGETS 12
#define EW_WIDGET_MAX_BYTES 16384u        /* 一張快照（場景 CBOR）上限；超過整份拒絕 */
#define EW_WIDGET_MAX_ELEMS 40
#define EW_WIDGET_W_SMALL 214
#define EW_WIDGET_W_WIDE 440
#define EW_WIDGET_H_SMALL 120
#define EW_WIDGET_H_WIDE 100              /* wide 的預設高；可以自己給 h，最高 EW_WIDGET_H_WIDE_MAX */
#define EW_WIDGET_H_WIDE_MAX 160
typedef struct {
    char app[EW_APP_ID_MAX];
    char name[32];                       /* 顯示名稱（遠端 app 自己帶；本機的從 app 表來） */
    uint8_t size;                        /* EW_WSIZE_*；還沒發布過＝宣告的第一種 */
    uint8_t declared;                    /* app.toml 宣告了 [widget] */
    uint8_t shown, remote, has;
    int16_t h;
    int64_t at;                          /* 最後發布的時間（Unix 秒；不知道＝0） */
    uint8_t *scene;                      /* 場景 CBOR（plat.alloc 配的） */
    size_t len;
} ew_widget;

/* ---- 通知（prov_notify.c；骨架：只在記憶體裡） */
#define EW_MAX_NOTICES 16
typedef struct {
    uint8_t kind;                        /* 0 decide、1 remind、2 info、3 update */
    uint8_t unread;
    uint32_t id;                         /* post 回給 app 的編號 */
    char app[EW_APP_ID_MAX];             /* 發的人（系統自己發的是 "system"） */
    int64_t at;
    char title[80];
    char detail[120];
} ew_notice;

typedef struct {
    int64_t id;                          /* 等回覆的呼叫編號 */
    int is_get;                          /* net.http.get（method 不在 args 裡） */
    uint8_t *args;                       /* net.http 的 args（CBOR map，plat.alloc 配的） */
    size_t args_len;
} ew_httpq_item;

/* net.wifi 的一件慢事（prov_net.c）：掃描與加入要等無線電，和 net.http 一樣讓 app 的呼叫晚一點才回覆；同一時間只做一件（另一個回 busy）。
 * join 的 args 帶著密碼：放在這裡的複本用完就歸零再釋放，不留在任何佇列裡。 */
enum { EW_WOP_NONE = 0, EW_WOP_SCAN, EW_WOP_JOIN };
typedef struct {
    uint8_t op;                          /* EW_WOP_* */
    int64_t id;                          /* 等回覆的呼叫編號 */
    uint8_t *args;                       /* join 的 args（CBOR map，plat.alloc 配的）；scan 沒有 */
    size_t args_len;
} ew_wifiop;

/* 互動的次數（只給 ew_system_info 與測試看；延遲本身的分佈在 ew_latency.c 的累計器）：每次輸入造成一次面板刷新就累計一次 */
typedef struct {
    unsigned inputs;                     /* 互動輸入的次數（輕點、放開、按鍵點擊／長按、滑動） */
    unsigned painted;                    /* 其中造成面板刷新的次數 */
    unsigned partial, full;              /* 刷新是局部還是整頁 */
    unsigned full_in_use;                /* 整頁，但不是頁面自己需要的、也沒搭著大更新（forced_full／no_baseline／over_half／no_partial／piggyback 以外，也就是 why＝debt：小更新碰到債太高的格子）：使用中多出來的一次閃，越少越好 */
} ew_lat;

/* 系統資源的快取與紀錄（resources.c）：沒有任何一份是別處的第二份——電源紀錄的差在 powerlog.c，app 的目錄在 appcat.c，這裡只存「量出來的大小」與「開機以來的 Lua 記憶體最高用量」。 */
typedef struct {
    char id[EW_APP_ID_MAX];
    uint8_t src;                         /* 量的時候這個 app 在哪個儲存（EW_SRC_*）：換了儲存就要重量 */
    uint8_t sized;                       /* bytes、prev_bytes、data_bytes 量好了 */
    uint32_t bytes, prev_bytes, data_bytes;
    uint32_t peak_kb;                    /* 開機以來 Lua 記憶體最高用量（KB，進位）；0＝沒跑過 */
} ew_res_app;

/* 每個 App 的耗電（resources.c）：電流讀數只在這裡積分，帳記在電源帳（powerlog.c）；這裡只留「上一筆讀數的時間與當時誰在前景」和占比的快取（占比是算出來的，不存）。 */
typedef struct {
    uint8_t armed;                       /* at_ms 有值（排下一次取樣用，讀不到電流或時鐘也照排：不會空轉） */
    uint8_t have;                        /* 有基準：下一筆讀數可以算一段電荷 */
    uint32_t at_ms;                      /* 上一次取樣的 now_ms */
    int64_t epoch;                       /* 上一次取樣的 UTC 秒（睡眠期間 now_ms 不一定在走，用它補） */
    char owner[EW_APP_ID_MAX];           /* 上一次取樣時的前景（"" ＝ 系統） */
    uint8_t cls;                         /* 上一次取樣時的狀態：0 醒著沒鎖、1 鎖著 */
    ew_plog_share share[EW_MAX_APPS];    /* 目錄裡第 i 個 app 的占比（快取） */
    ew_plog_share share_sys;
    uint8_t share_ok;                    /* 快取有效（還沒過期、目錄沒變） */
    uint32_t share_at;
} ew_res_pw;

typedef struct {
    ew_plog plog;                        /* 24 小時的電源帳（powerlog.c） */
    ew_res_pw pw;
    int64_t bucket;                      /* 上一次取樣是 epoch 的第幾個 5 分鐘 */
    ew_res_app app[EW_MAX_APPS];
    unsigned napps;
    struct {
        uint8_t known, present;
        uint32_t total_kb, used_kb;
    } store[EW_STORE_COUNT];
    uint8_t scanning;                    /* 背景量測進行中（ui task 空檔一次量一項） */
    uint8_t dirty;                       /* app 或儲存變了：下一次有人要資料就重量 */
    unsigned phase, idx;                 /* 量到哪：phase 0 儲存、1 app */
    uint32_t scanned_at;                 /* 上一次量完的時間（now_ms，0＝沒量過） */
    uint8_t *tmp;                        /* 量 weave.store 大小用的暫存（EW_STORE_MAX，PSRAM；量完釋放） */
} ew_res;

/* 系統更新（ew_update.c）：seen／at／target 是存在 kv 的小紀錄，其餘只在記憶體 */
typedef struct {
    char seen[32];                       /* 上次看到跑的版本（空＝還沒有紀錄） */
    char target[32];                     /* 一次推送要去的版本（下載開始時寫下；空＝沒有） */
    int64_t at;                          /* seen 第一次被看到的時間（Unix 秒；0＝不知道）＝這個版本裝好的時間 */
    int64_t done_at;                     /* 這次開機第一次看到「更新成功」的時間：看過（ack）時變成 at，不然要等使用者按好才算成「裝好的時間」 */
    int loaded;
    int saw_push;                        /* 這次開機看過那次推送（node_core 回報過下載、檢查、重新開機或失敗） */
    int raised;                          /* 更新的結果頁這次開機已經帶出來過 */
    char notified[32];                   /* 「有新版」通知已經為哪個版本發過（這次開機；ew_lock 保護） */
    char back[8];                        /* 退回之後第一次解鎖要顯示的原因：node_trial_back 的字（ap、host）；空＝沒有（沒有、或已經顯示過）。存在 kv */
    uint32_t back_id;                    /* 讀過的那一份試開機 log 的身分：同一份只收一次（Hub ack 之前每次開機都讀得到它）。存在 kv */
    int back_read;                       /* 這次開機已經讀過試開機 log */
} ew_upd;

/* The state of one running app (one "session"): the fields below belong to the app that runs now. A second session (the overlay, overlay.c; an app that updates its widget, widget_pass.c) parks the foreground app by copying this block out,
 * runs in the same fields, and puts the block back when it closes (session.c). Only these fields are copied; everything else of ew_system belongs to the system. Keep both uses of the macro in step: it is the one list. */
#define EW_SESSION_FIELDS \
    uint8_t *lastshow;                   /* 前景 app 最後一次 show 的 args（設定頁「清除殘影」的整頁刷新用） */ \
    size_t lastshow_len; \
    void *loaded[2];                     /* rt_load 剛讀進記憶體的外部 app 檔案（rt_unload 要釋放的） */ \
    int fg_kind; \
    const ew_app_def *fg_def; \
    rt *rt; \
    ew_handle handles[EW_MAX_HANDLES]; \
    unsigned nhandles; \
    uint8_t need_first[EW_MAX_NEEDS], need_count[EW_MAX_NEEDS];   /* 每個 need 綁到的 handle 範圍（init 訊息分組用） */ \
    ew_cap rcaps[EW_MAX_HANDLES];                                 /* 向 Hub 借來的能力（這個 app 綁著的期間有效）；rid＝rinfo 的索引 */ \
    ew_rcap rinfo[EW_MAX_HANDLES]; \
    unsigned nrinfo; \
    uint8_t rbound;                                               /* Hub 那邊有（或請求在路上，正要有）這個 app 的綁定（結束時要 release） */ \
    uint8_t need_local[EW_MAX_NEEDS];                             /* 每個 need 的本機提供者個數（離線時綁定的依據） */ \
    ew_sub subs[EW_MAX_SUBS]; \
    unsigned nsubs; \
    ew_pending pend[EW_MAX_PENDING]; \
    unsigned npend; \
    char fail[160];                      /* 這一輪 app 出的錯（空＝沒有） */ \
    int sample_req; \
    uint32_t last_sample; \
    uint8_t chrome_mode;                 /* EW_CHROME_* */ \
    uint8_t chrome_back;                 /* 標題列左邊畫返回箭頭 */ \
    char chrome_title[EW_CHROME_TITLE_MAX];   /* 空＝用 app 名稱 */ \
    uint32_t chrome_sig;                 /* 最近一次畫上去的狀態列內容的指紋（分鐘、未讀數、網路、電量…）：變了才需要重畫 */ \
    int16_t hit_bell[4], hit_gear[4], hit_back[4];   /* 最近一次畫上去的可點區域 { x, y, w, h }（w＝0 沒有）：系統自己處理這些點擊 */ \
    uint8_t chrome_dirty;                /* 外框的內容（未讀數）在這一輪裡變了：這一輪處理完比對、需要才重畫 */ \
    int chrome_touch;                    /* 一次接觸從外框區域開始：吃到放開為止，不送給 app */ \
    const char *fg_reason;               /* 這次前景的原因（launch、unlock）：foreground 資料點帶它 */ \
    int64_t last_minute;                 /* 最近一次發過 minute 的整分鐘（本地時間的分鐘數）；-1＝還沒有 */ \
    uint32_t shown_gen;                  /* 前景 app 的畫面更新幾次了（show 成功就加一）：分鐘重畫外框前看它有沒有已經重畫過 */ \
    ew_httpq_item httpq[EW_HTTPQ]; \
    unsigned nhttpq; \
    ew_wifiop wifiop;                    /* net.wifi 排著的一件事（掃描或加入）；op＝EW_WOP_NONE 就是沒有 */ \
    uint8_t fg_perm[EW_PERM_COUNT];      /* 前景 app 的權限（EW_PERM_*），啟動時讀進來 */ \
    uint8_t *store; \
    size_t store_len; \
    int store_dirty; \
    uint32_t store_retry_at;             /* 上一次沒存成：這個時間之後再試（0＝沒有失敗過） */ \
    int lock_ui;                         /* the foreground app is the lock screen (set when it starts, cleared when it stops): the clock block and the ambient hint go with it */ \
    ew_pivot pivot;                      /* 前景 app 訂閱了 swipe 時，一次接觸的滑動判斷（ew_pivot.c） */ \
    int pivot_swallow;                   /* 這一次接觸已經判成滑動：吃掉到放開為止（接觸的其餘部分不送給 app） */ \
    int launch_pass;                     /* 這一次啟動是 pass（init 的 settings 帶 pass="1"） */ \
    char sk_label[EW_SK_KEYS][EW_SK_LABEL_MAX];   /* App 設的軟鍵標籤（softkeys.c）：0＝中鍵（2）、1＝右鍵（3）；換前景時清掉 */ \
    char page[EW_PAGE_MAX];             /* the page name the app declared (sys.app.page); empty = none */ \
    uint8_t launch[EW_LAUNCH_MAX];      /* the arguments the system started the app with, a CBOR map (sys.app.get: launch) */ \
    size_t launch_len; \
    uint32_t pic_no, pic_first;         /* the number of this app's newest picture (node_show_mark), and the first number that is its own: what was pressed on an older one was pressed on somebody else's screen */ \
    uint8_t pic_done;                   /* this run's picture for the next launch is kept already (recent.c) */

/* What is remembered of an app that ran (recent.c) */
#define EW_PLACE_MAX 32              /* sys.app.place: a place has at most this many bytes (with the \0) */
typedef struct {
    char id[EW_APP_ID_MAX];              /* empty = free */
    char rev[48];                        /* the version the picture is of */
    char place[EW_PLACE_MAX];
    uint8_t *scene;                      /* the args of the app's show, nothing added */
    size_t scene_len;
    uint8_t mode, back;                  /* the chrome around it */
    char title[EW_CHROME_TITLE_MAX];
    char sk_label[EW_SK_KEYS][EW_SK_LABEL_MAX];
    uint32_t used;
} ew_recent;

/* The block above as a type of its own: where the running app is put aside (session.c) */
typedef struct {
    EW_SESSION_FIELDS
} ew_sess;

/* The overlay (overlay.c, only when the board declares sys.overlay): a second app session next to the foreground app. While it is open the running-app fields of ew_system (EW_SESSION_FIELDS)
 * are the overlay's and the foreground app's block sits in `parked`; `scratch` is where the overlay's block waits while the foreground's is put back for a moment (to compose, inspect, capture). */
#if EW_CAP_SYS_OVERLAY
#define EW_OVL_MODE_MAX 16
#define EW_NOTICE_MAX 48                     /* the notice of a closing overlay: at most 40 bytes of text are accepted (with the \0 it fits) */
typedef struct {
    uint8_t open;                        /* an overlay session is the running app */
    uint8_t closing;                     /* ew_overlay_close is running */
    uint8_t open_req;                    /* the foreground app asked for an overlay (sys.overlay.open): done when its turn is over */
    uint8_t close_req;                   /* the overlay asked to be closed (sys.overlay.close): done when its turn is over */
    uint8_t dropped;                     /* the last compose left the overlay out (the scene would have had too many elements) */
    char notice[EW_NOTICE_MAX];          /* sys.overlay.close{notice}: the line to put at the top of the foreground when the overlay closes by its own request */
    char ask_under[EW_APP_ID_MAX];       /* a permission question was raised by the overlay: the app that was under it ... */
    char ask_ret[EW_APP_ID_MAX];         /* ... the overlay's own app ... */
    char ask_mode[EW_OVL_MODE_MAX];      /* ... and the mode it was open in; after the answer the app under comes back and the overlay opens again (empty = no question is waiting) */
    char open_mode[EW_OVL_MODE_MAX];     /* the `mode` of the pending open request */
    uint32_t mark;                       /* its newest picture (node_show_mark) */
    ew_sess *parked;                     /* the foreground app's session (heap) */
    ew_sess *scratch;                    /* the overlay's session while the foreground's is the running one (heap) */
    uint32_t parked_gen;                 /* the foreground app's fg_gen */
    uint8_t *scene;                      /* the elements of the overlay's last scene: concatenated CBOR items (heap) */
    size_t scene_len;
    unsigned n;                          /* how many elements that is */
} ew_ovl;
#endif

/* ---- blobs (blob.c) and the microphone (audio_mic.c): big data of the system layer lives in PSRAM, the app holds a handle */
#define EW_BLOBS_MAX 6                   /* the table's size; the shell's max_blobs is at most this */
#define EW_BLOB_REFS 3                   /* handles one call may carry */
#define EW_BLOB_CHUNK 3072u              /* bytes of a blob in one hub.blob.chunk (the request has to fit EW_RARGS_MAX) */
#define EW_BLOB_WINDOW 3                 /* chunks in flight at once (the link keeps their order) */
#define EW_BLOB_TYPE_MAX 20
#define EW_MIC_RATE 16000u               /* audio/pcm16: 16 kHz, 16 bit, mono */
enum { BLOB_FREE = 0, BLOB_FILLING, BLOB_READY };

typedef struct {
    uint32_t id;                         /* not reused while the device runs; 0 = a free entry */
    uint32_t gen;                        /* the session (fg_gen) that owns it: dropped when that session stops */
    uint8_t state;                       /* BLOB_* */
    uint32_t len;                        /* bytes that are there */
    uint32_t cap;                        /* bytes reserved */
    char type[EW_BLOB_TYPE_MAX];
    uint8_t *data;                       /* PSRAM (ew_alloc) */
} ew_blob;

enum { BUP_IDLE = 0, BUP_BEGIN, BUP_DATA, BUP_COMMIT };
typedef struct {
    uint8_t active;                      /* a call with handles waits for its blobs to reach the Hub (one at a time) */
    uint32_t main_token;                 /* the held call */
    uint8_t n, cur;                      /* the handles of that call and the one that is going now */
    uint32_t id[EW_BLOB_REFS];
    uint8_t phase;                       /* BUP_* for blob `cur` */
    uint8_t wait;                        /* a begin or a commit is in flight */
    uint32_t sent, acked;                /* bytes of the current blob handed to the net task / answered by the Hub */
    uint8_t inflight;
    node_sha256 sha;
    uint8_t *buf;                        /* the request that is being built (the net task encodes it before it asks for the next one) */
} ew_bup;

#if EW_CAP_AUDIO_MIC
typedef struct {
    uint8_t active;                      /* a recording is going on */
    uint8_t ended;                       /* it stopped by itself and the blob waits for `stop` */
    uint32_t id;                         /* its blob */
    uint32_t gen;                        /* the session that started it */
    uint32_t samples, max_samples;
    uint32_t level_at;                   /* samples at the last `level` event */
    int peak;                            /* the loudest sample since the last `level` event (0 to 32768) */
} ew_mic;
#endif

#if EW_CAP_AUDIO_SPEAKER
typedef struct {
    uint8_t active;                      /* a playback is going on */
    uint32_t gen;                        /* the session that started it */
    uint8_t *data;                       /* the bytes it plays (the blob's, taken over; freed when the playback is over) */
    uint32_t samples;
    unsigned volume;                     /* 0 to 100: what the next playback starts with (set_volume, the shell's start value) */
    uint8_t volume_set;                  /* volume has its value (the shell's start value is read once) */
    const char *owed;                    /* the `why` of a playback that ended while its session was parked (behind an overlay, during a widget pass); NULL = nothing to tell. One is enough: one session is parked at a time */
    uint32_t owed_gen;                   /* that session */
} ew_spk;
#endif
#if EW_CAP_CAMERA_STILL
enum { EW_CAMP_IDLE = 0, EW_CAMP_WORKING = 1, EW_CAMP_READY = 2, EW_CAMP_FAILED = 3 };
typedef struct {
    uint8_t phase;                       /* EW_CAMP_*: a shot is going on / its picture waits for `get` / it failed and `get` says why */
    uint32_t gen;                        /* the session that started it */
    uint32_t id;                         /* the blob of the picture (READY) */
    uint32_t bytes;
    uint16_t w, h;
    char why[16];                        /* FAILED: no_camera, timeout, aborted, no_memory, error */
} ew_cam;
#endif

struct ew_system {
    ew_sysplat p;
    node *node;
    struct { EW_SESSION_FIELDS };        /* the running app (a C11 anonymous struct: s->rt, s->handles...) */
    uint8_t next_launch[EW_LAUNCH_MAX];  /* the launch arguments (a CBOR map) of the next app that is started; taken by that start */
    size_t next_launch_len;
#if EW_CAP_SYS_OVERLAY
    ew_ovl ovl;
#endif
#if EW_HAS_BLOB
    ew_blob blobs[EW_BLOBS_MAX];         /* ew_lock protects the table (the net task reads a blob to send it); the bytes of a READY blob never change */
    uint32_t blob_seq;
    ew_bup bup;
#endif
#if EW_CAP_AUDIO_MIC
    ew_mic mic;
#endif
#if EW_CAP_AUDIO_SPEAKER
    ew_spk spk;
#endif
#if EW_CAP_CAMERA_STILL
    ew_cam cam;
#endif
    char banner[48];                     /* sys.overlay.close{notice}: the one line the next draw of the foreground puts at its top (scene_compose.c); empty = none */
    char banner_on[48];                  /* the line the last draw put there (empty = none): the redraw of the home page for new widgets keeps it (ew_app_widgets_changed) */
    uint8_t banner_slim;                 /* the banner is the system's own one-line hint (16 px, ew_update.c: why the old image came back), not an overlay's notice (28 px) */
    uint8_t banner_hold;                 /* the draw in progress is not a present (capture, inspect): leave the banner for the next one */
    ew_keyroute kr;
    uint32_t boot_ms;

    ew_cap lcaps[EW_MAX_LCAPS];
    unsigned nlcaps;
    uint8_t *argbuf;                     /* 轉成 text 之後的 args */
    uint8_t *outbuf;                     /* 本機呼叫的回覆 */
    uint8_t *msgbuf;                     /* 給 app 的訊息 */
    uint8_t *stash;                      /* 遠端 app 最後一張畫面（show 的 scene） */
    size_t stash_len;

    /* 投遞佇列（plat.lock 保護） */
    ew_inbox inbox;
    ew_rkey rkeys[EW_REMOTE_Q];
    unsigned rk_head, rk_tail;
    ew_rtouch rtouches[EW_REMOTE_Q];
    unsigned rt_head, rt_tail;
    volatile unsigned home_posted;       /* 左鍵點過幾次（投遞當下就加一，並中止正在跑的那一輪） */
    unsigned home_taken;                 /* 已經處理的次數 */
    unsigned home_skip;                  /* 一輪結束時就先回首頁了：佇列裡對應的那個 HOME 動作不用再做一次 */
    uint32_t marks;                      /* the pictures so far (every show of an app, an overlay, a launch picture has its number) */
    uint32_t launch_mark;                /* the launch picture of the app that starts now; 0 = none */
    uint32_t reply_mark;                 /* the picture the call that is answered now made; 0 = none */
    struct { int on, known, up, x, y; uint32_t t_down, t_up, seen; } press;     /* the contact that is going on (ew_press_note): what its finger saw when it came down */
    int swallow;                         /* 滑動解鎖時手指還沒放開：這一次接觸的其餘部分吃掉，到 up（滑動沒有 tap） */
    volatile int hub;
    volatile int wifi;                   /* 平台最後一次回報的 Wi-Fi 狀態（ew_system_wifi_changed）；和 hub 一起決定「狀態變了」 */
    volatile unsigned status_gen;        /* Wi-Fi 或 Hub 連線翻轉一次就加一（sys.status 的 changed 資料點也是這時候發） */

    /* app 目錄（appcat.c）：只有 ui task 動；apps_dirty 由任何 task 設（ew_system_storage_changed、安裝完成） */
    const ew_app_def *apps[EW_MAX_APPS];
    unsigned napps;
    volatile int apps_dirty;

    ew_inst inst;                        /* 安裝的狀態（install.c；net task 收、ui task 換上） */

    /* 前景 */
    uint32_t fg_gen;                                              /* 前景換過幾次 app（遠端回覆認這個，不交給新的 app） */
    uint32_t rtoken;
    ew_rcall rcalls[EW_RCALLS];                                   /* ew_lock 保護：ui task 排隊、net task 取走與回覆 */
    ew_rop rops[EW_ROPS];
    unsigned rop_head, rop_tail;
    ew_rdata rdq[EW_RDATAQ];
    unsigned rd_head, rd_tail;
    char notice[160];
    char pending_launch[40];
    char open_arg[40];                   /* sys.settings.open：設定 app 要直接停在哪個 App 的設定頁（init 時只用一次） */
    char open_op[12];                    /* sys.settings.open 的 op：remove／rollback＝直接停在那個 App 的確認頁（空＝設定頁；init 時只用一次） */

    /* 外框（chrome.c）：前景 app 的狀態列與標題列；換前景時回到 app.toml 的預設 */
    int bat_pct;                         /* 狀態列用的電量（快取，每分鐘與每次 sys.status 重讀） */
    int bat_charging;                    /* 同一份快取：ew_status.charging（1＝有外部供電、0＝沒有、-1＝不知道） */
    uint32_t bat_at;
    int bat_valid;
    uint8_t cell_up, borrow_up, borrow_paired, borrow_fault;          /* 最近一次讀 plat.status 時 4G、借網路的狀態（和電量同一份快取） */
    uint8_t cell_state;                  /* 同一份快取：ew_status.cellular_state（EW_CELLST_*） */
    uint8_t cell_roaming;                /* 同一份快取：ew_status.cellular_roaming */
    char cell_carrier[32];               /* 同一份快取：ew_status.cellular_carrier */
    uint8_t wifi_asleep;                 /* 同一份快取：ew_status.wifi_asleep（電源政策刻意關著 Wi-Fi）；擁有者與讀法在 prov_net.c（ew_net_note_status、ew_net_wifi_icon） */
    uint8_t wifi_level;                  /* Wi-Fi 訊號等級（EW_WIFI_LEVEL_*，帶遲滯：上一次的答案要留著）；Wi-Fi 沒有 IP 時清掉，下一次連線重新開始 */

    /* 生命週期與時間（prov_app.c） */
    char fg_from[40];                    /* sys.app.get 的 from：開這個 app 之前在前景的 app（空＝系統自己開的，例如開機）；同一個 app 自己重開、待機解鎖回來都保留（fgapp.c launch_ex） */
    char leaving[40];                    /* 剛停掉的前景是誰：下一個 app 的 fg_from（fgapp.c 的 leave_front 寫、launch_ex 用掉） */
    char standby_from[40];               /* 進待機之前前景 app 的 fg_from：解鎖時把它還回去 */
    char from_next[40];                  /* 下一次 launch_ex 要用的 fg_from（解鎖回來用；from_next_set＝有） */
    int from_next_set;
    volatile uint32_t keep_until_ms;     /* sys.app.keep_awake 到期的 now_ms */
    volatile uint8_t keep_on;

    /* 網路（prov_net.c） */
    int64_t last_sync;                   /* 最後一次同步（連上 Hub 的時刻：同步窗口結束、鎖定開始、即時模式的每分鐘）的 Unix 秒；0＝沒有。唯一的主人是 ew_net_mark_synced */
    volatile int net_cancel;             /* HOME 按下：進行中的請求盡快放棄 */
    ew_borrow_state borrow_state;        /* 借網路時上一次回覆給的 nonce（borrow_net.c；零＝沒有，下一個請求先去拿） */

    /* 權限（perm.c）與第一次使用的詢問 */
    char ask_app[EW_APP_ID_MAX];         /* 等使用者回答的 app 與權限（空＝沒有）：詢問頁（ask app）從它讀 */
    uint8_t ask_perms;                   /* the classes the question asks about, one bit each (1 << EW_PERM_*): every class of the app's needs that is still "ask" is asked at once */

    /* weave.store（store.c）：前景 app 的整份存放（CBOR map），啟動時讀、改了就存 */

    /* 小工具與通知（widgets／notices 由 plat.lock 保護：Hub 上的 app 經 net task 也會發布） */
    ew_widget widgets[EW_MAX_WIDGETS];
    unsigned nwidgets;
    int widgets_ready;
    ew_notice notices[EW_MAX_NOTICES];
    unsigned nnotices;
    uint32_t notice_seq;                 /* 下一則通知的編號 */

    /* 待機：進待機之前的前景，離開時回到它 */
    int standby;                         /* 待機頁在畫面上（鎖定的唯一狀態；變更只經 fgapp.c 的 lock_set，ew_lock 保護） */
    int lock_req;                        /* 鎖定已經請求、待機頁還沒畫好（ew_lock 保護）；和 standby 一起答 ew_system_lock_state */
    uint32_t lock_since;                 /* 這一次鎖定開始的時間（請求的那一刻；ew_lock 保護） */
    int standby_prev_kind;
    char standby_prev[40];
    int ambient_once;                    /* the updates of an unlock in progress are ambient too (set when the lock ends, cleared when the app that comes back has had its first turn) */
    unsigned lock_ticks;                 /* minute ticks of the lock screen so far (the T0 count of the power record) */
    int lock_clock_paused;               /* the lock screen shows --:-- instead of the time (before a deep sleep); cleared when the lock begins or ends; under ew_lock */
    int64_t lock_day;                    /* 省電鎖定畫面：日期行上次畫到的本地日期序（epoch 日）；-1＝還沒畫過；under ew_lock */
    volatile uint32_t wake_req, wake_done;   /* the power loop woke the system for a tick or a redraw / the ui task finished the step that did it: busy while they differ */
    ew_swipe swipe;                      /* 待機頁的滑桿解鎖手勢（ew_swipe.c） */
    int home_panel;                      /* 下一次開首頁要停在哪一片：0＝首頁（預設）、1＝通知、2＝App；開過一次就回到 0 */
    ew_lat lat;                          /* 互動的次數（ew_system.c） */
    uint8_t lat_pend;                    /* 有一個輸入（點擊、按鍵）還沒有畫面：app 把重畫留到這一輪最後（weave.defer）；畫面出來才算它的延遲（ew_system.c 的 lat_settle） */
    int lat_pend_kind;
    uint32_t lat_pend_t, lat_pend_pop, lat_pend_seq;
    ew_recent *recent;                   /* recent.c: shell->recent_apps entries, NULL until the first one */
    uint32_t recent_seq;
    struct {                             /* a picture that was handed to the panel without waiting: its latency is counted when the panel has stopped (ew_system.c, panel_note) */
        int on, kind;
        uint32_t t_in, t_pop;
        node_present_stat st;
    } lat_open;
    struct ew_mark *mark;                /* debug_mark.c: the mark of Debug Mode (NULL = this device has none); under the node's lock */
    struct ew_usb *usb;                  /* usb_remote.c: the line to the computer on the cable (NULL = it was never open) */
    ew_latency latency;                  /* 互動延遲的直方圖（ew_latency.c；ew_lock 保護：ui task 寫，電源紀錄在 net task 取走） */

    int full_req;                        /* 設定頁「清除殘影」：這一輪處理完整頁刷新一次 */

    /* 小工具快照更新（widget_pass.c） */
    int pass_open;                       /* 一輪開著、還沒跑完 */
    unsigned pass_i;                     /* 輪到目錄裡第幾個 app */
    unsigned pass_left;                  /* 這一輪還有幾個 app 沒輪到 */
    uint32_t pass_since;                 /* 這一輪什麼時候開始的 */
    unsigned pass_gen;                   /* 這一輪（或上一輪）開始時的 status_gen：不一樣＝狀態變過，快照過期了 */
    int pass_run;                        /* 現在正在跑的 app 是快照更新，不是前景（ew_lock 保護） */
    int pass_yield;                      /* 使用者有動作：正在跑的那個要停下來讓路（ew_lock 保護） */
    uint32_t input_ms;                   /* 最後一次使用者輸入（now_ms；ew_lock 保護） */
    uint32_t last_pass_ms;
    int pass_ever;
    unsigned passes;                     /* 跑完幾輪 */
    unsigned widget_gen;                 /* 首頁畫得出來的小工具內容變過幾次（publish、clear） */
    unsigned pass_seen;                  /* 首頁讀過的是哪一次 */
    /* 設定 */
    uint8_t sysset[EW_SYSSET_COUNT];     /* 系統設定的選項編號 */
    volatile int settings_event;         /* 前景 app 的設定被改了：這一輪處理完送 settings 訊息給它 */
    int boot_noted;                      /* 這次開機已經記進「最近 24 小時開機次數」 */
    uint32_t boot_try_at;                /* 下一次嘗試記的時間（時鐘還沒校準時隔一段再試） */

    /* 救援組合鍵 */
    volatile uint32_t vold_t;            /* when volume down went down inside the boot window (0 = not held); written by the input task, read by the ui task (rescue.c) */
    volatile uint8_t rescue_held;        /* it came up again after a hold that was long enough; written by the input task, taken by the ui task */
    int rescue_done;

    ew_res res;                          /* 系統資源（resources.c） */

    ew_upd upd;                          /* 系統更新的小紀錄與這次開機的狀態（ew_update.c） */

    /* 觀察 */
    unsigned launches, failures, limit_hits, full_refreshes, rescues;
};

/* ew_system.c：把一個事件放進投遞佇列（任何 task 都可以呼叫） */
void ew_push_event(ew_system *s, const ew_ev *e);
int ew_system_queued(ew_system *s);                      /* 佇列裡還有事件 */

/* app_package.c: what an app package is (pure functions, also used by firmware/ew_solo) */
typedef struct {                             /* the arguments of sys.install.begin */
    char id[EW_APP_ID_MAX];
    char rev[EW_INST_REV_MAX];
    int target;                              /* EW_STORE_SD 或 EW_STORE_INTERNAL */
    int perms[EW_PERM_COUNT];                /* -1＝不指定（先問我） */
    ew_inst_file files[EW_INST_MAX_FILES];
    unsigned nfiles;
    uint32_t total;
} ew_pkg_begin;
int ew_ver_cmp(const char *a, const char *b);                                     /* 版本比較（點分隔的數字）：-1、0、1 */
int ew_app_id_ok(const char *id);                                                 /* app id 的規則：英數開頭、英數與 - _，少於 EW_APP_ID_MAX 位元組 */
/* A manifest as an ew_app_def with its strings and tables, in one allocation with the def first (releasing it releases all). in_place = 1: the manifest itself stays where it is for as long as the def is used (flash), so
 * no copy of it is kept. NULL: `why` has the reason. */
ew_app_def *ew_manifest_build(void *(*alloc)(void *, size_t), void (*release)(void *, void *), void *ctx, const uint8_t *blob, size_t len, int in_place, char *why, size_t whycap);
int ew_pkg_begin_parse(const uint8_t *args, size_t n, ew_pkg_begin *a, char *why, size_t wc);     /* 0 = the request is in order; -1: why = the error for the reply */
int ew_pkg_chunk_parse(const uint8_t *args, size_t n, int64_t *offset, const uint8_t **data, size_t *len, char *why, size_t wc);
int ew_pkg_arg_id(const uint8_t *args, size_t n, char *id, size_t cap);           /* the `id` of remove and rollback */
int ew_pkg_files_match(const uint8_t *blob, size_t len, const ew_inst_file *files, unsigned nfiles, const char *rev, char *why, size_t wc);
int ew_perm_key(const char *key, size_t n);                                       /* "net"／"notify"／"control" → EW_PERM_*；其他 -1 */
const char *ew_perm_name(int perm);                                               /* the key of a class ("" = no such class) */
const char *ew_perm_label(int perm);                                              /* what the owner reads for it: 連網路, 發通知, ... The only place with these words */
int ew_perm_of_kind(const char *kind);                                            /* the class that using a kind asks for (EW_PERM_*), -1 = none */

/* app_msg.c: the messages between an app and its host (pure functions, also used by firmware/ew_solo) */
typedef struct {                             /* one message of the app; the pointers are into the message */
    char op[16], method[40], name[16];
    int64_t id, handle;
    const char *msg, *key;                   /* log and error; store_set */
    size_t msg_len, key_len;
    const uint8_t *args, *value;             /* call; store_set (NULL: not in the message) */
    size_t args_len, value_len;
} ew_app_msg;
const ew_kind_def *ew_kind_find(const char *kind);                                /* the kind in the contract catalogue; NULL = not there */
int ew_msg_parse(const uint8_t *cbor, size_t n, ew_app_msg *m);
void ew_msg_put_cap(ncbor_w *w, unsigned handle, int online, const char *node, const char *id, const char *kind, const uint8_t *spec, size_t spec_len, const ew_kind_def *d);
void ew_msg_put_need(ncbor_w *w, const ew_app_need *nd, unsigned ncaps);          /* the name of a need and its map, up to and including the head of `caps`: ncaps x ew_msg_put_cap follow */
void ew_msg_put_metrics(ncbor_w *w);
#define EW_MSG_REPLY_HEAD 40u            /* the head of a reply, at most */
void ew_msg_reply_head(ncbor_w *w, int64_t id, int ok);                           /* a reply up to its `result` (or `error`), which the caller writes next */
size_t ew_msg_reply(uint8_t *out, size_t cap, int64_t id, const uint8_t *result, size_t len, const char *error);     /* error NULL = ok with `result`; 0 = does not fit */
size_t ew_msg_add_uint(uint8_t *msg, size_t len, size_t cap, const char *key, uint32_t value);
size_t ew_msg_data(uint8_t *out, size_t cap, int handle, const char *name, const uint8_t *value, size_t len);

/* ew_cbor.c */
int ew_r_str(ncbor_r *r, const char **s, size_t *len);
int ew_cbor_text_fix(const uint8_t *in, size_t n, uint8_t *out, size_t cap, size_t *outlen);
int ew_cbor_map_find(const uint8_t *m, size_t n, const char *key, const uint8_t **v, size_t *vlen);
int ew_cbor_map_set_text(const uint8_t *m, size_t n, const char *key, const char *val, uint8_t *out, size_t cap, size_t *outlen);
int ew_cbor_map_set(const uint8_t *m, size_t n, const char *key, size_t klen, const uint8_t *val, size_t val_len, uint8_t *out, size_t cap, size_t *outlen);     /* any CBOR item; val NULL = take the key out */

/* raster_text.c */
#define EW_RASTER_HEAD 32u              /* what the reply has around the picture, at most */
typedef struct {
    const char *text;
    size_t len;
    const ew_font *font;
    int max_w, w, h;                    /* w, h: the size of the picture */
    size_t room;                        /* the bytes the reply needs, at most */
} ew_raster_job;
const char *ew_raster_plan(ew_raster_job *j, const ew_font *(*font_for_px)(void *, int), void *ctx, const uint8_t *args, size_t n);     /* NULL = planned; otherwise the error for the reply */
const char *ew_raster_result(const ew_raster_job *j, uint8_t *out, size_t cap, size_t *len);
int ew_where_match(const uint8_t *spec, size_t spec_len, const uint8_t *where, size_t where_len);

/* 小工具 */
void *ew_alloc(ew_system *s, size_t n);
void ew_free(ew_system *s, void *p);
void ew_logf(ew_system *s, const char *fmt, ...);
void ew_lock(ew_system *s);
void ew_unlock(ew_system *s);

/* prov_raster.c／prov_apps.c：寫 result map 到 s->outbuf，回傳長度（失敗時寫 {ok=false,error}） */
size_t ew_prov_raster(ew_system *s, const char *method, const uint8_t *args, size_t n);
size_t ew_prov_apps(ew_system *s, const char *method, const uint8_t *args, size_t n);
size_t ew_prov_status(ew_system *s, const char *method, const uint8_t *args, size_t n);
size_t ew_prov_settings(ew_system *s, const char *method, const uint8_t *args, size_t n);
/* ew_update.c：sys.update、更新方式「先問我」、開機後的更新結果 */
size_t ew_prov_update(ew_system *s, const char *method, const uint8_t *args, size_t n);
void ew_update_load(ew_system *s);                        /* 開機：讀小紀錄 */
void ew_update_step(ew_system *s);                        /* ew_system_step 每一輪呼叫 */
int ew_update_result_pending(const ew_system *s);         /* 有「已更新」或「沒更新成功」還沒給人看 */
const char *ew_update_boot_app(ew_system *s, const char *home);   /* 開機的第一個前景：有結果就是更新頁，否則 home */
/* softkeys.c：App 自訂軟鍵 */
size_t ew_prov_softkeys(ew_system *s, const char *method, const uint8_t *args, size_t n);
int ew_softkeys_active(const ew_system *s);
int ew_softkeys_usable_h(const ew_system *s);
unsigned ew_softkeys_mask(const ew_system *s);                        /* 被前景 app 自訂的實體鍵（有標籤而且訂閱了 press）：位元 1 << 鍵的編號 */
int ew_softkeys_number(const ew_system *s, int pkey);                 /* 軟鍵的編號：shell 的第一顆軟鍵 2、第二顆 3；不是軟鍵回 0 */
void ew_softkeys_clear(ew_system *s);
size_t ew_result_error(ew_system *s, const char *error);
size_t ew_result_not_supported(ew_system *s, const char *kind, const char *method);   /* "not_supported: <kind>.<method>" */
/* 把一行文字點陣化後畫成一張簡單的整頁畫面（fgapp 的備援畫面用）；回 0＝成功 */
int ew_show_text(ew_system *s, const char *title, const char *line);

/* chrome.c：外框（狀態列、標題列、軟鍵窄帶）——一個地方決定每個 app 的可用矩形，也是唯一把這些東西附加到 app 場景上的地方 */
size_t ew_prov_chrome(ew_system *s, const char *method, const uint8_t *args, size_t n);
void ew_chrome_reset(ew_system *s, const ew_app_def *def);                        /* 換前景：外框回到 app.toml 的預設 */
int ew_chrome_bar_h(const ew_system *s);                                           /* 狀態列的高（含最下面 2 px 粗線）：shell 的 chrome.bar_h，沒給用預設 */
void ew_chrome_rect(const ew_system *s, int *x, int *y, int *w, int *h);          /* 現在 app 可以畫的矩形 */
int ew_screen_w(const ew_system *s);                                                /* 螢幕（板子宣告的場景）的寬與高 */
int ew_screen_h(const ew_system *s);
const char *ew_chrome_mode_name(int mode);                                          /* EW_CHROME_* 的名字（sys.app.info 與 ui.chrome 回報用） */
void ew_chrome_build(ew_items *c);                                                 /* the chrome of the foreground app as items (scene_compose.c appends them to the scene) */
void ew_chrome_forget_hits(ew_system *s);                                           /* no chrome on the screen: nothing to tap */
int ew_chrome_touch(ew_system *s, int kind, int x, int y);                        /* 觸控落在外框上？回 1＝系統處理了（或吃掉了），不要送給 app */
void ew_chrome_refresh(ew_system *s, int force);                                  /* 外框的內容和畫上去的不一樣了（分鐘、未讀、網路、電量）就用最後一張畫面重畫；force＝一定重畫 */
void ew_chrome_resample(ew_system *s);                                            /* 4G、借網路的狀態變了：重讀平台狀態 */
void ew_chrome_note_status(ew_system *s, const ew_status *st);                               /* 有人剛讀過電量（sys.status）：更新狀態列的快取 */
/* store.c：weave.store 的持久化（app 啟動時讀、改了在這一輪結束時存） */
/* The one way the system layer reads the platform's kv. 0 = the whole record is in buf (*len > 0). Otherwise there is none (*len = 0) and buf holds nothing to look at: a read that broke halfway may have left a
 * part of the record there. A record that is there and cannot be read is in the log. */
int ew_kv_get(ew_system *s, const char *key, uint8_t *buf, size_t cap, size_t *len);
void ew_store_load(ew_system *s, const ew_app_def *def);
void ew_store_set(ew_system *s, const char *key, size_t key_len, const uint8_t *val, size_t val_len, int is_nil);   /* op=store_set 進來 */
void ew_store_flush(ew_system *s, int last);              /* last = 1: the app is about to go, there is no later try */
int ew_store_wait_ms(const ew_system *s, uint32_t now);  /* until the next try of a store that could not be saved; -1 = nothing waits */
size_t ew_store_put_init(ew_system *s, ncbor_w *w);                               /* 把整份寫成 init 訊息的 store 欄位 */
void ew_store_drop(ew_system *s, const char *app_id);                             /* app 被移除：刪掉它的存放 */
/* perm.c：權限（EW_PERM_*）：系統 app 一律自動，其他 app 預設「先問我」；第一次使用時問使用者 */
unsigned ew_perm_used(const ew_system *s, const ew_app_def *def);                 /* the classes the app's declared needs ask for: bit 1 << EW_PERM_* */
int ew_perm_state(ew_system *s, const ew_app_def *def, int perm);                 /* EW_PERM_* */
int ew_perm_set(ew_system *s, const ew_app_def *def, int perm, int state);        /* 0＝存好了 */
void ew_perm_load(ew_system *s, const ew_app_def *def);                           /* 啟動時讀進 s->fg_perm */
const char *ew_perm_state_label(int state);                                       /* 自動／先問我／不允許 */
/* 檢查前景 app 能不能用這類權限：回 NULL＝可以；否則回錯誤文字（"denied: …" 或 "ask: …"，後者同時排好詢問頁） */
const char *ew_perm_gate(ew_system *s, int perm);
void ew_perm_drop(ew_system *s, const char *app_id);
/* prov_app.c：sys.app（生命週期、保持清醒、自己的資訊）、sys.clock 的 minute、haptic */
size_t ew_prov_app(ew_system *s, const char *method, const uint8_t *args, size_t n);
size_t ew_prov_haptic(ew_system *s, const char *method, const uint8_t *args, size_t n);
int ew_app_home_again(ew_system *s);                                              /* HOME with home in front: foreground{reason="home"} when that app keeps its place; 0 = it does not */
void ew_app_widgets_changed(ew_system *s);                                        /* 首頁在前景、小工具的快照剛換新：發 foreground{reason="widgets"} */
void ew_app_foreground(ew_system *s);                                             /* 啟動完成之後發 foreground */
void ew_app_background(ew_system *s, const char *reason);                         /* 停掉之前發 background（給 app 存狀態的一輪） */
void ew_app_minute_arm(ew_system *s);                                             /* 啟動：整分鐘從現在算起 */
void ew_app_minute_tick(ew_system *s);                                            /* ew_system_step 每圈呼叫：整分鐘到了就發 minute、重畫外框 */
int ew_app_minute_wait_ms(ew_system *s);                                          /* 距離下一個整分鐘；沒有人需要就 -1 */
/* prov_net.c：net.status、net.http */
size_t ew_prov_net(ew_system *s, const ew_cap *cap, const char *method, int64_t call_id, const uint8_t *args, size_t n);
int ew_net_link(ew_system *s);                                                    /* EW_LINK_* */
void ew_net_note_status(ew_system *s, const ew_status *st);                       /* 讀過 plat.status：記下 Wi-Fi 是不是被刻意關著、算新的訊號等級（和電量同一份快取，chrome.c 的 apply_status 呼叫） */
int ew_net_wifi_icon(ew_system *s);                                               /* EW_WIFI_ICON_*：狀態列的網路圖示現在畫哪一張（沒有網路／網路休眠／好／普通／弱） */
void ew_wifi_run(ew_system *s);                                                   /* net.wifi 排著的掃描或加入在這裡做（ew_system_step 呼叫；阻塞到平台回來） */
void ew_net_run(ew_system *s);                                                    /* 同步窗口：把排著的請求一個一個送出去、回覆（ew_system_step 呼叫） */
void ew_net_drop(ew_system *s);                                                   /* 換前景：排著的請求丟掉 */
void ew_net_post_changed(ew_system *s);                                           /* 網路狀態可能變了：翻轉了就排一個 changed 給前景 app */
size_t ew_net_state_put(ew_system *s, ncbor_w *w);                                /* 寫 NetState map（changed 資料點） */
#define EW_DEFERRED ((size_t)-1)                                                   /* 提供者的回傳值：回覆晚一點才送（net.http） */

/* prov_widget.c／prov_notify.c */
unsigned ew_notify_unread(ew_system *s);                           /* 通知中心的未讀數（狀態列的鈴鐺） */
void ew_notify_drop_app(ew_system *s, const char *app_id);          /* app 被移除：它發的通知一起清掉 */
size_t ew_prov_widget(ew_system *s, const char *method, const uint8_t *args, size_t n);
size_t ew_prov_notify(ew_system *s, const char *method, const uint8_t *args, size_t n);
void ew_widgets_init(ew_system *s);       /* ew_system_start：宣告了 [widget] 的 app 先佔一格，再從 kv 讀回上次的快照與順序 */
void ew_widgets_free(ew_system *s);
int ew_caller_is_system(const ew_system *s);
int ew_widget_shown(ew_system *s, const char *app);            /* 設定頁的「放在首頁」：1＝放著、0＝拿掉、-1＝沒有這一格 */
int ew_widget_set_shown(ew_system *s, const char *app, int shown);   /* 同 ui.widget.place 的 shown；0＝成功、-1＝沒有這一格、-2＝存不下（沒有改） */
/* prov_settings.c（設定：系統設定、App 設定、開機次數記錄） */
void ew_settings_drop_app(ew_system *s, const char *app_id);    /* app 被移除：刪掉它的 App 設定 */
void ew_widget_drop(ew_system *s, const char *app);              /* app 被移除：清掉它的小工具快照 */
void ew_settings_load(ew_system *s);                      /* 開機：讀系統設定、套用（按鍵對照、殘影清除） */
/* app 的有效設定（預設值疊上使用者改過且仍然合法的值）：寫成 CBOR map 到 out；回長度，放不下回 0。init 訊息與 settings 事件用。 */
size_t ew_settings_effective(ew_system *s, const ew_app_def *def, uint8_t *out, size_t cap);
void ew_settings_deliver(ew_system *s);                   /* 把前景 app 的 settings 事件送出去（ew_fg_after_turn 呼叫） */
void ew_settings_note_boot(ew_system *s, uint32_t now);   /* 時鐘校準後記一筆這次開機（ew_system_step 呼叫，成功後不再做事） */
int ew_settings_boot_wait_ms(const ew_system *s, uint32_t now);
int ew_setting_check_cbor(const ew_setting_decl *d, const uint8_t *val, size_t n);   /* 測試用：一個 CBOR 值合不合宣告 */

/* appcat.c：app 目錄 */
const ew_app_def *ew_app_find(const ew_system *s, const char *id);               /* NULL＝沒有 */
int ew_app_exists(ew_system *s, const char *id);                                  /* 同 ew_app_find，但任何 task 都可以呼叫（經 ew_lock） */
unsigned ew_app_count(const ew_system *s);
const ew_app_def *ew_app_at(const ew_system *s, unsigned i);                      /* 依 order、id 排好 */
void ew_appcat_scan(ew_system *s);                                                /* 開機：掃描內建與各儲存 */
void ew_appcat_rescan(ew_system *s);                                              /* 儲存變了、安裝完成：重掃；前景 app 沒變就繼續，變了回首頁 */
void ew_appcat_free(ew_system *s);
int ew_appcat_check(ew_system *s, const uint8_t *blob, size_t len, const char *id, char *why, size_t wc);   /* 清單讀得懂、id 對：0＝可以；不行 why 填原因 */
int ew_app_file_path(const ew_app_def *d, const char *rel, char *out, size_t cap);   /* 外部 app 的檔案在儲存裡的路徑；不合法回 -1 */
void ew_widgets_declare(ew_system *s);                                            /* 宣告了 [widget] 的 app 先佔一格（開機與每次重掃） */

/* resources.c：給 App 唯讀的系統資源（sys.status 的 storage、power，sys.apps.list 的用量欄位，sys.app.get 的 Lua 記憶體）。量測在 ui task 的空檔一次一項做，快取起來；呼叫只讀快取。 */
typedef struct {
    int sized;                           /* bytes、data_bytes 量好了 */
    uint32_t bytes, prev_bytes, data_bytes;
    int has_prev;
    uint32_t peak_kb;                    /* 0＝沒跑過 */
} ew_res_usage;
void ew_res_start(ew_system *s);                                    /* 開機：讀回 24 小時電源帳 */
void ew_res_step(ew_system *s, uint32_t now);                       /* 每一輪：電源取樣（至多每 5 分鐘）、背景量測一項 */
int ew_res_wait_ms(const ew_system *s);                             /* 背景量測還沒完（而且沒鎖定）就回 0，否則 -1 */
int ew_res_power_wait_ms(const ew_system *s);                       /* 沒鎖定而且平台有電流讀數：到下一筆取樣的毫秒數（最多 1 秒）；否則 -1 */
const ew_plog_share *ew_res_power_share(ew_system *s, unsigned catalog_index);   /* 目錄第 i 個 app 的 24 小時耗電占比（沒有資料回 NULL） */
const ew_plog_share *ew_res_power_system(ew_system *s);             /* 「系統」的占比（沒有資料回 NULL） */
void ew_res_power_note(ew_system *s, uint32_t now);                 /* 每一輪結束：讀電流、把上一段的電荷記給當時的前景 */
void ew_res_dirty(ew_system *s);                                    /* app 或儲存的內容變了 */
void ew_res_want(ew_system *s);                                     /* 有 app 在要資料：快取過期或髒了就開始重量 */
int ew_res_ready(const ew_system *s);                               /* 沒有在量、而且量過一次 */
void ew_res_app_stopped(ew_system *s, const ew_app_def *def, size_t peak_bytes);   /* 前景 app 停了：記它的 Lua 記憶體最高用量 */
void ew_res_usage_get(ew_system *s, const ew_app_def *def, ew_res_usage *u);
size_t ew_res_storage(ew_system *s);                                /* sys.status.storage 的結果寫進 outbuf */
size_t ew_res_power(ew_system *s, int battery);                     /* sys.status.power 的結果寫進 outbuf */
unsigned ew_settings_reboots_24h(ew_system *s, int *known);         /* prov_settings.c：最近 24 小時開機次數（sys.settings.info 與 sys.status.get 共用）；known＝0 是時鐘還沒校準 */
uint32_t ew_fg_heap_limit(const ew_system *s, const ew_app_def *def);   /* fgapp.c：這個 app 的 Lua heap 上限 */

/* install.c */
int ew_install_call(ew_system *s, const char *method, const uint8_t *args, size_t args_len, uint8_t *out, size_t out_cap, size_t *out_len);   /* sys.install 的方法（net task）；-1＝沒有這個方法 */
int ew_install_request(ew_system *s, int op, const char *id, char *err, size_t err_cap);   /* remove／rollback 的請求（OP_REMOVE、OP_ROLLBACK）：Hub（sys.install）與設定頁（sys.settings.app_remove／app_rollback）同一個入口；0＝排上了，-1＝拒絕、err 是 "代碼: 原因" */
void ew_install_step(ew_system *s);                                              /* ui task：排好的 commit／remove／rollback 在這裡動手 */
void ew_install_recover(ew_system *s);                                           /* 開機：收拾上次中斷留下的 .new、.ready、.swap、.gone */

/* ew_system.c */
void ew_app_data_drop(ew_system *s, const char *app_id);                          /* app 的資料（存放、設定、權限、小工具、通知）全清；app 已經不在前景 */

/* prov_apps.c */
void ew_apps_notify_changed(ew_system *s, const char *op, const char *id, int ok);   /* sys.apps 的 changed：安裝、移除、退回做完了（ui task） */

/* apphost.c */
void ew_apphost_build_caps(ew_system *s);
void ew_apphost_add_local(ew_system *s, unsigned need, const ew_cap *c);         /* 把本機能力加進這個 need 的 handle（綁定中；一個 need 的 handle 要連續加） */
ew_rcap *ew_apphost_add_remote(ew_system *s, unsigned need, const char *kind);   /* 加一個向 Hub 借的 handle，回它的 rinfo（呼叫的人填；NULL＝handle 滿了） */
int ew_apphost_bind(ew_system *s, const ew_app_def *def, ew_bind_mode mode, char *why, size_t why_cap);
size_t ew_apphost_init_msg(ew_system *s, const ew_app_def *def, const char *notice);
int ew_apphost_send(void *ctx, const uint8_t *cbor, size_t n);        /* rt_platform.send：app → 系統 */
void ew_apphost_reset_app(ew_system *s);                              /* 清掉綁定、訂閱、待處理的呼叫 */
int ew_apphost_pump(ew_system *s);                                    /* 處理排著的呼叫，回覆一一送回 app */
void ew_apphost_deliver_data(ew_system *s, const ew_cap *cap, const char *name, const uint8_t *cbor, size_t len);
void ew_apphost_deliver_touch(ew_system *s, const ew_cap *cap, const char *name, const uint8_t *cbor, size_t len);
void ew_apphost_announce_offline(ew_system *s);
void ew_apphost_drop_pending(ew_system *s);                           /* 丟掉排著的呼叫（app 馬上要被停掉） */
void ew_present_last(ew_system *s, const char *refresh);              /* 把前景 app 最後一張畫面（重新附加外框）再畫一次；refresh 是 show 的 refresh 參數（full…），NULL＝auto */
void ew_apphost_reply(ew_system *s, int64_t id, size_t rlen);         /* 晚一點才有結果的呼叫（net.http、遠端）：把 outbuf 的 result 回給 app */
void ew_apphost_reply_error(ew_system *s, int64_t id, const char *error);   /* 同上，失敗的回覆 */
void ew_perm_ask(ew_system *s, int perm);                             /* perm.c：排好詢問頁（第一次用到這一類權限，答案寫回 kv 之後 app 重啟） */
const ew_cap *ew_apphost_find_cap(const ew_system *s, const char *id);
const ew_cap *ew_apphost_role_cap(const ew_system *s, int role);
int ew_apphost_subscribed(const ew_system *s, const char *kind);
int ew_apphost_subscribed_data(const ew_system *s, const char *kind, const char *name);   /* 前景 app 訂閱了這個能力種類的這個數據點 */

/* remote.c：向 Hub 借能力 */
int ew_remote_bind(ew_system *s, const ew_app_def *def, char *why, size_t why_cap);   /* 把 app 的 needs 交給 Hub：0＝handle 都建好了；1＝Hub 說綁不到（why）；-1＝問不到 Hub（沒連上、等逾時） */
void ew_remote_bind_later(ew_system *s, const ew_app_def *def);                       /* 同上，但不等：答案到了由 ew_remote_drain 接到 app 已有的 handle 上，app 收到 found */
void ew_remote_unbind(ew_system *s);                                                  /* app 停了：收回 Hub 那邊的綁定與訂閱、丟掉在路上的呼叫 */
int ew_remote_call(ew_system *s, const ew_pending *c, const ew_cap *cap, char *err, size_t err_cap);   /* 0＝排好了，回覆晚一點才有；-1＝馬上失敗（err） */
void ew_remote_subscribe(ew_system *s, unsigned hi, const char *name);                /* 前景 app 訂閱了一個向 Hub 借來的能力的數據點 */
void ew_remote_hub_changed(ew_system *s, int connected);                              /* ui task：Hub 連線翻轉：斷了＝全部離線；回來＝重新綁定、found */
void ew_remote_free(ew_system *s);                                                    /* ew_system_free：還沒釋放的呼叫與數據點 */
void ew_remote_drain(ew_system *s);                                                   /* ui task：做完的呼叫的回覆與到的數據點交給 app */

/* fgapp.c */
void ew_fg_launch(ew_system *s, const char *id, const char *notice);
void ew_fg_go_home(ew_system *s, const char *notice);
void ew_fg_stop(ew_system *s);
void ew_fg_after_turn(ew_system *s);        /* 一輪事件處理完：錯誤、quit、待處理的 launch */
void ew_fg_open_remote(ew_system *s);
int ew_fg_is_home(const ew_system *s, const char *id);
int ew_fg_home_in_front(const ew_system *s);          /* 前景是首頁（上面沒有疊著別的） */
void ew_fg_start_pass(ew_system *s, const ew_app_def *def);     /* 在空的一塊裡跑 def 的快照更新：啟動、請它結束（widget_pass.c 停掉它） */

/* session.c: the running app put aside while another one runs in its fields */
int ew_press_stale(const ew_system *s, const ew_ev *e);      /* a tap that was pressed while the screen still showed another app: not for this one */
uint32_t ew_sess_park(ew_system *s, ew_sess *out);
void ew_sess_unpark(ew_system *s, const ew_sess *parked, uint32_t gen);
void ew_sess_swap(ew_system *s, ew_sess *out, const ew_sess *in);

/* widget_pass.c: the apps that publish a home screen snapshot, run without making the user wait */
void ew_pass_ask(ew_system *s);
void ew_pass_apps_changed(ew_system *s);
void ew_pass_give_way(ew_system *s, const ew_ev *e);
void ew_pass_home_reads(ew_system *s);
int ew_pass_wait_ms(ew_system *s);
void ew_pass_step(ew_system *s);
void ew_full_refresh(ew_system *s);         /* 前景 app 目前那一頁整頁刷新一次（FULL）；前景不是 app 或還沒畫過就什麼都不做 */
void ew_fg_standby(ew_system *s, int on);   /* 進待機頁／回到進待機之前的前景 */
void ew_lock_request(ew_system *s);         /* 記下「已經請求鎖定」與開始時間（ew_system_request_lock、電源鍵與開機鎖定共用；已經鎖著或請求過就不動） */
void ew_fg_standby_refresh(ew_system *s);   /* locked: start the lock screen app again (its widgets and battery are drawn again; the clock block is the system's) */

/* rescue.c: the rescue combo (the shell's rescue key, pressed within rescue_window_ms of boot and held for rescue_hold_ms). The one place that judges it. */
void ew_rescue_key(ew_system *s, int pkey, int code, uint32_t t);   /* every physical key event, at the door: before the lock rule and before any queue */
void ew_rescue_step(ew_system *s);                                  /* ui task: the key was held long enough, or has been until now */
int ew_rescue_wait_ms(const ew_system *s, uint32_t now);            /* how long until it could be, -1 when nothing is held */

/* lockscreen.c */
void ew_lock_build(ew_items *c);                  /* the clock block of the lock screen, as items */
int ew_lock_wants_ambient(const ew_system *s);    /* the scene being shown is part of the lock: the refresh hint is ambient */
void ew_lock_tick(ew_system *s);                  /* a new minute while locked: redraw the clock block (no app runs) and log one line */
void ew_lock_clock_redraw(ew_system *s);          /* the pause of the clock changed: redraw the clock block (no app runs) */
/* prov_net.c */
void ew_net_mark_synced(ew_system *s);            /* the link to the Hub was confirmed now: last_sync = now (net.status) */
#define EW_LOCK_APP_ID "standby"                  /* the app that is the lock screen */

/* ---- overlay, inspect, capture (the gated capabilities). Where the capability is not compiled the calls below are no-ops, so the files that are always compiled need no #if of their own. */
#if EW_CAP_SYS_OVERLAY
int ew_overlay_is_open(const ew_system *s);                                   /* an overlay session is the running app */
int ew_overlay_open(ew_system *s, const char *app_id, const char *mode);     /* park the foreground app and start `app_id` in its own Lua state with the launch argument mode; 0 = open */
void ew_overlay_close(ew_system *s, const char *why);                        /* stop the overlay, put the foreground app back and draw it again (sys.overlay `closed` first); no-op when none is open */
int ew_overlay_turn_end(ew_system *s);                                       /* the end of a turn of the running app: open/close requests, quit, a launch request of the overlay; 1 = the running app changed, stop here */
void ew_overlay_touch(ew_system *s, const ew_ev *e);                         /* a touch while an overlay is open */
int ew_overlay_key(ew_system *s, int pkey, int code);                         /* a key event while an overlay is open (before the key route); 1 = taken */
void ew_overlay_side_key(ew_system *s, int code);                            /* the side key: opens the overlay, starts the app, or goes to the app that has it */
size_t ew_prov_overlay(ew_system *s, const char *method, const uint8_t *args, size_t n);
void ew_overlay_scene_elements(const ew_system *s, const uint8_t **p, size_t *len, unsigned *n);   /* what scene_compose.c appends: the overlay's elements (none when no overlay is open) */
void ew_fg_start_overlay(ew_system *s, const ew_app_def *def);                /* fgapp.c: start the overlay app in the running-app fields (the foreground app is parked) */
void ew_overlay_with_foreground(ew_system *s, int on);                       /* 1: put the foreground app's session back for a moment (the overlay's waits in scratch); 0: undo. Pairs; no-op without an overlay */
void ew_overlay_note_ask(ew_system *s);                                      /* perm.c: a permission question is raised; when the running app is the overlay, remember how to come back to it after the answer */
int ew_overlay_after_ask(ew_system *s, const char *id);                      /* fgapp.c: the question page asked to start `id`; when that is the overlay that raised the question, the app under it is started and the overlay opened again (1 = done) */
#else
#define ew_overlay_is_open(s) 0
#define ew_overlay_open(s, id, mode) (-1)
#define ew_overlay_close(s, why) ((void)0)
#define ew_overlay_turn_end(s) 0
#define ew_overlay_key(s, pkey, code) 0
#define ew_overlay_touch(s, e) ((void)0)
#define ew_overlay_with_foreground(s, on) ((void)0)
#define ew_overlay_note_ask(s) ((void)0)
#define ew_overlay_after_ask(s, id) 0
#define ew_overlay_scene_elements(s, p, l, n) (*(p) = NULL, *(l) = 0, *(n) = 0)
#endif
#if EW_CAP_SYS_INSPECT
size_t ew_prov_inspect(ew_system *s, const char *method, const uint8_t *args, size_t n);
#endif
#if EW_CAP_SYS_CAPTURE
size_t ew_prov_capture(ew_system *s, const char *method, const uint8_t *args, size_t n);
#endif
/* ---- blobs and the microphone. Where nothing makes blobs the calls below are no-ops, so the files that are always compiled need no #if of their own. */
#if EW_HAS_BLOB
ew_blob *ew_blob_new(ew_system *s, uint32_t cap, const char *type, const char **why);    /* reserve `cap` bytes for a new blob of the running app (FILLING); NULL and *why = "busy: ..." or "no_memory" */
void ew_blob_seal(ew_system *s, ew_blob *b, uint32_t len);                              /* it holds `len` bytes now (the rest of the reservation is given back) and is READY */
size_t ew_blob_put_handle(ncbor_w *w, const ew_blob *b);                               /* the handle map { "$blob" = id, size, type } */
ew_blob *ew_blob_get(ew_system *s, uint32_t id);                                        /* NULL = no such blob */
const char *ew_blob_check_take(ew_system *s, uint32_t id, const char *type, uint32_t unit, const uint8_t **data, uint32_t *len);   /* NULL = the running app holds a READY blob of that type, no upload names it, and it has at least one whole `unit`-byte sample; else the error text. *data and *len are its bytes */
void ew_blob_take(ew_system *s, uint32_t id);                                           /* the blob's bytes now belong to the caller (it got the pointer from ew_blob_check_take and frees it with ew_free): the entry goes, the bytes stay */
void ew_blob_release(ew_system *s, uint32_t id);
int ew_blob_arg(const uint8_t *args, size_t n, uint32_t *id);                           /* the handle in the argument `blob` of a method: 0 = read, -1 = there is none or it is not a handle */
size_t ew_blob_discard(ew_system *s, const uint8_t *args, size_t n);                    /* the method `discard { blob }` of every kind that hands out blobs: the running app lets that blob go; the result map */
void ew_blob_session_end(ew_system *s);                                                 /* the running app stops: its blobs are dropped (and its recording) */
void ew_blob_free_all(ew_system *s);
void ew_blob_stats(const ew_system *s, unsigned *count, uint32_t *bytes);
int ew_bup_scan(const uint8_t *args, size_t n, uint32_t *ids, unsigned cap, unsigned *count);   /* the blob handles inside call arguments: 0 = read, -1 = not CBOR, -2 = more than cap */
const char *ew_bup_check(ew_system *s, const uint32_t *ids, unsigned n);                /* NULL = the running app owns them all, they are READY, and no other upload is going; else the error text */
void ew_bup_begin(ew_system *s, uint32_t main_token, const uint32_t *ids, unsigned n);  /* start sending them; the held call goes out when the last one is committed */
int ew_bup_next(ew_system *s, node_remote_req *out);                                    /* the net task asks (ew_lock held): the next hub.blob request, 1 = filled */
int ew_bup_reply(ew_system *s, ew_rcall *step, int ok, const char *error);              /* a step was answered (ew_lock held; the slot is freed here); 1 = the held call failed and its app has to be told (post the event after unlocking) */
void ew_bup_cancel(ew_system *s);                                                       /* ew_lock held: the call was dropped, the Hub went away */
#else
#define ew_blob_session_end(s) ((void)0)
#define ew_blob_free_all(s) ((void)0)
#define ew_blob_stats(s, c, b) (*(c) = 0u, *(b) = 0u)
#define ew_bup_scan(args, n, ids, cap, count) ((void)(ids), *(count) = 0u, 0)
#define ew_bup_check(s, ids, n) ((void)(ids), (const char *)0)
#define ew_bup_begin(s, tok, ids, n) ((void)(ids))
#define ew_bup_next(s, out) 0
#define ew_bup_reply(s, step, ok, err) 0
#define ew_bup_cancel(s) ((void)0)
#endif
#if EW_CAP_SENSE_MOTION
size_t ew_prov_motion(ew_system *s, const char *method, const uint8_t *args, size_t n);
#endif
#if EW_CAP_AUDIO_MIC
size_t ew_prov_mic(ew_system *s, const char *method, const uint8_t *args, size_t n);
void ew_mic_step(ew_system *s);                                                         /* ui task, every turn of the loop: take the samples that came, tell the app */
int ew_mic_wait_ms(const ew_system *s);                                                 /* how long the ui task may sleep while a recording goes on (-1 = nothing to wait for) */
void ew_mic_drop(ew_system *s);                                                         /* stop the recording of the running app and let its blob go */
#else
#define ew_mic_step(s) ((void)0)
#define ew_mic_wait_ms(s) (-1)
#define ew_mic_drop(s) ((void)0)
#endif
#if EW_CAP_AUDIO_SPEAKER
size_t ew_prov_speaker(ew_system *s, const char *method, const uint8_t *args, size_t n);
void ew_speaker_step(ew_system *s);                                                     /* ui task, every turn of the loop: a playback that ended is told to the app and its bytes go */
int ew_speaker_wait_ms(const ew_system *s);                                             /* how long the ui task may sleep while a playback goes on (-1 = nothing to wait for) */
void ew_speaker_drop(ew_system *s);                                                     /* stop the playback of the running app and let its bytes go */
#else
#define ew_speaker_step(s) ((void)0)
#define ew_speaker_wait_ms(s) (-1)
#define ew_speaker_drop(s) ((void)0)
#endif
#if EW_CAP_CAMERA_STILL
size_t ew_prov_camera(ew_system *s, const char *method, const uint8_t *args, size_t n);
void ew_camera_step(ew_system *s);                                                      /* ui task, every turn of the loop: ask the driver how the shot goes, tell the app when it ended */
int ew_camera_wait_ms(const ew_system *s);                                              /* how long the ui task may sleep while a shot goes on (-1 = nothing to wait for) */
void ew_camera_drop(ew_system *s);                                                      /* stop the shot of the running app and let its picture go */
#else
#define ew_camera_step(s) ((void)0)
#define ew_camera_wait_ms(s) (-1)
#define ew_camera_drop(s) ((void)0)
#endif
/* scene_compose.c */
int ew_scene_element_count(const uint8_t *args, size_t n);                    /* the elements of the scene in a show's args map; -1 when it has none */
unsigned ew_scene_fg_max(const ew_system *s);                                 /* the elements the foreground (the app and the system's chrome) may use: the app-visible spec.max_elements; the node takes more when the board gives the overlay its own room */
/* fgapp.c: start an app with launch arguments (a CBOR map, may be NULL) */
void ew_fg_launch_with(ew_system *s, const char *id, const uint8_t *launch, size_t launch_len);
/* apphost.c: ew_present_last, with the reason when the node refuses the scene (err may be NULL); 1 = shown, 0 = the node refused, -1 = nothing to show */
int ew_present_last_ex(ew_system *s, const char *refresh, char *err, size_t err_cap);
/* ew_system.c: a picture that waits for the panel goes out if the panel has stopped (also called between the steps of a launch, which takes longer than a refresh) */
void ew_panel_step(ew_system *s);
/* recent.c */
void ew_recent_input(ew_system *s);              /* an input is about to reach the foreground app: the first one of a run keeps the picture (also when the app is about to be stopped without one) */
void ew_recent_show(ew_system *s, const ew_app_def *def);   /* a launch: the picture, before anything else is done (no app is in front) */
const char *ew_recent_place(ew_system *s, const char *id);  /* "" = none */
int ew_recent_set_place(ew_system *s, const char *place, size_t n);     /* of the foreground app; -1 = too long, or this device remembers nothing */
void ew_recent_drop(ew_system *s, const char *id);
void ew_recent_free(ew_system *s);

#if EW_CAP_SYS_DEBUG
/* debug_mark.c */
void ew_mark_init(ew_system *s);                                              /* ew_system_new: the state of this boot, so that the first picture has the mark already */
void ew_mark_step(ew_system *s);                                              /* ui task: Debug Mode was opened, closed or widened: change the mark on the screen now */
void ew_mark_free(ew_system *s);
/* usb_remote.c */
void ew_usb_step(ew_system *s);                                               /* ui task, the last thing of a step: the call that waits, on the picture and the state the inputs before it made */
int ew_usb_wait_ms(ew_system *s);
void ew_usb_free(ew_system *s);
int ew_usb_hides(const ew_system *s, const ew_app_def *owner);                /* 1 = a text setting of the app `owner` is not to be told now: the call came over the cable, or the page of another app would show it on a screen the computer can read */
int ew_usb_calling(const ew_system *s);                                       /* 1 = the call that runs came over the cable: it has the rights of a system app (the owner opened it on the device) */
int ew_usb_set_calling(ew_system *s, int calling);                            /* whose call runs from here on: 1 = the computer's, 0 = not; returns what it was. A call of the computer can give an app its turn (launch): the calls of that turn are the app's (ew_apphost_pump) */
#else
#define ew_mark_init(s) ((void)0)
#define ew_mark_step(s) ((void)0)
#define ew_mark_free(s) ((void)0)
#define ew_usb_step(s) ((void)0)
#define ew_usb_wait_ms(s) (-1)
#define ew_usb_free(s) ((void)0)
#define ew_usb_calling(s) 0
#define ew_usb_set_calling(s, calling) ((void)(calling), 0)
#define ew_usb_hides(s, owner) 0
#endif

#endif
