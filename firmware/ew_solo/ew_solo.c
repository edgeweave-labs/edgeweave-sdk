/* The app: choosing it, starting it, its messages, its end. See ew_solo.h; where installed apps are kept is solo_pkg.c.
 *
 * Memory: nothing here is large and fixed. A message is built in a buffer that lives as long as the message; what an app calls waits in a queue whose entries hold a copy of the arguments and nothing else. The app's Lua heap
 * is therefore the only large thing, and its limit is measured: what is free right before it starts, less EW_SOLO_WORK for those buffers, less one eighth for the allocator (measured on an ESP32-C3: 9 to 11 % for our apps). */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "solo_priv.h"

#define PUMP_MAX 256
#define REPLY_ROOM 1024u                     /* the reply of a capability of the board: the largest that apps get is sys.firmware.status */
#define K_STORE "app.store"
#define POLL_MS 20
#define IDLE_MS 200
#define STORE_RETRY_MS 10000u               /* a store that could not be saved: how long until the next try */

static const uint8_t k_empty[] = {0xa0};

/* What an app may use of each kind a board can have. A board's other kinds (its log, the update of its firmware, sys.install) are the Hub's business, not an app's. */
static const struct { const char *kind, *m[3]; uint8_t control; } K[] = {
    {"display.scene", {"show"}, 0},
    {"input.touch", {NULL}, 0},
    {"input.button", {NULL}, 0},
    {"sense.temperature", {NULL}, 0},
    {"sense.humidity", {NULL}, 0},
    {"sense.battery", {NULL}, 0},
    {"sys.clock", {"now"}, 0},
    {"sys.firmware", {"status"}, 0},
    {"actuator.led", {"set"}, 1},
    {"audio.tone", {"play"}, 1},
    {"display.backlight", {"set", "get"}, 1},
    {"raster.text", {"render"}, 0},
};
static const node_cap_desc k_raster = {.id = "text", .kind = "raster.text", .spec = k_empty, .spec_len = sizeof(k_empty)};

/* ---- small things */

void solo_lock(ew_solo *s)
{
    if (s->plat.lock != NULL) {
        s->plat.lock(s->plat.ctx);
    }
}

void solo_unlock(ew_solo *s)
{
    if (s->plat.unlock != NULL) {
        s->plat.unlock(s->plat.ctx);
    }
}

void *solo_alloc(ew_solo *s, size_t n) { return s->c.alloc(s->c.ctx, NULL, n); }

void solo_free(ew_solo *s, void *p)
{
    if (p != NULL) {
        (void)s->c.alloc(s->c.ctx, p, 0);
    }
}

static void *cb_alloc(void *ctx, size_t n) { return solo_alloc((ew_solo *)ctx, n); }
static void cb_free(void *ctx, void *p) { solo_free((ew_solo *)ctx, p); }

void solo_logf(ew_solo *s, const char *fmt, ...)
{
    char line[240];
    va_list ap;

    if (s->plat.log == NULL) {
        return;
    }
    va_start(ap, fmt);
    (void)vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    s->plat.log(s->plat.ctx, line);
}

uint32_t solo_now(ew_solo *s) { return s->plat.now_ms(s->plat.ctx); }

ew_app_def *solo_manifest(ew_solo *s, const uint8_t *blob, size_t len, char *why, size_t cap)
{
    return ew_manifest_build(cb_alloc, cb_free, s, blob, len, 1, why, cap);
}

static void set_state(ew_solo *s, int state, const char *app, const char *why)
{
    solo_lock(s);
    s->info.state = state;
    snprintf(s->info.app, sizeof(s->info.app), "%s", app);
    snprintf(s->info.why, sizeof(s->info.why), "%s", why);
    solo_unlock(s);
}

/* ---- the screen when no app draws: what happened, in the built-in letters (ASCII; the whole text, whatever its language, is in the log) */

static void put_text(ncbor_w *w, int y, const char *tier, const char *color, const char *text, size_t n)
{
    ncbor_w_map(w, 6);
    ncbor_w_text(w, "kind");
    ncbor_w_text(w, "text");
    ncbor_w_text(w, "x");
    ncbor_w_int(w, 4);
    ncbor_w_text(w, "y");
    ncbor_w_int(w, y);
    ncbor_w_text(w, "tier");
    ncbor_w_text(w, tier);
    ncbor_w_text(w, "color");
    ncbor_w_text(w, color);
    ncbor_w_text(w, "text");
    ncbor_w_textn(w, text, n);
}

static void show_page(ew_solo *s, const char *a, const char *b, const char *c)
{
    const node_board *bd = s->n->cfg.board;
    const weave_spec *sp = &bd->scene;
    const char *in[3], *fg, *bg, *tier, *line[12];
    char text[3][112];
    size_t len[12];
    unsigned i, k, n = 0;
    int32_t cw = 0, ch = 0;
    uint8_t *buf, out[160];
    size_t olen;
    ncbor_w w;

    if (bd->screen_cap_id == NULL || sp->palette_count < 2 || sp->tier_count == 0) {
        return;
    }
    tier = sp->tiers[0];
    if (!weave_tier_metrics(tier, &cw, &ch) || cw <= 0 || sp->width < 8 + cw) {
        return;
    }
    bg = bd->emissive ? "black" : "white";
    fg = bd->emissive ? "white" : "black";
    for (i = 0, k = 0; i < sp->palette_count; ++i) {
        k |= strcmp(sp->palette[i], bg) == 0 ? 1u : 0u;
        k |= strcmp(sp->palette[i], fg) == 0 ? 2u : 0u;
    }
    if (k != 3u) {
        bg = sp->palette[0];
        fg = sp->palette[1];
    }
    in[0] = a;
    in[1] = b;
    in[2] = c;
    for (i = 0; i < 3; ++i) {                /* each sentence, the letters the screen has, broken at the width of the screen */
        const size_t cols = (size_t)((sp->width - 8) / cw);
        size_t m = 0, at;
        const char *p;

        for (p = in[i]; *p != '\0' && m < sizeof(text[i]) - 1u; ++p) {
            if (*p >= 0x20 && *p < 0x7f) {
                text[i][m++] = *p;
            }
        }
        for (at = 0; at < m && n < 12u && 4 + (int32_t)(n + 1u) * (ch + 2) <= sp->height && n < sp->max_elements; at += cols) {
            line[n] = text[i] + at;
            len[n++] = m - at < cols ? m - at : cols;
        }
    }
    if ((buf = (uint8_t *)solo_alloc(s, 1536)) == NULL) {
        return;
    }
    ncbor_w_init(&w, buf, 1536);
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "scene");
    ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "background");
    ncbor_w_text(&w, bg);
    ncbor_w_text(&w, "elements");
    ncbor_w_array(&w, n);
    for (i = 0; i < n; ++i) {
        put_text(&w, 4 + (int)i * (int)(ch + 2), tier, fg, line[i], len[i]);
    }
    if (!w.overflow) {
        (void)node_local_call(s->n, bd->screen_cap_id, "show", buf, w.len, out, sizeof(out), &olen);
    }
    solo_free(s, buf);
}

/* ---- capabilities and needs */

static int kind_row(const char *kind)
{
    unsigned i;

    for (i = 0; i < sizeof(K) / sizeof(K[0]); ++i) {
        if (strcmp(K[i].kind, kind) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static int method_of(const node_cap_desc *c, const char *method)
{
    const int k = kind_row(c->kind);
    unsigned i;

    for (i = 0; k >= 0 && i < 3u && K[k].m[i] != NULL; ++i) {
        if (strcmp(K[k].m[i], method) == 0) {
            return 1;
        }
    }
    return 0;
}

/* The j-th capability an app can have here (the board's in their order, then this host's own); NULL = no such; *yes = 0: the board names it but cannot do it on this boot. */
static const node_cap_desc *cap_at(const ew_solo *s, unsigned j, int *yes)
{
    const node_board *b = s->n->cfg.board;
    const node_cap_desc *c;
    int k;

    if (j >= b->ncaps) {
        *yes = s->c.font_for_px != NULL;
        return j == b->ncaps ? &k_raster : NULL;
    }
    c = &b->caps[j];
    k = kind_row(c->kind);
    *yes = k >= 0 && (K[k].m[0] == NULL || node_can(s->n, c, K[k].m[0]));
    return c;
}

/* The capabilities of one need; h NULL = only count them */
static unsigned bind_need(const ew_solo *s, const ew_app_need *nd, const node_cap_desc **h, unsigned room)
{
    const node_cap_desc *c;
    unsigned j, n = 0;
    int yes;

    for (j = 0; (c = cap_at(s, j, &yes)) != NULL && n < room; ++j) {
        if (yes && strcmp(c->kind, nd->kind) == 0 && ew_where_match(c->spec, c->spec_len, nd->where, nd->where_len)) {
            if (h != NULL) {
                h[n] = c;
            }
            ++n;
            if (!nd->all) {
                break;
            }
        }
    }
    return n;
}

int solo_fits(const ew_solo *s, const ew_app_def *d, char *why, size_t cap)
{
    unsigned i;

    if (d->nneeds > EW_MAX_NEEDS) {
        snprintf(why, cap, "too_large: the app needs %u capabilities, %u at most", d->nneeds, (unsigned)EW_MAX_NEEDS);
        return -1;
    }
    for (i = 0; i < d->nneeds; ++i) {
        const ew_app_need *nd = &d->needs[i];

        if (!nd->optional && bind_need(s, nd, NULL, SOLO_HANDLES) == 0) {
            snprintf(why, cap, "missing: the app needs %s (%s), this device cannot give it", nd->kind, nd->name);
            return -1;
        }
    }
    if (s->info.app_max != 0 && d->heap_limit > s->info.app_max) {
        snprintf(why, cap, "too_large: the app asks for %u KB of memory, this device can give an app %u KB", (unsigned)(d->heap_limit / 1024u), (unsigned)(s->info.app_max / 1024u));
        return -1;
    }
    return 0;
}

/* ---- weave.store: one app, one entry in the node's store: the id, a zero, the map. The entry of another app is as good as none. */

static void store_load(ew_solo *s, const char *id)
{
    const size_t idn = strlen(id) + 1u;
    uint8_t *raw = (uint8_t *)solo_alloc(s, EW_APP_ID_MAX + EW_SOLO_STORE_MAX);
    ncbor_r r;
    uint64_t pairs;
    int n;

    if (raw == NULL) {
        return;
    }
    n = s->plat.store_get(s->plat.ctx, K_STORE, raw, EW_APP_ID_MAX + EW_SOLO_STORE_MAX);
    if (n > (int)idn && memcmp(raw, id, idn) == 0) {
        ncbor_r_init(&r, raw + idn, (size_t)n - idn);
        if (ncbor_r_map(&r, &pairs) == 0) {
            ncbor_r_init(&r, raw + idn, (size_t)n - idn);
            if (ncbor_r_skip(&r) == 0 && r.pos == r.n && (s->store = (uint8_t *)solo_alloc(s, r.n)) != NULL) {
                memcpy(s->store, raw + idn, r.n);
                s->store_len = r.n;
            }
        }
        if (s->store == NULL) {
            solo_logf(s, "app %s: its store is damaged; starting with an empty one", id);
        }
    }
    solo_free(s, raw);
}

/* last: the app is about to go, there is no later try. A store that could not be saved stays marked as changed and is tried again after a while (not every turn: a store that is full or broken would
 * be written to all the time). */
static void store_save(ew_solo *s, int last)
{
    const size_t idn = s->def != NULL ? strlen(s->def->id) + 1u : 0u;
    uint8_t *raw;

    if (!s->store_dirty || s->def == NULL || (!last && s->store_failed && (uint32_t)(solo_now(s) - s->store_failed_at) < STORE_RETRY_MS)) {
        return;
    }
    raw = (uint8_t *)solo_alloc(s, idn + s->store_len);
    if (raw != NULL) {
        memcpy(raw, s->def->id, idn);
        memcpy(raw + idn, s->store, s->store_len);
    }
    if (raw == NULL || s->plat.store_put(s->plat.ctx, K_STORE, raw, idn + s->store_len) != 0) {
        s->store_failed = 1;
        s->store_failed_at = solo_now(s);
        solo_logf(s, last ? "app %s: could not save its store; what it changed is lost" : "app %s: could not save its store, trying again later", s->def->id);
    } else {
        s->store_dirty = 0;                  /* saved only once it is written */
        s->store_failed = 0;
    }
    solo_free(s, raw);
}

static void store_set(ew_solo *s, const ew_app_msg *m)
{
    const uint8_t *old = s->store != NULL ? s->store : k_empty;
    const size_t olen = s->store != NULL ? s->store_len : sizeof(k_empty);
    const int nil = m->value == NULL || (m->value_len == 1 && m->value[0] == 0xf6);
    size_t room = olen + m->key_len + m->value_len + 16u, len = 0;
    uint8_t *neu;

    if (m->key_len == 0 || m->key_len > 64) {
        return;
    }
    room = room > EW_SOLO_STORE_MAX ? EW_SOLO_STORE_MAX : room;
    neu = (uint8_t *)solo_alloc(s, room);
    if (neu == NULL || ew_cbor_map_set(old, olen, m->key, m->key_len, nil ? NULL : m->value, m->value_len, neu, room, &len) != 0) {
        solo_logf(s, "app %s: its store has no room for \"%.*s\"; the change was dropped", s->def->id, (int)m->key_len, m->key);
        solo_free(s, neu);
        return;
    }
    solo_free(s, s->store);
    s->store = neu;
    s->store_len = len;
    s->store_dirty = 1;
}

/* ---- the runtime's platform */

static double rt_now(void *ctx) { return (double)solo_now((ew_solo *)ctx) / 1000.0; }
static void *rt_raw(void *ctx, void *p, size_t n) { ew_solo *s = (ew_solo *)ctx; return s->c.alloc(s->c.ctx, p, n); }
static void rt_unload(void *ctx, const char *buf) { (void)ctx; (void)buf; }

static int rt_file(void *ctx, const char *path, const char **buf, size_t *len, const char **why)
{
    const ew_solo *s = (const ew_solo *)ctx;
    const uint8_t *p = NULL;
    unsigned i;

    (void)why;
    if (s->head != NULL) {
        p = solo_pkg_file(s, s->head, path, len);
    }
    for (i = 0; s->built != NULL && i < s->built->nfiles; ++i) {
        if (strcmp(s->built->files[i].path, path) == 0) {
            p = s->built->files[i].data;
            *len = s->built->files[i].len;
        }
    }
    *buf = (const char *)p;
    return p != NULL ? RT_LOAD_OK : RT_LOAD_NOT_FOUND;
}

static void set_fail(ew_solo *s, const char *msg, size_t n)
{
    if (s->fail[0] == '\0') {                /* the first error is the one that matters */
        snprintf(s->fail, sizeof(s->fail), "%.*s", (int)(n < sizeof(s->fail) ? n : sizeof(s->fail) - 1u), n > 0 ? msg : "unknown error");
    }
}

/* What the app sends. Inside its turn: calls only wait here (turn_end does them). */
static int rt_send(void *ctx, const uint8_t *cbor, size_t n)
{
    ew_solo *s = (ew_solo *)ctx;
    ew_app_msg m;

    if (ew_msg_parse(cbor, n, &m) != 0) {
        return -1;
    }
    if (strcmp(m.op, "log") == 0) {
        solo_logf(s, "app %s: %.*s", s->def->id, (int)(m.msg_len > 160 ? 160 : m.msg_len), m.msg);
    } else if (strcmp(m.op, "error") == 0) {
        set_fail(s, m.msg, m.msg_len);
    } else if (strcmp(m.op, "subscribe") == 0) {
        if (m.handle >= 1 && (uint64_t)m.handle <= s->nh && s->nsub < SOLO_SUBS) {
            s->sub[s->nsub].handle = (uint8_t)m.handle;
            snprintf(s->sub[s->nsub++].name, sizeof(s->sub[0].name), "%s", m.name);
            s->sample_due = s->sample_due || strncmp(s->h[m.handle - 1]->kind, "sense.", 6) == 0;
        }
    } else if (strcmp(m.op, "call") == 0) {
        solo_call *c = &s->pend[s->npend];
        const size_t room = m.args_len + 8u;

        if (s->npend >= SOLO_PENDING) {
            set_fail(s, "too many calls at the same time", 31);
            return 0;
        }
        memset(c, 0, sizeof(*c));
        c->id = m.id;
        c->handle = m.handle >= 1 && (uint64_t)m.handle <= s->nh ? (int)m.handle : 0;
        snprintf(c->method, sizeof(c->method), "%s", m.method);
        if (m.args_len > 0) {
            c->args = (uint8_t *)solo_alloc(s, room);
            c->bad = c->args == NULL ? 1 : (ew_cbor_text_fix(m.args, m.args_len, c->args, room, &c->len) != 0 ? 2 : 0);
        }
        ++s->npend;
    } else if (strcmp(m.op, "store_set") == 0) {
        store_set(s, &m);
    }
    return 0;
}

/* ---- calls */

static void deliver(ew_solo *s, const uint8_t *msg, size_t n)
{
    if (s->rt != NULL && n > 0) {
        (void)rt_deliver(s->rt, msg, n);
    }
}

static void reply_error(ew_solo *s, int64_t id, const char *error)
{
    uint8_t b[240];

    deliver(s, b, ew_msg_reply(b, sizeof(b), id, NULL, 0, error));
}

static void do_call(ew_solo *s, solo_call *c)
{
    const node_cap_desc *cap = c->handle > 0 ? s->h[c->handle - 1] : NULL;
    ew_raster_job job;
    char err[96] = "";
    const char *e = NULL;
    size_t room = REPLY_ROOM, rlen = 0;
    uint8_t *buf;
    ncbor_w w;

    if (cap == NULL) {
        e = "no_such_handle";
    } else if (c->bad != 0) {
        e = c->bad == 1 ? "busy: no memory for the arguments; send less at a time" : "bad_args: cannot encode the arguments";
    } else if (!method_of(cap, c->method) || (cap != &k_raster && !node_can(s->n, cap, c->method))) {
        snprintf(err, sizeof(err), "not_supported: %s.%s", cap->kind, c->method);
        e = err;
    } else if (K[kind_row(cap->kind)].control && s->head != NULL && s->head->perms[EW_PERM_CONTROL] != EW_PERM_AUTO) {
        e = "denied: the owner has not allowed this app to control the device; this is chosen when the app is installed";      /* no screen of this device's own to ask on */
    } else if (cap == &k_raster) {
        e = ew_raster_plan(&job, s->c.font_for_px, s->c.ctx, c->args != NULL ? c->args : k_empty, c->args != NULL ? c->len : sizeof(k_empty));
        room = job.room;
    }
    buf = e == NULL ? (uint8_t *)solo_alloc(s, EW_MSG_REPLY_HEAD + room) : NULL;
    if (e == NULL && buf == NULL) {
        e = "busy: no memory for the reply";
    }
    if (e == NULL) {
        ncbor_w_init(&w, buf, EW_MSG_REPLY_HEAD);
        ew_msg_reply_head(&w, c->id, 1);
        if (cap == &k_raster) {
            e = ew_raster_result(&job, buf + w.len, room, &rlen);
        } else if (node_local_call(s->n, cap->id, c->method, c->args, c->len, buf + w.len, room, &rlen) != 0) {
            e = "local_call_failed";
        }
    }
    solo_free(s, c->args);                   /* before the app goes on: it may send the next one as large */
    c->args = NULL;
    if (e != NULL) {
        solo_free(s, buf);
        reply_error(s, c->id, e);
        return;
    }
    deliver(s, buf, w.len + rlen);
    solo_free(s, buf);
}

static void drop_calls(ew_solo *s)
{
    while (s->npend > 0) {
        solo_free(s, s->pend[--s->npend].args);
    }
}

/* ---- stop and start */

static void stop_app(ew_solo *s)
{
    rt *old;

    store_save(s, 1);
    solo_lock(s);
    old = s->rt;
    s->rt = NULL;
    s->ev_n = 0;
    solo_unlock(s);
    if (old != NULL) {
        rt_stats st;

        rt_stats_get(old, &st);
        rt_free(old);
        solo_logf(s, "app %s: stopped; it used %u KB of the %u KB it could have", s->def->id, (unsigned)((st.mem_peak + 1023u) / 1024u), (unsigned)(s->info.limit / 1024u));
    }
    drop_calls(s);
    solo_free(s, s->store);
    s->store = NULL;
    s->store_len = 0;
    s->store_dirty = 0;
    s->store_failed = 0;
    s->nsub = 0;
    s->nh = 0;
    s->sample_due = 0;
    solo_free(s, s->def);
    s->def = NULL;
    s->head = NULL;
    s->built = NULL;
}

/* The app has ended or cannot be started: free it, say so on the screen and in the log */
static void end_app(ew_solo *s, int state, const char *title, const char *why)
{
    char id[EW_APP_ID_MAX], text[128];

    snprintf(id, sizeof(id), "%s", s->def != NULL ? s->def->id : s->info.app);
    snprintf(text, sizeof(text), "%.*s", (int)sizeof(text) - 1, why);
    stop_app(s);
    solo_logf(s, "app %s: %s: %s", id, title, text);
    set_state(s, state, id, text);
    s->stopped_at = solo_now(s);
    show_page(s, id, title, text);
}

/* The init message: the needs with their capabilities, the sizes of the letters, the settings of the manifest, the store. The buffer grows until the message fits. */
static uint8_t *init_msg(ew_solo *s, size_t *len)
{
    const char *me = s->n->cfg.name != NULL ? s->n->cfg.name : "";
    size_t cap = 1024;
    uint8_t *b = NULL;
    unsigned i, k;
    ncbor_w w;

    do {
        solo_free(s, b);
        cap *= 2u;
        if ((b = (uint8_t *)solo_alloc(s, cap)) == NULL) {
            return NULL;
        }
        ncbor_w_init(&w, b, cap);
        ncbor_w_map(&w, 7);
        ncbor_w_text(&w, "op");
        ncbor_w_text(&w, "init");
        ncbor_w_text(&w, "app");
        ncbor_w_text(&w, s->def->id);
        ncbor_w_text(&w, "needs");
        ncbor_w_map(&w, s->def->nneeds);
        for (i = 0; i < s->def->nneeds; ++i) {
            ew_msg_put_need(&w, &s->def->needs[i], s->count[i]);
            for (k = s->first[i]; k < (unsigned)s->first[i] + s->count[i]; ++k) {
                ew_msg_put_cap(&w, k + 1u, 1, me, s->h[k]->id, s->h[k]->kind, s->h[k]->spec, s->h[k]->spec_len, ew_kind_find(s->h[k]->kind));
            }
        }
        ew_msg_put_metrics(&w);
        ncbor_w_text(&w, "settings");
        if (s->def->settings != NULL && s->def->settings_len > 0) {
            ncbor_w_raw(&w, s->def->settings, s->def->settings_len);
        } else {
            ncbor_w_map(&w, 0);
        }
        ncbor_w_text(&w, "store");
        ncbor_w_raw(&w, s->store != NULL ? s->store : k_empty, s->store != NULL ? s->store_len : sizeof(k_empty));
        ncbor_w_text(&w, "store_limit");
        ncbor_w_uint(&w, EW_SOLO_STORE_MAX);
    } while (w.overflow && cap < 16384u);
    *len = w.overflow ? 0u : w.len;
    return b;
}

static void start_app(ew_solo *s)
{
    const pkg_head *h;
    const uint8_t *man = NULL;
    size_t mlen = 0, room, limit;
    char why[128] = "";
    rt_platform pl;
    rt_limits lim;
    uint8_t *msg;
    unsigned i;
    rt *r;

    room = s->c.room(s->c.ctx);
    solo_lock(s);
    s->info.app_max = room > EW_SOLO_WORK ? (room - EW_SOLO_WORK) / 8u * 7u : 0u;
    s->info.limit = s->info.used = s->info.peak = 0;
    h = solo_pkg_current(s, NULL);
    solo_unlock(s);
    if (h != NULL && s->c.builtin != NULL && strcmp(h->id, s->built_id) == 0 && ew_ver_cmp(s->built_ver, h->version) > 0) {
        h = NULL;                            /* the firmware brought a newer version of the same app */
    }
    if (h != NULL) {
        s->head = h;
        man = solo_pkg_file(s, h, "app.cbor", &mlen);
    } else if (s->c.builtin != NULL) {
        s->built = s->c.builtin;
        man = s->built->manifest;
        mlen = s->built->manifest_len;
    }
    if (man == NULL) {
        set_state(s, EW_SOLO_EMPTY, "", "");
        return;
    }
    snprintf(s->info.app, sizeof(s->info.app), "%s", h != NULL ? h->id : s->built_id);
    if ((s->def = solo_manifest(s, man, mlen, why, sizeof(why))) == NULL || solo_fits(s, s->def, why, sizeof(why)) != 0) {
        end_app(s, EW_SOLO_REFUSED, "cannot run here", why);
        return;
    }
    for (i = 0; i < s->def->nneeds; ++i) {
        s->first[i] = (uint8_t)s->nh;
        s->count[i] = (uint8_t)bind_need(s, &s->def->needs[i], s->h + s->nh, SOLO_HANDLES - s->nh);
        s->nh += s->count[i];
        if (s->count[i] == 0 && !s->def->needs[i].optional) {
            end_app(s, EW_SOLO_REFUSED, "cannot run here", "too_large: the app uses too many capabilities at the same time");
            return;
        }
    }
    store_load(s, s->def->id);
    limit = s->def->heap_limit != 0 ? s->def->heap_limit : s->info.app_max;
    memset(&pl, 0, sizeof(pl));
    pl.ctx = s;
    pl.now = rt_now;
    pl.send = rt_send;
    pl.load = rt_file;
    pl.unload = rt_unload;
    pl.cpu = NULL;
    pl.raw_alloc = rt_raw;
    lim.mem_limit = limit;
    lim.instr_limit = s->c.instr_limit != 0 ? s->c.instr_limit : RT_DEFAULT_INSTR_LIMIT;
    lim.time_limit_s = 0.0;
    s->fail[0] = '\0';
    solo_logf(s, "app %s %s: starting; it can have %u KB of memory, this device can give %u KB", s->def->id, s->def->version, (unsigned)(limit / 1024u), (unsigned)(s->info.app_max / 1024u));
    r = rt_new(&pl, &lim, 0);
    if (r == NULL || rt_init_error(r) != NULL) {
        snprintf(why, sizeof(why), "too_large: this device can give an app %u KB, too little to start one", (unsigned)(s->info.app_max / 1024u));
        if (r != NULL) {
            solo_logf(s, "app %s: %s", s->def->id, rt_init_error(r));
            rt_free(r);
        }
        end_app(s, EW_SOLO_REFUSED, "cannot run here", why);
        return;
    }
    rt_set_stack_end(r, s->c.stack_end);
    s->info.limit = limit;
    set_state(s, EW_SOLO_RUNNING, s->def->id, "");
    solo_lock(s);
    s->rt = r;
    solo_unlock(s);
    msg = init_msg(s, &mlen);
    if (msg == NULL || mlen == 0) {
        set_fail(s, "the first message does not fit in memory", 40);
    }
    deliver(s, msg, msg != NULL ? mlen : 0u);
    solo_free(s, msg);
}

/* ---- after every turn */

static void turn_end(ew_solo *s)
{
    unsigned guard;
    rt_stats st;

    for (guard = 0; s->rt != NULL && s->npend > 0 && s->fail[0] == '\0'; ++guard) {
        solo_call c = s->pend[0];

        if (guard >= PUMP_MAX) {
            set_fail(s, "the app keeps making calls without a pause", 42);
            solo_free(s, c.args);
            memmove(s->pend, s->pend + 1, --s->npend * sizeof(s->pend[0]));
            break;
        }
        memmove(s->pend, s->pend + 1, --s->npend * sizeof(s->pend[0]));
        do_call(s, &c);
    }
    if (s->rt == NULL) {
        return;
    }
    store_save(s, 0);
    rt_stats_get(s->rt, &st);
    solo_lock(s);
    s->info.used = st.mem_used;
    s->info.peak = st.mem_peak;
    solo_unlock(s);
    if (s->fail[0] != '\0') {
        char why[sizeof(s->fail) + 1u];

        snprintf(why, sizeof(why), "%s", s->fail);
        end_app(s, EW_SOLO_STOPPED, "stopped", why);
    }
}

/* ---- inputs and data */

static const node_cap_desc *key_cap(const ew_solo *s, const char *kind, int key)
{
    const node_board *b = s->n->cfg.board;
    unsigned i;

    for (i = 0; i < b->ncaps; ++i) {
        if (strcmp(b->caps[i].kind, kind) == 0 && key-- == 0) {
            return &b->caps[i];
        }
    }
    return NULL;
}

static void data(ew_solo *s, const node_cap_desc *cap, const char *name, const uint8_t *v, size_t n)
{
    uint8_t b[160];
    unsigned i;

    for (i = 0; i < s->nsub && s->rt != NULL && s->fail[0] == '\0'; ++i) {
        if (s->h[s->sub[i].handle - 1] == cap && strcmp(s->sub[i].name, name) == 0) {
            deliver(s, b, ew_msg_data(b, sizeof(b), s->sub[i].handle, name, v, n));
        }
    }
}

/* One input: to the node, which publishes it, and to the app. 1 = there was one. */
static int input(ew_solo *s)
{
    static const char *const KEY[] = {"", "down", "up", "click", "long"}, *const TOUCH[] = {"", "tap", "down", "move", "up"};
    const node_cap_desc *cap;
    solo_input in;
    uint8_t v[40];
    ncbor_w w;
    int key = 0, code = 0, x = 0, y = 0;

    memset(&in, 0, sizeof(in));
    if (s->plat.poll_key != NULL ? s->plat.poll_key(s->plat.ctx, &key, &code) != 0 : (s->plat.poll_button != NULL && (code = s->plat.poll_button(s->plat.ctx)) != 0)) {
        in.type = 1;
        in.a = (int8_t)key;
        in.b = (int8_t)code;
    } else if (s->plat.poll_touch != NULL && s->plat.poll_touch(s->plat.ctx, &code, &x, &y) != 0 && code != 0) {
        in.type = 2;
        in.b = (int8_t)code;
        in.x = (int16_t)x;
        in.y = (int16_t)y;
    } else {
        return 0;
    }
    solo_lock(s);
    if (s->in_n < SOLO_EVENTS) {             /* the node takes them only while it is connected: the newest are kept out, an old tap has no meaning later */
        in.t = solo_now(s);
        s->in[s->in_n++] = in;
    }
    if (in.type == 2 && s->n->cfg.touch_calibration) {
        ew_tcal_apply(&s->n->tcal, x, y, (int)s->n->cfg.board->scene.width, (int)s->n->cfg.board->scene.height, &x, &y);
    }
    solo_unlock(s);
    if (code < 1 || code > 4 || (cap = key_cap(s, in.type == 1 ? "input.button" : "input.touch", key)) == NULL || x < 0 || y < 0) {
        return 1;
    }
    if (s->rt == NULL) {
        if ((s->info.state == EW_SOLO_STOPPED || s->info.state == EW_SOLO_REFUSED) && (in.type == 1 ? code == 3 : code == 1 || code == 4)) {
            s->want_start = 1;               /* a click or a tap: try again */
        }
        return 1;
    }
    ncbor_w_init(&w, v, sizeof(v));
    if (in.type == 1) {
        ncbor_w_text(&w, KEY[code]);
    } else {
        ncbor_w_map(&w, 3);
        ncbor_w_text(&w, "kind");
        ncbor_w_text(&w, TOUCH[code]);
        ncbor_w_text(&w, "x");
        ncbor_w_uint(&w, (uint64_t)x);
        ncbor_w_text(&w, "y");
        ncbor_w_uint(&w, (uint64_t)y);
    }
    data(s, cap, "event", v, w.len);
    turn_end(s);
    return 1;
}

static void events(ew_solo *s)
{
    for (;;) {
        solo_event e;

        solo_lock(s);
        if (s->ev_n == 0) {
            solo_unlock(s);
            return;
        }
        e = s->ev[0];
        memmove(s->ev, s->ev + 1, --s->ev_n * sizeof(s->ev[0]));
        solo_unlock(s);
        data(s, e.cap, e.name, e.val, e.len);
        turn_end(s);
    }
}

static void sample(ew_solo *s)
{
    const uint32_t now = solo_now(s);
    unsigned i;

    for (i = 0; i < s->nsub; ++i) {
        if (strncmp(s->h[s->sub[i].handle - 1]->kind, "sense.", 6) == 0) {
            if (s->sample_due || (uint32_t)(now - s->sampled_at) >= EW_SAMPLE_MS) {
                s->sample_due = 0;
                s->sampled_at = now;
                (void)node_local_sample(s->n);
            }
            return;
        }
    }
}

/* ---- the node's side: the platform table as node_core sees it. The host is one per device, so it is found by a pointer here: the table's ctx stays the platform's own. */

static ew_solo *g_solo;

static int take_input(int type, solo_input *out)
{
    ew_solo *s = g_solo;
    unsigned i;
    int got = 0;

    solo_lock(s);
    for (i = 0; i < s->in_n && !got; ++i) {
        if (s->in[i].type == type) {
            *out = s->in[i];
            memmove(&s->in[i], &s->in[i + 1u], (s->in_n - i - 1u) * sizeof(s->in[0]));
            --s->in_n;
            got = (uint32_t)(solo_now(s) - out->t) < 5000u;
            i -= got ? 0u : 1u;              /* too old (the Hub was away): not an event any more */
        }
    }
    solo_unlock(s);
    return got;
}

static int node_key(void *ctx, int *key, int *code)
{
    solo_input in;

    (void)ctx;
    if (!take_input(1, &in)) {
        return 0;
    }
    *key = in.a;
    *code = in.b;
    return 1;
}

static int node_touch(void *ctx, int *kind, int *x, int *y)
{
    solo_input in;

    (void)ctx;
    if (!take_input(2, &in)) {
        return 0;
    }
    *kind = in.b;
    *x = in.x;
    *y = in.y;
    return 1;
}

/* Under the lock. The app's own inputs do not come this way (input() gives them at once), only what the node measures. */
static void node_published(void *ctx, const char *cap_id, const char *name, const uint8_t *cbor, size_t len)
{
    ew_solo *s = g_solo;
    unsigned i;

    if (s->plat.on_publish != NULL) {
        s->plat.on_publish(ctx, cap_id, name, cbor, len);
    }
    if (s->rt == NULL || s->n == NULL || s->ev_n >= SOLO_EVENTS || len > sizeof(s->ev[0].val)) {
        return;
    }
    for (i = 0; i < s->nh; ++i) {
        if (strcmp(s->h[i]->id, cap_id) == 0 && strncmp(s->h[i]->kind, "sense.", 6) == 0) {
            solo_event *e = &s->ev[s->ev_n++];

            e->cap = s->h[i];
            e->name = name;
            e->len = (uint8_t)len;
            memcpy(e->val, cbor, len);
            return;
        }
    }
}

/* The screen belongs to the app while it runs: what the Hub shows is checked and answered as always, and not drawn */
static int node_gate(void *ctx, int origin)
{
    const ew_solo *s = g_solo;

    if (origin == NODE_ORIGIN_REMOTE && (s->rt != NULL || s->inst != NULL)) {
        return NODE_GATE_STASH;
    }
    return s->plat.scene_gate != NULL ? s->plat.scene_gate(ctx, origin) : NODE_GATE_PASS;
}

static int node_ext(void *ctx, const char *kind, const char *method, const uint8_t *args, size_t n, uint8_t *out, size_t cap, size_t *out_len)
{
    ew_solo *s = g_solo;

    if (strcmp(kind, "sys.install") == 0 && s->n != NULL) {
        return solo_pkg_call(s, method, args, n, out, cap, out_len);
    }
    return s->plat.ext_call != NULL ? s->plat.ext_call(ctx, kind, method, args, n, out, cap, out_len) : -1;
}

/* ---- the entry points */

ew_solo *ew_solo_new(const ew_solo_cfg *cfg)
{
    ew_solo *s = (ew_solo *)cfg->alloc(cfg->ctx, NULL, sizeof(*s));

    if (s != NULL) {
        memset(s, 0, sizeof(*s));
        s->c = *cfg;
        g_solo = s;
    }
    return s;
}

void ew_solo_attach(ew_solo *s, node_platform *plat)
{
    s->plat = *plat;
    plat->poll_button = NULL;
    plat->poll_key = s->plat.poll_key != NULL || s->plat.poll_button != NULL ? node_key : NULL;
    plat->poll_touch = s->plat.poll_touch != NULL ? node_touch : NULL;
    plat->on_publish = node_published;
    plat->scene_gate = node_gate;
    if (s->c.flash != NULL) {
        plat->ext_call = node_ext;
    }
}

void ew_solo_start(ew_solo *s, node *n)
{
    char why[96] = "";

    s->n = n;
    if (s->c.builtin != NULL) {
        ew_app_def *d = solo_manifest(s, s->c.builtin->manifest, s->c.builtin->manifest_len, why, sizeof(why));

        if (d != NULL) {
            snprintf(s->built_id, sizeof(s->built_id), "%s", d->id);
            snprintf(s->built_ver, sizeof(s->built_ver), "%s", d->version);
        } else {
            solo_logf(s, "the app in the firmware cannot be read: %s", why);
            s->c.builtin = NULL;
        }
        solo_free(s, d);
    }
    s->want_start = 1;
}

int ew_solo_step(ew_solo *s)
{
    const int wait = s->plat.poll_key != NULL || s->plat.poll_button != NULL || s->plat.poll_touch != NULL ? POLL_MS : IDLE_MS;
    int op, busy, start, ms;
    unsigned i;

    solo_lock(s);
    busy = solo_pkg_busy(s);
    op = s->op;
    start = s->want_start;
    s->want_start = 0;
    solo_unlock(s);
    if (busy) {                              /* the memory of the app is what checking the new one takes; the version that runs stays in its half of the flash */
        if (s->info.state != EW_SOLO_INSTALLING) {
            char id[EW_APP_ID_MAX];

            stop_app(s);
            solo_lock(s);
            snprintf(id, sizeof(id), "%s", s->inst != NULL ? s->inst->id : "");
            solo_unlock(s);
            set_state(s, EW_SOLO_INSTALLING, id, "");
            show_page(s, id, "installing", "");
        }
        while (input(s)) {}
        return wait;
    }
    if (op != OP_NONE) {
        stop_app(s);
        solo_pkg_op(s, op);
        start = 1;
    }
    if (start || (s->info.state == EW_SOLO_STOPPED && (uint32_t)(solo_now(s) - s->stopped_at) >= EW_SOLO_RETRY_MS)) {
        stop_app(s);
        start_app(s);
        turn_end(s);
    }
    for (i = 0; i < SOLO_EVENTS && input(s); ++i) {}
    if (s->rt == NULL) {
        return wait;
    }
    sample(s);
    events(s);
    if (s->rt != NULL) {
        rt_tick(s->rt);
        turn_end(s);
    }
    ms = s->rt != NULL ? rt_timeout_ms(s->rt) : -1;
    return ms >= 0 && ms < wait ? ms : wait;
}

void ew_solo_get(ew_solo *s, ew_solo_info *out)
{
    solo_lock(s);
    *out = s->info;
    solo_unlock(s);
}

void ew_solo_free(ew_solo *s)
{
    if (s != NULL) {
        stop_app(s);
        solo_free(s, s->inst);
        g_solo = NULL;
        s->c.alloc(s->c.ctx, s, 0);
    }
}
