/* The messages between an app (runtime/lua/weave.lua) and the host that runs it on a device: reading what the app sends, writing init's parts, replies and data. Pure functions on buffers, used by the device system layer
 * (apphost.c) and by the host of one app on a chip without PSRAM (firmware/ew_solo): an app sees the same messages on both. */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

const ew_kind_def *ew_kind_find(const char *kind)
{
    unsigned i;

    for (i = 0; i < ew_catalog_count; ++i) {
        if (strcmp(ew_catalog[i].kind, kind) == 0) {
            return &ew_catalog[i];
        }
    }
    return NULL;
}

static int copy_str(ncbor_r *r, char *out, size_t cap)
{
    const char *v;
    size_t n;

    if (ew_r_str(r, &v, &n) != 0) {
        return -1;
    }
    snprintf(out, cap, "%.*s", (int)n, v);
    return 0;
}

static int raw(ncbor_r *r, const uint8_t *cbor, const uint8_t **out, size_t *len)
{
    const size_t st = r->pos;

    if (ncbor_r_skip(r) != 0) {
        return -1;
    }
    *out = cbor + st;
    *len = r->pos - st;
    return 0;
}

int ew_msg_parse(const uint8_t *cbor, size_t n, ew_app_msg *m)
{
    ncbor_r r;
    uint64_t pairs, i;

    memset(m, 0, sizeof(*m));
    m->msg = "";
    m->key = "";
    ncbor_r_init(&r, cbor, n);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        int bad;

        if (ew_r_str(&r, &k, &kl) != 0) {
            return -1;
        }
        if (ncbor_text_is(k, kl, "op")) {
            bad = copy_str(&r, m->op, sizeof(m->op));
        } else if (ncbor_text_is(k, kl, "id")) {
            bad = ncbor_r_int(&r, &m->id);
        } else if (ncbor_text_is(k, kl, "handle")) {
            bad = ncbor_r_int(&r, &m->handle);
        } else if (ncbor_text_is(k, kl, "method")) {
            bad = copy_str(&r, m->method, sizeof(m->method));
        } else if (ncbor_text_is(k, kl, "name")) {
            bad = copy_str(&r, m->name, sizeof(m->name));
        } else if (ncbor_text_is(k, kl, "msg")) {
            bad = ew_r_str(&r, &m->msg, &m->msg_len);
        } else if (ncbor_text_is(k, kl, "key")) {
            bad = ew_r_str(&r, &m->key, &m->key_len);
        } else if (ncbor_text_is(k, kl, "value")) {
            bad = raw(&r, cbor, &m->value, &m->value_len);
        } else if (ncbor_text_is(k, kl, "args")) {
            bad = raw(&r, cbor, &m->args, &m->args_len);
        } else {
            bad = ncbor_r_skip(&r);
        }
        if (bad != 0) {
            return -1;
        }
    }
    return 0;
}

void ew_msg_put_cap(ncbor_w *w, unsigned handle, int online, const char *node, const char *id, const char *kind, const uint8_t *spec, size_t spec_len, const ew_kind_def *d)
{
    unsigned m, a;

    ncbor_w_map(w, 8);
    ncbor_w_text(w, "handle");
    ncbor_w_uint(w, handle);
    ncbor_w_text(w, "online");
    ncbor_w_bool(w, online);
    ncbor_w_text(w, "node");
    ncbor_w_text(w, node);
    ncbor_w_text(w, "id");
    ncbor_w_text(w, id);
    ncbor_w_text(w, "kind");
    ncbor_w_text(w, kind);
    ncbor_w_text(w, "spec");
    ncbor_w_raw(w, spec, spec_len);
    ncbor_w_text(w, "data");
    ncbor_w_array(w, d != NULL ? d->ndata : 0);
    for (a = 0; d != NULL && a < d->ndata; ++a) {
        ncbor_w_text(w, d->data[a]);
    }
    ncbor_w_text(w, "methods");
    /* 和 Hub 一樣把契約裡這個能力種類的全部方法都給 weave.lua；本機不提供（或不准 app 用）的方法，呼叫時回 not_supported，不當機 */
    ncbor_w_map(w, d != NULL ? d->nmethods : 0);
    for (m = 0; d != NULL && m < d->nmethods; ++m) {
        ncbor_w_text(w, d->methods[m].name);
        ncbor_w_array(w, d->methods[m].nargs);
        for (a = 0; a < d->methods[m].nargs; ++a) {
            ncbor_w_text(w, d->methods[m].args[a]);
        }
    }
}

void ew_msg_put_need(ncbor_w *w, const ew_app_need *nd, unsigned ncaps)
{
    ncbor_w_text(w, nd->name);
    ncbor_w_map(w, 3);
    ncbor_w_text(w, "count");
    ncbor_w_text(w, nd->all ? "all" : "one");
    ncbor_w_text(w, "optional");
    ncbor_w_bool(w, nd->optional);
    ncbor_w_text(w, "caps");
    ncbor_w_array(w, ncaps);
}

void ew_msg_put_metrics(ncbor_w *w)
{
    static const char *const tiers[] = {"small", "medium", "large"};
    unsigned i;

    ncbor_w_text(w, "metrics");
    ncbor_w_map(w, 3);
    for (i = 0; i < 3; ++i) {
        int32_t cw = 0, ch = 0;
        (void)weave_tier_metrics(tiers[i], &cw, &ch);
        ncbor_w_text(w, tiers[i]);
        ncbor_w_map(w, 2);
        ncbor_w_text(w, "w");
        ncbor_w_int(w, cw);
        ncbor_w_text(w, "h");
        ncbor_w_int(w, ch);
    }
}

void ew_msg_reply_head(ncbor_w *w, int64_t id, int ok)
{
    ncbor_w_map(w, 4);
    ncbor_w_text(w, "op");
    ncbor_w_text(w, "reply");
    ncbor_w_text(w, "id");
    ncbor_w_int(w, id);
    ncbor_w_text(w, "ok");
    ncbor_w_bool(w, ok);
    ncbor_w_text(w, ok ? "result" : "error");
}

size_t ew_msg_reply(uint8_t *out, size_t cap, int64_t id, const uint8_t *result, size_t len, const char *error)
{
    ncbor_w w;

    ncbor_w_init(&w, out, cap);
    ew_msg_reply_head(&w, id, error == NULL);
    if (error != NULL) {
        ncbor_w_text(&w, error);
    } else {
        ncbor_w_raw(&w, result, len);
    }
    return w.overflow ? 0u : w.len;
}

/* One more field at the end of a message of four (a reply, a data point): the map head becomes five. 0 = does not fit. */
size_t ew_msg_add_uint(uint8_t *msg, size_t len, size_t cap, const char *key, uint32_t value)
{
    ncbor_w w;

    if (len == 0u || msg[0] != 0xA4u) {
        return 0u;
    }
    ncbor_w_init(&w, msg + len, cap - len);
    ncbor_w_text(&w, key);
    ncbor_w_uint(&w, value);
    if (w.overflow) {
        return 0u;
    }
    msg[0] = 0xA5u;
    return len + w.len;
}

size_t ew_msg_data(uint8_t *out, size_t cap, int handle, const char *name, const uint8_t *value, size_t len)
{
    ncbor_w w;

    ncbor_w_init(&w, out, cap);
    ncbor_w_map(&w, 4);
    ncbor_w_text(&w, "op");
    ncbor_w_text(&w, "data");
    ncbor_w_text(&w, "handle");
    ncbor_w_int(&w, handle);
    ncbor_w_text(&w, "name");
    ncbor_w_text(&w, name);
    ncbor_w_text(&w, "value");
    ncbor_w_raw(&w, value, len);
    return w.overflow ? 0u : w.len;
}
