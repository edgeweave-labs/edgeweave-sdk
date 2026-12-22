/* sys.app（這個 app 的生命週期、保持清醒、自己的資訊）、sys.clock 的 minute 資料點（整分鐘）、haptic.pulse（震動）。
 *
 * 生命週期：裝置同一時間只有一個前景 app，換前景就把舊的停掉。所以 foreground 是「到前景了」（啟動完成之後發），background 是「馬上要停你」
 * （回首頁、換 app、進待機之前發，給 app 一輪存狀態；那一輪裡發出的呼叫不執行）。有可以留在背景的 app 之後，background 之後不停它，寫法不變。
 *
 * 整分鐘：app 沒有 os.time，也不該用 weave.every(60) 輪詢（不對齊整分鐘、每個 app 各一個計時器）。系統自己對齊整分鐘：
 * 前景 app 訂閱了 sys.clock 的 minute 就發給它；前景有外框（狀態列的時間）也在這時重畫。系統的 ui task 睡到下一個整分鐘才醒（ew_system_wait_ms）。 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

/* ---- sys.app */

size_t ew_prov_app(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    ncbor_w w;

    if (strcmp(method, "get") == 0) {
        const ew_app_def *d = s->fg_def;
        rt_stats st;
        unsigned fields = 7u + (d != NULL && d->refresh_min_s > 0 ? 1u : 0u) + (d != NULL && d->refresh_max_s > 0 ? 1u : 0u) + (d != NULL && s->rt != NULL ? 3u : 0u) + (s->launch_len > 0 ? 1u : 0u) + (s->fg_from[0] != '\0' ? 1u : 0u);

        memset(&st, 0, sizeof(st));
        if (s->rt != NULL) {
            rt_stats_get(s->rt, &st);
        }

        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, fields + 1u);
        ncbor_w_text(&w, "id");
        ncbor_w_text(&w, d != NULL ? d->id : "");
        ncbor_w_text(&w, "name");
        ncbor_w_text(&w, d != NULL ? d->name : "");
        ncbor_w_text(&w, "system");
        ncbor_w_bool(&w, d != NULL && d->system);
        ncbor_w_text(&w, "chrome");
        ncbor_w_text(&w, ew_chrome_mode_name(d != NULL ? d->chrome : EW_CHROME_FULL));
        ncbor_w_text(&w, "version");                         /* app.toml 的 version（沒寫＝""） */
        ncbor_w_text(&w, d != NULL ? d->version : "");
        ncbor_w_text(&w, "rev");                             /* 安裝來源的版本識別（內建與手動複製的是 ""） */
        ncbor_w_text(&w, d != NULL ? d->rev : "");
        ncbor_w_text(&w, "store");                           /* 這個 app 裝在哪裡：builtin（韌體映像）、sd、internal */
        ncbor_w_text(&w, d == NULL || d->src == EW_SRC_BUILTIN ? "builtin" : (d->src == EW_SRC_SD ? "sd" : "internal"));
        if (d != NULL && d->refresh_min_s > 0) {
            ncbor_w_text(&w, "refresh_min_seconds");
            ncbor_w_uint(&w, d->refresh_min_s);
        }
        if (d != NULL && d->refresh_max_s > 0) {
            ncbor_w_text(&w, "refresh_max_seconds");
            ncbor_w_uint(&w, d->refresh_max_s);
        }
        if (d != NULL && s->rt != NULL) {                    /* this app's own Lua memory (the foreground app is the one that asks) */
            ncbor_w_text(&w, "lua_kb");
            ncbor_w_uint(&w, (st.mem_used + 1023u) / 1024u);
            ncbor_w_text(&w, "lua_peak_kb");
            ncbor_w_uint(&w, (st.mem_peak + 1023u) / 1024u);
            ncbor_w_text(&w, "lua_limit_kb");
            ncbor_w_uint(&w, ew_fg_heap_limit(s, d) / 1024u);
        }
        if (s->launch_len > 0) {                             /* the arguments the system started this run with (a map, for example mode) */
            ncbor_w_text(&w, "launch");
            ncbor_w_raw(&w, s->launch, s->launch_len);
        }
        if (s->fg_from[0] != '\0') {                         /* the app that was in front when this one was started (see fgapp.c launch_ex) */
            ncbor_w_text(&w, "from");
            ncbor_w_text(&w, s->fg_from);
        }
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        return w.overflow ? ew_result_error(s, "too_large") : w.len;
    }
    if (strcmp(method, "page") == 0) {
        ncbor_r r;
        uint64_t pairs, i;
        const char *name = "";
        size_t nl = 0;

        ncbor_r_init(&r, args, n);
        if (n == 0 || ncbor_r_map(&r, &pairs) != 0) {
            return ew_result_error(s, "bad_args: need { name = <text> }");
        }
        for (i = 0; i < pairs; ++i) {
            const char *k;
            size_t kl;
            if (ew_r_str(&r, &k, &kl) != 0) {
                return ew_result_error(s, "bad_args");
            }
            if (kl == 4 && memcmp(k, "name", 4) == 0) {
                if (ew_r_str(&r, &name, &nl) != 0) {
                    return ew_result_error(s, "bad_args: name must be text");
                }
            } else if (ncbor_r_skip(&r) != 0) {
                return ew_result_error(s, "bad_args");
            }
        }
        if (nl >= sizeof(s->page)) {
            return ew_result_error(s, "bad_args: a page name is at most 31 bytes");
        }
        memcpy(s->page, name, nl);
        s->page[nl] = '\0';
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, 1);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        return w.len;
    }
    if (strcmp(method, "place") == 0) {                      /* where the app is, in its own words: given back at its next start (recent.c) */
        const uint8_t *v;
        size_t vn, tl;
        const char *t;
        ncbor_r r;

        if (n == 0 || ew_cbor_map_find(args, n, "at", &v, &vn) != 0) {
            return ew_result_error(s, "bad_args: need { at = <text> }");
        }
        ncbor_r_init(&r, v, vn);
        if (ew_r_str(&r, &t, &tl) != 0 || tl >= EW_PLACE_MAX) {
            return ew_result_error(s, "bad_args: at must be text of at most 31 bytes");
        }
        if (ew_recent_set_place(s, t, tl) != 0) {
            return ew_result_error(s, "not_supported: this device does not remember a place");
        }
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, 1);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        return w.len;
    }
    if (strcmp(method, "keep_awake") == 0) {
        ncbor_r r;
        uint64_t pairs, i;
        int64_t sec = -1;

        ncbor_r_init(&r, args, n);
        if (n == 0 || ncbor_r_map(&r, &pairs) != 0) {
            return ew_result_error(s, "bad_args: need seconds");
        }
        for (i = 0; i < pairs; ++i) {
            const char *k;
            size_t kl;
            if (ew_r_str(&r, &k, &kl) != 0) {
                return ew_result_error(s, "bad_args");
            }
            if (kl == 7 && memcmp(k, "seconds", 7) == 0) {
                if (ncbor_r_int(&r, &sec) != 0) {
                    return ew_result_error(s, "bad_args: seconds must be an integer");
                }
            } else if (ncbor_r_skip(&r) != 0) {
                return ew_result_error(s, "bad_args");
            }
        }
        if (sec < 0) {
            return ew_result_error(s, "bad_args: seconds must be 0 or more");
        }
        if (sec > (int64_t)EW_KEEP_AWAKE_MAX_S) {
            sec = (int64_t)EW_KEEP_AWAKE_MAX_S;
        }
        ew_lock(s);
        s->keep_on = sec > 0;
        s->keep_until_ms = s->p.now_ms(s->p.ctx) + (uint32_t)sec * 1000u;
        ew_unlock(s);
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, 2);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        ncbor_w_text(&w, "seconds");
        ncbor_w_int(&w, sec);
        return w.len;
    }
    return ew_result_not_supported(s, "sys.app", method);
}

int ew_system_keep_awake(ew_system *s)
{
    int on;

    ew_lock(s);
    on = s->keep_on && (int32_t)(s->keep_until_ms - s->p.now_ms(s->p.ctx)) > 0;
    ew_unlock(s);
    return on;
}

/* ---- 生命週期事件 */

static const ew_cap *find_kind(const ew_system *s, const char *kind)
{
    unsigned i;
    for (i = 0; i < s->nlcaps; ++i) {
        if (strcmp(s->lcaps[i].kind, kind) == 0) {
            return &s->lcaps[i];
        }
    }
    return NULL;
}

static void deliver_life(ew_system *s, const char *name, const char *reason)
{
    const ew_cap *cap = find_kind(s, "sys.app");
    uint8_t buf[48];
    ncbor_w w;

    if (cap == NULL || s->rt == NULL || !ew_apphost_subscribed_data(s, "sys.app", name)) {
        return;
    }
    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "reason");
    ncbor_w_text(&w, reason);
    ew_apphost_deliver_data(s, cap, name, buf, w.len);
}

void ew_app_foreground(ew_system *s)
{
    if (s->fg_kind != EW_FG_APP || s->pass_run) {
        return;
    }
    deliver_life(s, "foreground", s->fg_reason != NULL ? s->fg_reason : "launch");
    ew_fg_after_turn(s);
}

/* The HOME key with the home app already in front, and it is one that keeps its place: it goes to its first page itself (no new start). 0 = it is not such an app, nobody listens, or it shows
 * a line about an app that stopped (a new start takes that away). */
int ew_app_home_again(ew_system *s)
{
    if (!ew_fg_home_in_front(s) || s->rt == NULL || s->notice[0] != '\0' || ew_recent_place(s, s->fg_def->id)[0] == '\0' || !ew_apphost_subscribed_data(s, "sys.app", "foreground")) {
        return 0;
    }
    ew_recent_input(s);
    deliver_life(s, "foreground", "home");
    ew_fg_after_turn(s);
    return 1;
}

void ew_app_widgets_changed(ew_system *s)
{
    if (ew_fg_home_in_front(s)) {
        const int keep = s->banner[0] == '\0' && s->banner_on[0] != '\0';

        if (keep) {                                  /* 頂端那一行一次性的提示還在畫面上：這次重畫不是使用者要的，不把它拿掉 */
            memcpy(s->banner, s->banner_on, sizeof(s->banner));
        }
        deliver_life(s, "foreground", "widgets");
        ew_fg_after_turn(s);
        if (keep) {                                  /* 首頁停在別片、沒有重畫：提示照樣在畫面上，不留給之後的某一次畫 */
            s->banner[0] = '\0';
        }
    }
}

/* 停掉之前：給 app 一輪存狀態。app 當掉、HOME 正在中止它、或沒訂閱就什麼都不做；這一輪裡發出的呼叫（畫面、網路…）不執行。 */
void ew_app_background(ew_system *s, const char *reason)
{
    if (s->fg_kind != EW_FG_APP || s->rt == NULL || s->fail[0] != '\0' || s->pass_run) {
        return;
    }
    if (!ew_apphost_subscribed_data(s, "sys.app", "background")) {
        return;
    }
    rt_clear_abort(s->rt);                           /* HOME 鍵投遞時的中止旗標：app 現在是閒著的，這一輪要讓它跑完 */
    deliver_life(s, "background", reason);
    ew_apphost_drop_pending(s);                      /* 這一輪排出來的呼叫不執行（store_set 在 send 時就收了） */
    s->fail[0] = '\0';
    s->pending_launch[0] = '\0';
}

/* ---- 整分鐘 */

static int clock_minute(ew_system *s, node_clock *c, int64_t *minute)
{
    if (s->node->plat.clock_now == NULL || s->node->plat.clock_now(s->node->plat.ctx, c) != 0 || c->source == NULL || strcmp(c->source, "none") == 0) {
        return -1;
    }
    *minute = (c->epoch + (int64_t)c->tz_offset_min * 60) / 60;
    return 0;
}

static int wants_minute(const ew_system *s)
{
    if (s->fg_kind != EW_FG_APP || s->pass_run) {
        return 0;
    }
    if (s->standby) {
        return s->lock_ui;                           /* the lock screen: the system draws its clock (lockscreen.c), no app is told */
    }
    return s->chrome_mode != EW_CHROME_FULLSCREEN || ew_apphost_subscribed_data(s, "sys.clock", "minute");
}

/* 啟動：整分鐘從現在算起（啟動當下不算一個 minute 事件） */
void ew_app_minute_arm(ew_system *s)
{
    node_clock c;
    int64_t minute;

    s->last_minute = clock_minute(s, &c, &minute) == 0 ? minute : -1;
}

void ew_app_minute_tick(ew_system *s)
{
    node_clock c;
    int64_t minute;
    const ew_cap *cap;

    if (!wants_minute(s) || clock_minute(s, &c, &minute) != 0) {
        return;
    }
    if (minute == s->last_minute) {
        return;
    }
    s->last_minute = minute;
    if (s->standby) {
        ew_lock_tick(s);
        return;
    }
    if (ew_fg_home_in_front(s)) {
        ew_pass_ask(s);                              /* 首頁開著：每分鐘更新小工具一輪，在它後面跑 */
    }
    cap = find_kind(s, "sys.clock");
    if (cap != NULL && ew_apphost_subscribed_data(s, "sys.clock", "minute")) {
        uint8_t buf[200];
        ncbor_w w;
        const uint32_t gen = s->shown_gen;

        ncbor_w_init(&w, buf, sizeof(buf));
        ncbor_w_map(&w, 10);
        ncbor_w_text(&w, "epoch");
        ncbor_w_int(&w, c.epoch);
        ncbor_w_text(&w, "tz_offset_min");
        ncbor_w_int(&w, c.tz_offset_min);
        ncbor_w_text(&w, "y");
        ncbor_w_int(&w, c.y);
        ncbor_w_text(&w, "mo");
        ncbor_w_int(&w, c.mo);
        ncbor_w_text(&w, "d");
        ncbor_w_int(&w, c.d);
        ncbor_w_text(&w, "h");
        ncbor_w_int(&w, c.h);
        ncbor_w_text(&w, "mi");
        ncbor_w_int(&w, c.mi);
        ncbor_w_text(&w, "s");
        ncbor_w_int(&w, c.s);
        ncbor_w_text(&w, "wday");
        ncbor_w_int(&w, c.wday);
        ncbor_w_text(&w, "source");
        ncbor_w_text(&w, c.source);
        if (!w.overflow) {
            ew_apphost_deliver_data(s, cap, "minute", buf, w.len);
            ew_fg_after_turn(s);
        }
        if (gen != s->shown_gen) {
            return;                                  /* app 已經重畫了（外框跟著畫上去了） */
        }
    }
    ew_chrome_refresh(s, 1);                         /* 整分鐘：狀態列的時間、電量、未讀數重畫 */
}

/* 距離下一個整分鐘（毫秒）；沒有人需要整分鐘（前景是全螢幕又沒人訂閱、待機中、時鐘沒校準）回 -1 */
int ew_app_minute_wait_ms(ew_system *s)
{
    node_clock c;
    int64_t minute;

    if (!wants_minute(s) || clock_minute(s, &c, &minute) != 0) {
        return -1;
    }
    if (minute != s->last_minute) {
        return 0;
    }
    return (60 - c.s) * 1000 + 20;                   /* 過了整分鐘一點點再醒：時鐘的秒數已經進位 */
}

/* ---- haptic.pulse */

size_t ew_prov_haptic(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    ncbor_w w;

    if (strcmp(method, "play") == 0) {
        ncbor_r r;
        uint64_t pairs, i;
        int64_t ms = 35;

        ncbor_r_init(&r, args, n);
        if (n > 0 && ncbor_r_map(&r, &pairs) == 0) {
            for (i = 0; i < pairs; ++i) {
                const char *k;
                size_t kl;
                if (ew_r_str(&r, &k, &kl) != 0) {
                    return ew_result_error(s, "bad_args");
                }
                if (kl == 2 && memcmp(k, "ms", 2) == 0) {
                    if (ncbor_r_int(&r, &ms) != 0) {
                        if (ncbor_r_skip(&r) != 0) {
                            return ew_result_error(s, "bad_args: ms");
                        }
                        ms = 35;
                    }
                } else if (ncbor_r_skip(&r) != 0) {
                    return ew_result_error(s, "bad_args");
                }
            }
        }
        if (ms < 1) {
            return ew_result_error(s, "bad_args: ms must be at least 1");
        }
        if (ms > 200) {
            ms = 200;
        }
        if (s->p.haptic == NULL || s->p.haptic(s->p.ctx, (int)ms) != 0) {
            return ew_result_error(s, "failed: the motor did not run");
        }
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, 1);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        return w.len;
    }
    return ew_result_not_supported(s, "haptic.pulse", method);
}
