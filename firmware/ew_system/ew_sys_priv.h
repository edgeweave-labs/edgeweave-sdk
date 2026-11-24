/* ew_system 的內部結構（apphost.c、fgapp.c、prov_*.c 共用；不是對外介面）。 */
#ifndef EW_SYS_PRIV_H
#define EW_SYS_PRIV_H

#include <stdint.h>
#include <string.h>

#include "ew_pivot.h"
#include "ew_swipe.h"
#include "ew_system.h"
#include "node_cbor.h"

#define EW_MAX_LCAPS 20       /* 本機能力表 */
#define EW_MAX_HANDLES 24     /* 一個 app 最多綁幾個能力 */
#define EW_MAX_NEEDS 16
#define EW_MAX_SUBS 16
#define EW_MAX_PENDING 12     /* 一輪事件裡最多排幾個還沒處理的呼叫 */
#define EW_INBOX 48
#define EW_REMOTE_Q 24
#define EW_OUT_MAX 65536u     /* 本機呼叫的回覆（result map）上限 */
#define EW_MSG_MAX (EW_OUT_MAX + 1024u)
#define EW_ARG_MAX ((size_t)NODE_RPC_MAX)
#define EW_SAMPLE_MS 60000u   /* 前景 app 訂閱電量時，每隔多久取一次樣 */

enum { EW_PROV_NODE = 0, EW_PROV_RASTER, EW_PROV_APPS, EW_PROV_STATUS, EW_PROV_WIDGET, EW_PROV_NOTIFY, EW_PROV_SETTINGS, EW_PROV_SOFTKEYS, EW_PROV_REMOTE };

/* App 自訂軟鍵（softkeys.c）：中鍵（2）與右鍵（3）；窄帶高 36（最下面），標籤最多 8 個字 */
#define EW_SK_KEYS 2
#define EW_SK_STRIP_H 36
#define EW_SK_LABEL_CHARS 8
#define EW_SK_LABEL_MAX 40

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

enum { EW_EV_KEY = 1, EW_EV_TOUCH, EW_EV_DATA, EW_EV_HUB, EW_EV_STANDBY, EW_EV_TIMER };
typedef struct {
    uint8_t type;
    uint8_t code;                        /* 按鍵事件碼 */
    int8_t pkey;
    uint8_t kind;                        /* 觸控種類 */
    int16_t x, y;
    uint32_t t;
    uint8_t vlen;
    char cap[12];
    char name[12];
    uint8_t val[24];
} ew_ev;

typedef struct {
    uint8_t role;
    uint8_t code;
} ew_rkey;
typedef struct {
    uint8_t kind;
    int16_t x, y;
} ew_rtouch;

/* ---- 小工具快照（prov_widget.c）：每個 app 一格（有快照或宣告了 [widget]），順序就是首頁的順序 */
#define EW_MAX_WIDGETS 12
#define EW_WIDGET_MAX_BYTES 16384u        /* 一張快照（場景 CBOR）上限；超過整份拒絕 */
#define EW_WIDGET_MAX_ELEMS 40
#define EW_WIDGET_W_SMALL 214
#define EW_WIDGET_W_WIDE 440
#define EW_WIDGET_H_SMALL 120
#define EW_WIDGET_H_WIDE 100              /* wide 的預設高；可以自己給 h，最高 EW_WIDGET_H_WIDE_MAX */
#define EW_WIDGET_H_WIDE_MAX 160
#define EW_APP_ID_MAX 28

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
    int64_t at;
    char title[80];
    char detail[120];
} ew_notice;

/* 互動延遲的量測（輸入 → 畫完 → 刷新開始 → 刷新結束）：每次輸入造成一次面板刷新就寫一行 log，並累計次數 */
typedef struct {
    unsigned inputs;                     /* 互動輸入的次數（輕點、放開、按鍵點擊／長按、滑動） */
    unsigned painted;                    /* 其中造成面板刷新的次數 */
    unsigned partial, full;              /* 刷新是局部還是整頁 */
    unsigned full_in_use;                /* 整頁，但不是頁面自己需要的、也沒搭著大更新（forced_full／no_baseline／over_half／no_partial／piggyback 以外，也就是 why＝debt：小更新碰到債太高的格子）：使用中多出來的一次閃，越少越好 */
    unsigned long total_sum;             /* 輸入到刷新結束的毫秒總和 */
    unsigned total_max;
    unsigned last_summary;               /* 上一次寫摘要時的 inputs */
} ew_lat;

struct ew_system {
    ew_sysplat p;
    node *node;
    ew_keyroute kr;
    uint32_t boot_ms;

    ew_cap lcaps[EW_MAX_LCAPS];
    unsigned nlcaps;
    uint8_t *argbuf;                     /* 轉成 text 之後的 args */
    uint8_t *outbuf;                     /* 本機呼叫的回覆 */
    uint8_t *msgbuf;                     /* 給 app 的訊息 */
    uint8_t *lastshow;                   /* 前景 app 最後一次 show 的 args（設定頁「清除殘影」的整頁刷新用） */
    size_t lastshow_len;
    uint8_t *stash;                      /* 遠端 app 最後一張畫面（show 的 scene） */
    size_t stash_len;

    /* 投遞佇列（plat.lock 保護） */
    ew_ev inbox[EW_INBOX];
    unsigned in_head, in_tail;
    ew_rkey rkeys[EW_REMOTE_Q];
    unsigned rk_head, rk_tail;
    ew_rtouch rtouches[EW_REMOTE_Q];
    unsigned rt_head, rt_tail;
    volatile unsigned home_posted;       /* 左鍵點過幾次（投遞當下就加一，並中止正在跑的那一輪） */
    unsigned home_taken;                 /* 已經處理的次數 */
    unsigned home_skip;                  /* 一輪結束時就先回首頁了：佇列裡對應的那個 HOME 動作不用再做一次 */
    int swallow;                         /* 滑動解鎖時手指還沒放開：這一次接觸的其餘部分吃掉，到 up（滑動沒有 tap） */
    volatile int hub;
    volatile int wifi;                   /* 平台最後一次回報的 Wi-Fi 狀態（ew_system_wifi_changed）；和 hub 一起決定「狀態變了」 */
    volatile unsigned status_gen;        /* Wi-Fi 或 Hub 連線翻轉一次就加一（sys.status 的 changed 資料點也是這時候發） */
    unsigned pass_gen;                   /* 上一輪小工具快照更新（pass）開始時的 status_gen：不一樣＝狀態變過，快照過期了 */

    /* 前景 */
    int fg_kind;
    const ew_app_def *fg_def;
    rt *rt;
    ew_handle handles[EW_MAX_HANDLES];
    unsigned nhandles;
    uint8_t need_first[EW_MAX_NEEDS], need_count[EW_MAX_NEEDS];   /* 每個 need 綁到的 handle 範圍（init 訊息分組用） */
    ew_cap rcaps[EW_MAX_HANDLES];                                 /* 向 Hub 借來的能力（這個 app 綁著的期間有效） */
    ew_sub subs[EW_MAX_SUBS];
    unsigned nsubs;
    ew_pending pend[EW_MAX_PENDING];
    unsigned npend;
    char fail[160];                      /* 這一輪 app 出的錯（空＝沒有） */
    char notice[160];
    char pending_launch[40];
    char open_arg[40];                   /* sys.settings.open：設定 app 要直接停在哪個 App 的設定頁（init 時只用一次） */
    int sample_req;
    uint32_t last_sample;
    uint32_t launched_ms;

    /* 小工具與通知（widgets／notices 由 plat.lock 保護：Hub 上的 app 經 net task 也會發布） */
    ew_widget widgets[EW_MAX_WIDGETS];
    unsigned nwidgets;
    int widgets_ready;
    ew_notice notices[EW_MAX_NOTICES];
    unsigned nnotices;

    /* 待機：進待機之前的前景，離開時回到它 */
    int standby;                         /* 待機頁在畫面上（鎖定的唯一狀態；變更只經 fgapp.c 的 lock_set，ew_lock 保護） */
    int lock_req;                        /* 鎖定已經請求、待機頁還沒畫好（ew_lock 保護）；和 standby 一起答 ew_system_lock_state */
    uint32_t lock_since;                 /* 這一次鎖定開始的時間（請求的那一刻；ew_lock 保護） */
    int standby_prev_kind;
    char standby_prev[40];
    uint8_t swallow_key[EW_PKEY_COUNT];  /* 待機離開那一下按鍵：吃掉到這顆鍵的 click 為止（1＝按著、2＝放開了在等 click） */
    ew_swipe swipe;                      /* 待機頁的滑桿解鎖手勢（ew_swipe.c） */
    ew_pivot pivot;                      /* 前景 app 訂閱了 swipe 時，一次接觸的滑動判斷（ew_pivot.c） */
    int pivot_swallow;                   /* 這一次接觸已經判成滑動：吃掉到放開為止（接觸的其餘部分不送給 app） */
    char sk_label[EW_SK_KEYS][EW_SK_LABEL_MAX];   /* App 設的軟鍵標籤（softkeys.c）：0＝中鍵（2）、1＝右鍵（3）；換前景時清掉 */
    int home_panel;                      /* 下一次開首頁要停在哪一片：0＝首頁（預設）、1＝通知；開過一次就回到 0 */
    ew_lat lat;                          /* 互動延遲的量測（ew_system.c） */

    /* 首頁之前的小工具快照更新（widget pass） */
    int full_req;                        /* 設定頁「清除殘影」：這一輪處理完整頁刷新一次 */
    int pass_active;
    unsigned pass_i;
    uint32_t last_pass_ms;
    int pass_ever;
    int launch_pass;                     /* 這一次啟動是 pass（init 的 settings 帶 pass="1"） */
    char pass_notice[160];
    unsigned passes;
    /* 設定 */
    uint8_t sysset[EW_SYSSET_COUNT];     /* 系統設定的選項編號 */
    volatile int settings_event;         /* 前景 app 的設定被改了：這一輪處理完送 settings 訊息給它 */
    int boot_noted;                      /* 這次開機已經記進「最近 24 小時開機次數」 */
    uint32_t boot_try_at;                /* 下一次嘗試記的時間（時鐘還沒校準時隔一段再試） */

    /* 救援組合鍵 */
    uint32_t vold_t;                     /* 音量－按下的時間（0＝沒按著） */
    int vold_armed;
    int rescue_done;

    /* 觀察 */
    unsigned launches, failures, limit_hits, full_refreshes, rescues;
};

/* ew_cbor.c */
int ew_r_str(ncbor_r *r, const char **s, size_t *len);
int ew_cbor_text_fix(const uint8_t *in, size_t n, uint8_t *out, size_t cap, size_t *outlen);
int ew_cbor_map_find(const uint8_t *m, size_t n, const char *key, const uint8_t **v, size_t *vlen);
int ew_cbor_map_set_text(const uint8_t *m, size_t n, const char *key, const char *val, uint8_t *out, size_t cap, size_t *outlen);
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
/* softkeys.c：App 自訂軟鍵 */
size_t ew_prov_softkeys(ew_system *s, const char *method, const uint8_t *args, size_t n);
int ew_softkeys_active(const ew_system *s);
int ew_softkeys_usable_h(const ew_system *s);
unsigned ew_softkeys_mask(const ew_system *s);                        /* 被前景 app 自訂的實體鍵（有標籤而且訂閱了 press）：位元 1 << EW_PKEY_* */
int ew_softkeys_number(int pkey);                                     /* 軟鍵的編號：中鍵 2、右鍵 3 */
void ew_softkeys_clear(ew_system *s);
size_t ew_softkeys_compose(ew_system *s, const uint8_t *src, size_t n, uint8_t *dst, size_t cap);   /* 把窄帶附加在 show 的場景後面；0＝不用加或加不了 */
size_t ew_result_error(ew_system *s, const char *error);
/* 把一行文字點陣化後畫成一張簡單的整頁畫面（fgapp 的備援畫面用）；回 0＝成功 */
int ew_show_text(ew_system *s, const char *title, const char *line);

/* prov_widget.c／prov_notify.c */
size_t ew_prov_widget(ew_system *s, const char *method, const uint8_t *args, size_t n);
size_t ew_prov_notify(ew_system *s, const char *method, const uint8_t *args, size_t n);
void ew_widgets_init(ew_system *s);       /* ew_system_start：宣告了 [widget] 的 app 先佔一格，再從 kv 讀回上次的快照與順序 */
void ew_widgets_free(ew_system *s);
int ew_caller_is_system(const ew_system *s);
int ew_widget_shown(ew_system *s, const char *app);            /* 設定頁的「放在首頁」：1＝放著、0＝拿掉、-1＝沒有這一格 */
int ew_widget_set_shown(ew_system *s, const char *app, int shown);   /* 同 ui.widget.place 的 shown；0＝成功 */
/* prov_settings.c（設定：系統設定、App 設定、開機次數記錄） */
void ew_settings_load(ew_system *s);                      /* 開機：讀系統設定、套用（按鍵對照、殘影清除） */
/* app 的有效設定（預設值疊上使用者改過且仍然合法的值）：寫成 CBOR map 到 out；回長度，放不下回 0。init 訊息與 settings 事件用。 */
size_t ew_settings_effective(ew_system *s, const ew_app_def *def, uint8_t *out, size_t cap);
void ew_settings_deliver(ew_system *s);                   /* 把前景 app 的 settings 事件送出去（ew_fg_after_turn 呼叫） */
void ew_settings_note_boot(ew_system *s, uint32_t now);   /* 時鐘校準後記一筆這次開機（ew_system_step 呼叫，成功後不再做事） */
int ew_settings_boot_wait_ms(const ew_system *s, uint32_t now);
int ew_setting_check_cbor(const ew_setting_decl *d, const uint8_t *val, size_t n);   /* 測試用：一個 CBOR 值合不合宣告 */

/* apphost.c */
void ew_apphost_build_caps(ew_system *s);
int ew_apphost_bind(ew_system *s, const ew_app_def *def, char *why, size_t why_cap);
size_t ew_apphost_init_msg(ew_system *s, const ew_app_def *def, const char *notice);
int ew_apphost_send(void *ctx, const uint8_t *cbor, size_t n);        /* rt_platform.send：app → 系統 */
void ew_apphost_reset_app(ew_system *s);                              /* 清掉綁定、訂閱、待處理的呼叫 */
int ew_apphost_pump(ew_system *s);                                    /* 處理排著的呼叫，回覆一一送回 app */
void ew_apphost_deliver_data(ew_system *s, const ew_cap *cap, const char *name, const uint8_t *cbor, size_t len);
void ew_apphost_hub_changed(ew_system *s, int connected);
void ew_apphost_announce_offline(ew_system *s);
const ew_cap *ew_apphost_find_cap(const ew_system *s, const char *id);
const ew_cap *ew_apphost_role_cap(const ew_system *s, int role);
int ew_apphost_subscribed(const ew_system *s, const char *kind);
int ew_apphost_subscribed_data(const ew_system *s, const char *kind, const char *name);   /* 前景 app 訂閱了這個能力種類的這個數據點 */

/* fgapp.c */
const ew_app_def *ew_fg_find(const char *id);
void ew_fg_launch(ew_system *s, const char *id, const char *notice);
void ew_fg_go_home(ew_system *s, const char *notice);
void ew_fg_stop(ew_system *s);
void ew_fg_after_turn(ew_system *s);        /* 一輪事件處理完：錯誤、quit、待處理的 launch */
void ew_fg_open_remote(ew_system *s);
void ew_full_refresh(ew_system *s);         /* 前景 app 目前那一頁整頁刷新一次（FULL）；前景不是 app 或還沒畫過就什麼都不做 */
void ew_fg_standby(ew_system *s, int on);   /* 進待機頁／回到進待機之前的前景 */
void ew_lock_request(ew_system *s);         /* 記下「已經請求鎖定」與開始時間（ew_system_standby 與開機鎖定共用；已經鎖著或請求過就不動） */
void ew_fg_standby_refresh(ew_system *s);   /* 待機中：重開待機頁（時鐘重畫） */
int ew_fg_in_pass(const ew_system *s);

#endif
