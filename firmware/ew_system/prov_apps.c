/* 本機專用能力：sys.apps（app 清單與前景切換）、sys.status（這台裝置自己的狀態）。 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

static void put_entry(ncbor_w *w, const char *id, const char *name, const char *mark, const char *tag, int current, const uint8_t *icon, size_t icon_len)
{
    ncbor_w_map(w, icon != NULL ? 6 : 5);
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

size_t ew_prov_apps(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    char err[64];

    if (strcmp(method, "list") == 0) {
        ncbor_w w;
        unsigned i, count = 0;
        const int has_stash = s->stash_len > 0;
        for (i = 0; i < ew_sysapps_count; ++i) {
            if (!ew_sysapps[i].hidden) {
                ++count;
            }
        }
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, 1);
        ncbor_w_text(&w, "apps");
        ncbor_w_array(&w, count + (has_stash ? 1u : 0u));
        for (i = 0; i < ew_sysapps_count; ++i) {
            const ew_app_def *d = &ew_sysapps[i];
            if (d->hidden) {
                continue;
            }
            put_entry(&w, d->id, d->name, d->mark, "", s->fg_kind == EW_FG_APP && s->fg_def == d, d->icon, d->icon_len);
        }
        if (has_stash) {                    /* Hub 上的 app 借這塊螢幕送來的最後一張畫面 */
            put_entry(&w, "~remote", "遠端畫面", "遠", "遠端", s->fg_kind == EW_FG_REMOTE, NULL, 0);
        }
        return finish(s, &w);
    }
    if (strcmp(method, "launch") == 0) {
        ncbor_r r;
        uint64_t pairs, i;
        const char *id = NULL;
        size_t idl = 0;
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
            if (ew_fg_find(tmp) == NULL) {
                snprintf(err, sizeof(err), "找不到這個 app：%.30s", tmp);
                return ew_result_error(s, err);
            }
        } else if (s->stash_len == 0) {
            return ew_result_error(s, "沒有遠端畫面");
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
    snprintf(err, sizeof(err), "not_supported: sys.apps.%.32s", method);
    return ew_result_error(s, err);
}

size_t ew_prov_status(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    ew_status st;
    ncbor_w w;
    char err[64];
    uint32_t up_s;

    (void)args;
    (void)n;
    if (strcmp(method, "get") != 0) {
        snprintf(err, sizeof(err), "not_supported: sys.status.%.32s", method);
        return ew_result_error(s, err);
    }
    memset(&st, 0, sizeof(st));
    st.battery = -1;
    st.heap_free_kb = -1;
    if (s->p.status != NULL) {
        s->p.status(s->p.ctx, &st);
    }
    ew_chrome_note_battery(s, st.battery);                  /* 狀態列與 sys.status 讀同一個來源、同一個值 */
    up_s = (s->p.now_ms(s->p.ctx) - s->boot_ms) / 1000u;
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, 7);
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
    return finish(s, &w);
}
