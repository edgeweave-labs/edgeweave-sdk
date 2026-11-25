/* 本機專用能力：sys.apps（app 清單與前景切換）、sys.status（這台裝置自己的狀態）。 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

/* def＝目錄裡的這個 app（~remote 沒有）：version、store、prev 一定有（設定頁的位置標籤、「換回上一版」要不要停用都讀它，和 sys.install.list 同一份事實）。
 * u（有給＝呼叫端要用量，sys.apps.list 的 usage 參數）：bytes、data_bytes 量好了才有、prev_bytes 有上一版才有、lua_peak_kb 開機以來跑過才有（量測在 resources.c，這裡只讀快取）。 */
static void put_entry(ncbor_w *w, const char *id, const char *name, const char *mark, const char *tag, int current, const uint8_t *icon, size_t icon_len,
                      const ew_app_def *def, const ew_res_usage *u, const ew_plog_share *pw)
{
    const unsigned extra = (def == NULL ? 0u : 3u) + (u == NULL ? 0u : (u->sized ? 2u : 0u) + (u->sized && u->has_prev ? 1u : 0u) + (u->peak_kb > 0 ? 1u : 0u)) + (pw != NULL ? 2u : 0u);

    ncbor_w_map(w, (icon != NULL ? 6u : 5u) + extra);
    if (def != NULL) {
        ncbor_w_text(w, "store");
        ncbor_w_text(w, def->src == EW_SRC_BUILTIN ? "builtin" : (def->src == EW_SRC_SD ? "sd" : "internal"));
        ncbor_w_text(w, "version");
        ncbor_w_text(w, def->version);
        ncbor_w_text(w, "prev");
        ncbor_w_bool(w, def->has_prev);
    }
    if (pw != NULL) {                      /* 24 小時耗電占比（整數百分比，和「系統」那一份加起來 100）；est＝一半以上是插電時估的 */
        ncbor_w_text(w, "power_pct");
        ncbor_w_int(w, pw->pct);
        ncbor_w_text(w, "power_est");
        ncbor_w_bool(w, pw->est);
    }
    if (u != NULL) {
        if (u->sized) {
            ncbor_w_text(w, "bytes");
            ncbor_w_uint(w, u->bytes);
            ncbor_w_text(w, "data_bytes");
            ncbor_w_uint(w, u->data_bytes);
            if (u->has_prev) {
                ncbor_w_text(w, "prev_bytes");
                ncbor_w_uint(w, u->prev_bytes);
            }
        }
        if (u->peak_kb > 0) {
            ncbor_w_text(w, "lua_peak_kb");
            ncbor_w_uint(w, u->peak_kb);
        }
    }
    ncbor_w_text(w, "id");
    ncbor_w_text(w, id);
    ncbor_w_text(w, "name");
    ncbor_w_text(w, name);
    ncbor_w_text(w, "mark");
    ncbor_w_text(w, mark);
    ncbor_w_text(w, "tag");
    ncbor_w_text(w, tag);
    ncbor_w_text(w, "current");
    ncbor_w_bool(w, current);
    if (icon != NULL) {                    /* app.toml 的 icon（48×48、1 bit、288 位元組）；沒有就省略，畫的人畫預設圖示 */
        ncbor_w_text(w, "icon");
        ncbor_w_bytes(w, icon, icon_len);
    }
}

static size_t finish(ew_system *s, const ncbor_w *w)
{
    return w->overflow ? ew_result_error(s, "too_large: result does not fit") : w->len;
}

/* sys.apps 的 changed 資料點：一個安裝、更新、退回或移除做完（成功或失敗）就告訴前景 app（有訂閱才送）：設定頁用它把清單換成做完之後的樣子，不用輪詢。
 * 不管這個動作是 Hub 推來的還是設定頁在本機要的，都從 ew_install_step 這一處發。 */
void ew_apps_notify_changed(ew_system *s, const char *op, const char *id, int ok)
{
    const ew_cap *cap = ew_apphost_find_cap(s, "apps");
    uint8_t buf[96];
    ncbor_w w;

    if (cap == NULL || s->fg_kind != EW_FG_APP || s->standby || !ew_apphost_subscribed_data(s, "sys.apps", "changed")) {
        return;
    }
    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_map(&w, 3);
    ncbor_w_text(&w, "op");
    ncbor_w_text(&w, op);
    ncbor_w_text(&w, "id");
    ncbor_w_text(&w, id);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, ok);
    if (w.overflow) {
        return;
    }
    ew_apphost_deliver_data(s, cap, "changed", buf, w.len);
    ew_fg_after_turn(s);
}

size_t ew_prov_apps(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    char err[64];

    if (strcmp(method, "list") == 0) {
        ncbor_w w;
        unsigned i, count = 0;
        const int has_stash = s->stash_len > 0;
        int usage = 0;
        if (n > 0) {                        /* 選用的參數 usage（bool）：要不要每個 app 的用量；沒給或不認得的欄位照舊 */
            ncbor_r r;
            uint64_t pairs, k;
            ncbor_r_init(&r, args, n);
            if (ncbor_r_map(&r, &pairs) == 0) {
                for (k = 0; k < pairs; ++k) {
                    const char *key;
                    size_t kl;
                    if (ew_r_str(&r, &key, &kl) != 0) {
                        break;
                    }
                    if (kl == 5 && memcmp(key, "usage", 5) == 0) {
                        if (ncbor_r_bool(&r, &usage) != 0) {
                            return ew_result_error(s, "bad_args: usage must be a boolean");
                        }
                    } else if (ncbor_r_skip(&r) != 0) {
                        break;
                    }
                }
            }
        }
        if (usage) {
            ew_res_want(s);                 /* 快取過期就在背景重量；這一次回現有的 */
        }
        for (i = 0; i < ew_app_count(s); ++i) {
            if (!ew_app_at(s, i)->hidden) {
                ++count;
            }
        }
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, usage ? 2 : 1);
        ncbor_w_text(&w, "apps");
        ncbor_w_array(&w, count + (has_stash ? 1u : 0u));
        for (i = 0; i < ew_app_count(s); ++i) {
            const ew_app_def *d = ew_app_at(s, i);
            if (d->hidden) {
                continue;
            }
            if (usage) {
                ew_res_usage u;
                ew_res_usage_get(s, d, &u);
                put_entry(&w, d->id, d->name, d->mark, d->src == EW_SRC_SD ? "SD" : "", s->fg_kind == EW_FG_APP && s->fg_def == d, d->icon, d->icon_len, d, &u, ew_res_power_share(s, i));
            } else {
                put_entry(&w, d->id, d->name, d->mark, d->src == EW_SRC_SD ? "SD" : "", s->fg_kind == EW_FG_APP && s->fg_def == d, d->icon, d->icon_len, d, NULL, NULL);
            }
        }
        if (has_stash) {                    /* Hub 上的 app 借這塊螢幕送來的最後一張畫面 */
            put_entry(&w, "~remote", "遠端畫面", "遠", "遠端", s->fg_kind == EW_FG_REMOTE, NULL, 0, NULL, NULL, NULL);
        }
        if (usage) {                        /* 用量是不是都量好了（false＝過一下再問） */
            ncbor_w_text(&w, "ready");
            ncbor_w_bool(&w, ew_res_ready(s));
        }
        return finish(s, &w);
    }
    if (strcmp(method, "launch") == 0) {
        ncbor_r r;
        uint64_t pairs, i;
        const char *id = NULL, *panel = NULL;
        size_t idl = 0, panell = 0;
        ncbor_r_init(&r, args, n);
        if (ncbor_r_map(&r, &pairs) != 0) {
            return ew_result_error(s, "bad_args: need a map");
        }
        for (i = 0; i < pairs; ++i) {
            const char *k;
            size_t kl;
            if (ew_r_str(&r, &k, &kl) != 0) {
                return ew_result_error(s, "bad_args");
            }
            if (kl == 2 && memcmp(k, "id", 2) == 0) {
                if (ew_r_str(&r, &id, &idl) != 0) {
                    return ew_result_error(s, "bad_args: id");
                }
            } else if (kl == 5 && memcmp(k, "panel", 5) == 0) {
                if (ew_r_str(&r, &panel, &panell) != 0) {
                    return ew_result_error(s, "bad_args: panel");
                }
            } else if (ncbor_r_skip(&r) != 0) {
                return ew_result_error(s, "bad_args");
            }
        }
        if (id == NULL || idl == 0 || idl >= sizeof(s->pending_launch)) {
            return ew_result_error(s, "bad_args: id");
        }
        if (!(idl == 7 && memcmp(id, "~remote", 7) == 0)) {
            char tmp[40];
            snprintf(tmp, sizeof(tmp), "%.*s", (int)idl, id);
            if (ew_app_find(s, tmp) == NULL) {
                snprintf(err, sizeof(err), "找不到這個 app：%.30s", tmp);
                return ew_result_error(s, err);
            }
        } else if (s->stash_len == 0) {
            return ew_result_error(s, "沒有遠端畫面");
        }
        if (panel != NULL) {                /* 首頁要停在哪一片（只對首頁有意義；開過一次就回到首頁那一片） */
            const char *home = s->p.home_id != NULL ? s->p.home_id : "home";
            if (strlen(home) == idl && memcmp(home, id, idl) == 0) {
                if (panell == 4 && memcmp(panel, "home", 4) == 0) {
                    s->home_panel = 0;
                } else if (panell == 6 && memcmp(panel, "notify", 6) == 0) {
                    s->home_panel = 1;
                } else if (panell == 4 && memcmp(panel, "apps", 4) == 0) {
                    s->home_panel = 2;
                } else {
                    return ew_result_error(s, "bad_args: panel");
                }
            }
        }
        snprintf(s->pending_launch, sizeof(s->pending_launch), "%.*s", (int)idl, id);   /* 這一輪處理完才換 */
        {
            ncbor_w w;
            ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
            ncbor_w_map(&w, 1);
            ncbor_w_text(&w, "ok");
            ncbor_w_bool(&w, 1);
            return finish(s, &w);
        }
    }
    if (strcmp(method, "stop") == 0) {
        const char *home = s->p.home_id != NULL ? s->p.home_id : "home";
        ncbor_w w;
        snprintf(s->pending_launch, sizeof(s->pending_launch), "%s", home);
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, 1);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        return finish(s, &w);
    }
    return ew_result_not_supported(s, "sys.apps", method);
}

size_t ew_prov_status(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    ew_status st;
    ncbor_w w;
    uint32_t up_s;
    unsigned extra = 0;
    int reboots_24h = -1;

    (void)args;
    (void)n;
    const int is_get = strcmp(method, "get") == 0;
    if (!is_get && strcmp(method, "storage") != 0 && strcmp(method, "power") != 0) {
        return ew_result_not_supported(s, "sys.status", method);
    }
    memset(&st, 0, sizeof(st));
    st.battery = -1;
    st.charging = -1;
    st.heap_free_kb = -1;
    st.heap_min_kb = -1;
    st.psram_free_kb = -1;
    if (s->p.status != NULL) {
        s->p.status(s->p.ctx, &st);
    }
    ew_chrome_note_status(s, &st);                  /* 狀態列與 sys.status 讀同一個來源、同一個值 */
    if (!is_get) {
        return strcmp(method, "storage") == 0 ? ew_res_storage(s) : ew_res_power(s, st.battery);
    }
    {
        int known;
        const unsigned reboots = ew_settings_reboots_24h(s, &known);
        extra = (st.heap_min_kb >= 0 ? 1u : 0u) + (st.psram_free_kb >= 0 ? 1u : 0u) + (known ? 1u : 0u) + (st.charging >= 0 ? 1u : 0u);
        reboots_24h = known ? (int)reboots : -1;
    }
    up_s = (s->p.now_ms(s->p.ctx) - s->boot_ms) / 1000u;
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, 7u + extra);
    ncbor_w_text(&w, "name");
    ncbor_w_text(&w, s->node->cfg.name != NULL ? s->node->cfg.name : "");
    ncbor_w_text(&w, "version");
    ncbor_w_text(&w, s->node->cfg.fw_version != NULL ? s->node->cfg.fw_version : "unknown");
    ncbor_w_text(&w, "battery");
    ncbor_w_int(&w, st.battery);
    ncbor_w_text(&w, "boots");
    ncbor_w_int(&w, (int64_t)st.boots);
    ncbor_w_text(&w, "reset");
    ncbor_w_text(&w, st.reset != NULL ? st.reset : "");
    ncbor_w_text(&w, "uptime_s");
    ncbor_w_int(&w, (int64_t)up_s);
    ncbor_w_text(&w, "heap_free_kb");
    ncbor_w_int(&w, st.heap_free_kb);
    if (st.heap_min_kb >= 0) {
        ncbor_w_text(&w, "heap_min_kb");
        ncbor_w_int(&w, st.heap_min_kb);
    }
    if (st.psram_free_kb >= 0) {
        ncbor_w_text(&w, "psram_free_kb");
        ncbor_w_int(&w, st.psram_free_kb);
    }
    if (reboots_24h >= 0) {
        ncbor_w_text(&w, "reboots_24h");
        ncbor_w_int(&w, reboots_24h);
    }
    if (st.charging >= 0) {
        ncbor_w_text(&w, "charging");
        ncbor_w_bool(&w, st.charging != 0);
    }
    return finish(s, &w);
}
