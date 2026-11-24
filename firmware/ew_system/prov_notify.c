/* sys.notify：通知中心（SPEC-METALIO §11-6）。清單、未讀數、「全部看過了」；app 可以發自己的通知（post）與清掉自己發的（clear），要有「發通知」權限（perm.c）；
 * kind 是 update 只有系統能發。每一則記下編號（post 回給 app）與發的人，所以 clear 只清自己的。decide（需要決定）而且系統設定「要我決定的」是「震動」時，馬達震一下。
 * 只存在記憶體裡（最多 EW_MAX_NOTICES 則，新的在前）；狀態列的鈴鐺與未讀數讀同一份。 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

static const char *const k_kind[] = {"decide", "remind", "info", "update"};

static int kind_of(const char *k, size_t n)
{
    unsigned i;
    for (i = 0; i < 4; ++i) {
        if (strlen(k_kind[i]) == n && memcmp(k_kind[i], k, n) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static uint32_t post_locked(ew_system *s, int kind, const char *app, const char *title, size_t tl, const char *detail, size_t dl)
{
    ew_notice *n;
    int64_t e = 0;

    if (s->nnotices >= EW_MAX_NOTICES) {
        s->nnotices = EW_MAX_NOTICES - 1u;                /* 擠掉最舊的 */
    }
    memmove(&s->notices[1], &s->notices[0], s->nnotices * sizeof(ew_notice));
    ++s->nnotices;
    n = &s->notices[0];
    memset(n, 0, sizeof(*n));
    n->kind = (uint8_t)kind;
    n->unread = 1;
    n->id = ++s->notice_seq;
    snprintf(n->app, sizeof(n->app), "%s", app);
    if (s->p.epoch != NULL && s->p.epoch(s->p.ctx, &e) == 0 && e > 0) {
        n->at = e;
    }
    snprintf(n->title, sizeof(n->title), "%.*s", (int)(tl < sizeof(n->title) - 1 ? tl : sizeof(n->title) - 1), title);
    snprintf(n->detail, sizeof(n->detail), "%.*s", (int)(dl < sizeof(n->detail) - 1 ? dl : sizeof(n->detail) - 1), detail);
    return n->id;
}

void ew_system_notify_post(ew_system *s, const char *kind, const char *title, const char *detail)
{
    const int k = kind_of(kind, strlen(kind));

    if (k < 0) {
        return;
    }
    ew_lock(s);
    (void)post_locked(s, k, "system", title, strlen(title), detail != NULL ? detail : "", detail != NULL ? strlen(detail) : 0u);
    ew_unlock(s);
}

static unsigned unread_locked(const ew_system *s)
{
    unsigned i, c = 0;
    for (i = 0; i < s->nnotices; ++i) {
        c += s->notices[i].unread ? 1u : 0u;
    }
    return c;
}

unsigned ew_notify_unread(ew_system *s)
{
    unsigned n;
    ew_lock(s);
    n = unread_locked(s);
    ew_unlock(s);
    return n;
}

void ew_notify_drop_app(ew_system *s, const char *app_id)
{
    unsigned i, o = 0;
    ew_lock(s);
    for (i = 0; i < s->nnotices; ++i) {
        if (strcmp(s->notices[i].app, app_id) != 0) {
            s->notices[o++] = s->notices[i];
        }
    }
    s->nnotices = o;
    ew_unlock(s);
}

static size_t ok_map(ew_system *s)
{
    ncbor_w w;
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    return w.len;
}

size_t ew_prov_notify(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    ncbor_w w;
    unsigned i;
    char err[64];

    if (strcmp(method, "count") == 0) {
        ew_lock(s);
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, 1);
        ncbor_w_text(&w, "unread");
        ncbor_w_int(&w, unread_locked(s));
        ew_unlock(s);
        return w.len;
    }
    if (strcmp(method, "list") == 0) {
        ew_lock(s);
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, 2);
        ncbor_w_text(&w, "items");
        ncbor_w_array(&w, s->nnotices);
        for (i = 0; i < s->nnotices; ++i) {
            const ew_notice *x = &s->notices[i];
            ncbor_w_map(&w, 7);
            ncbor_w_text(&w, "id");
            ncbor_w_int(&w, x->id);
            ncbor_w_text(&w, "app");
            ncbor_w_text(&w, x->app);
            ncbor_w_text(&w, "kind");
            ncbor_w_text(&w, k_kind[x->kind & 3u]);
            ncbor_w_text(&w, "title");
            ncbor_w_text(&w, x->title);
            ncbor_w_text(&w, "detail");
            ncbor_w_text(&w, x->detail);
            ncbor_w_text(&w, "at");
            ncbor_w_int(&w, x->at);
            ncbor_w_text(&w, "unread");
            ncbor_w_bool(&w, x->unread);
        }
        ncbor_w_text(&w, "unread");
        ncbor_w_int(&w, unread_locked(s));
        ew_unlock(s);
        return w.overflow ? ew_result_error(s, "too_large: result does not fit") : w.len;
    }
    if (strcmp(method, "mark_read") == 0) {
        ew_lock(s);
        for (i = 0; i < s->nnotices; ++i) {
            s->notices[i].unread = 0;
        }
        ew_unlock(s);
        s->chrome_dirty = 1;                              /* 狀態列的未讀數：這一輪處理完才重畫（app 自己重畫的話就不用了） */
        return ok_map(s);
    }
    if (strcmp(method, "post") == 0) {
        ncbor_r r;
        uint64_t pairs, j;
        const char *title = "", *detail = "", *kind = "info";
        size_t tl = 0, dl = 0, kl0 = 3;
        const char *gate;
        uint32_t id;
        int kk;

        ncbor_r_init(&r, args, n);
        if (ncbor_r_map(&r, &pairs) != 0) {
            return ew_result_error(s, "bad_args");
        }
        for (j = 0; j < pairs; ++j) {
            const char *k, *v;
            size_t kl, vl;
            if (ew_r_str(&r, &k, &kl) != 0) {
                return ew_result_error(s, "bad_args");
            }
            if (kl == 4 && memcmp(k, "kind", 4) == 0 && ew_r_str(&r, &v, &vl) == 0) {
                kind = v;
                kl0 = vl;
            } else if (kl == 5 && memcmp(k, "title", 5) == 0 && ew_r_str(&r, &v, &vl) == 0) {
                title = v;
                tl = vl;
            } else if (kl == 6 && memcmp(k, "detail", 6) == 0 && ew_r_str(&r, &v, &vl) == 0) {
                detail = v;
                dl = vl;
            } else if (ncbor_r_skip(&r) != 0) {
                return ew_result_error(s, "bad_args");
            }
        }
        kk = kind_of(kind, kl0);
        if (kk < 0 || tl == 0) {
            return ew_result_error(s, "bad_args: kind 要是 decide、remind、info、update，title 不能空");
        }
        if (kk == 3 && !ew_caller_is_system(s)) {
            return ew_result_error(s, "denied: update 只給系統 app");
        }
        gate = ew_perm_gate(s, EW_PERM_NOTIFY);
        if (gate != NULL) {
            return ew_result_error(s, gate);
        }
        ew_lock(s);
        id = post_locked(s, kk, s->fg_def != NULL ? s->fg_def->id : "system", title, tl, detail, dl);
        ew_unlock(s);
        if (kk == 0 && ew_system_setting(s, EW_SYSSET_NOTIFY) == 0 && s->p.haptic != NULL) {
            (void)s->p.haptic(s->p.ctx, 35);              /* 只有「需要決定」會震動（系統設定「要我決定的」＝震動） */
        }
        s->chrome_dirty = 1;                              /* 狀態列的未讀數：這一輪處理完才重畫（app 自己重畫的話就不用了） */
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, 2);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        ncbor_w_text(&w, "id");
        ncbor_w_int(&w, id);
        return w.len;
    }
    if (strcmp(method, "clear") == 0) {
        ncbor_r r;
        uint64_t pairs, j;
        int64_t want = -1;
        unsigned o = 0, removed = 0;
        const char *me = s->fg_def != NULL ? s->fg_def->id : "system";

        ncbor_r_init(&r, args, n);
        if (n > 0 && ncbor_r_map(&r, &pairs) == 0) {
            for (j = 0; j < pairs; ++j) {
                const char *k;
                size_t kl;
                if (ew_r_str(&r, &k, &kl) != 0) {
                    return ew_result_error(s, "bad_args");
                }
                if (kl == 2 && memcmp(k, "id", 2) == 0) {
                    if (ncbor_r_int(&r, &want) != 0) {
                        r.err = 0;
                        (void)ncbor_r_skip(&r);
                        want = -1;
                    }
                } else if (ncbor_r_skip(&r) != 0) {
                    return ew_result_error(s, "bad_args");
                }
            }
        }
        ew_lock(s);
        for (i = 0; i < s->nnotices; ++i) {
            const int mine = strcmp(s->notices[i].app, me) == 0 && (want < 0 || (int64_t)s->notices[i].id == want);
            if (mine) {
                ++removed;
            } else {
                s->notices[o++] = s->notices[i];
            }
        }
        s->nnotices = o;
        ew_unlock(s);
        s->chrome_dirty = 1;
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, 2);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        ncbor_w_text(&w, "removed");
        ncbor_w_int(&w, removed);
        return w.len;
    }
    snprintf(err, sizeof(err), "not_supported: sys.notify.%.32s", method);
    return ew_result_error(s, err);
}
