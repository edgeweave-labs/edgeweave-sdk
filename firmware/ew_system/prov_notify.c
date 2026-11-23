/* sys.notify：通知中心（骨架，SPEC-METALIO §11-6）。這一波只有清單、未讀數與「全部看過了」；
 * 與「需要決定」直接在 PDA 上選，等契約另定。post 只給系統（系統 app，或系統層自己經 ew_system_notify_post），這一波系統自己發的只有「系統有新版」一種。
 * 只存在記憶體裡（最多 EW_MAX_NOTICES 則，新的在前）。 */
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

static void post_locked(ew_system *s, int kind, const char *title, size_t tl, const char *detail, size_t dl)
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
    if (s->p.epoch != NULL && s->p.epoch(s->p.ctx, &e) == 0 && e > 0) {
        n->at = e;
    }
    snprintf(n->title, sizeof(n->title), "%.*s", (int)(tl < sizeof(n->title) - 1 ? tl : sizeof(n->title) - 1), title);
    snprintf(n->detail, sizeof(n->detail), "%.*s", (int)(dl < sizeof(n->detail) - 1 ? dl : sizeof(n->detail) - 1), detail);
}

void ew_system_notify_post(ew_system *s, const char *kind, const char *title, const char *detail)
{
    const int k = kind_of(kind, strlen(kind));

    if (k < 0) {
        return;
    }
    ew_lock(s);
    post_locked(s, k, title, strlen(title), detail != NULL ? detail : "", detail != NULL ? strlen(detail) : 0u);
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
            ncbor_w_map(&w, 5);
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
        return ok_map(s);
    }
    if (strcmp(method, "post") == 0) {
        ncbor_r r;
        uint64_t pairs, j;
        const char *title = "", *detail = "", *kind = "info";
        size_t tl = 0, dl = 0, kl0 = 3;

        if (!ew_caller_is_system(s)) {
            return ew_result_error(s, "denied: post 只給系統 app");
        }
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
        {
            const int kk = kind_of(kind, kl0);
            if (kk < 0 || tl == 0) {
                return ew_result_error(s, "bad_args: kind 要是 decide、remind、info、update，title 不能空");
            }
            ew_lock(s);
            post_locked(s, kk, title, tl, detail, dl);
            ew_unlock(s);
        }
        return ok_map(s);
    }
    snprintf(err, sizeof(err), "not_supported: sys.notify.%.32s", method);
    return ew_result_error(s, err);
}
