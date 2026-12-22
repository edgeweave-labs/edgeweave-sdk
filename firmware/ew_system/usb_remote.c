/* USB control: what the computer on the cable may do while Debug Mode was opened on the device (compiled for a board that declares sys.debug; docs/design/usb-debug.md).
 *
 * This file is the list of what is allowed (CALLS below) and the way a call goes: the transport task feeds the line in (ew_usbdbg.c puts requests together), a call waits for the ui task, which is the only one that
 * touches apps, and the reply goes out line by line. Keys and touches do not wait: they enter where the real ones do. Nothing is a second implementation: the picture, the log, the apps, the installer and the
 * settings are the capabilities the Hub and the settings app already use.
 *
 * What is not here is not reachable: no network settings (names, passwords), no key-value store, no NVS, no file, no Lua, and not the switch of Debug Mode itself except off. A text setting of an app can be a token:
 * it reads back as "***", over the line and on the settings page a picture could show (prov_settings.c). A request is a CBOR map {k: kind, m: method, a: args}, a reply {ok: true, result: map} or {ok: false, error: text}. */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"
#include "ew_usbdbg.h"

#define REQ_MAX 16384u                           /* a chunk of an install (EW_INST_CHUNK_MAX) with what is around it */
#define HEAD 12u                                 /* {ok: true, result: ...}: the bytes in front of the result map */
#define ACT_DELAY_MS 400u                        /* a restart, a nap and "off" wait until the reply is on the cable */

enum { JOB_NONE = 0, JOB_QUEUED, JOB_RUNNING, JOB_DONE };
enum { ACT_NONE = 0, ACT_RESTART, ACT_OFF, ACT_NAP };
enum { VIA_NODE, VIA_APPS, VIA_STATUS, VIA_SETTINGS, VIA_INSTALL, VIA_USB };

static const struct {
    const char *kind, *method;
    int via;
} CALLS[] = {
    {"display.scene", "snapshot", VIA_NODE},
    {"sys.log", "tail", VIA_NODE},
    {"sys.debug", "status", VIA_NODE},
    {"sys.firmware", "status", VIA_NODE},
    {"sys.firmware", "last_crash", VIA_NODE},
    {"sys.apps", "list", VIA_APPS},
    {"sys.apps", "launch", VIA_APPS},
    {"sys.apps", "stop", VIA_APPS},
    {"sys.status", "get", VIA_STATUS},
    {"sys.status", "storage", VIA_STATUS},
    {"sys.status", "power", VIA_STATUS},
    {"sys.settings", "system", VIA_SETTINGS},
    {"sys.settings", "set", VIA_SETTINGS},
    {"sys.settings", "app", VIA_SETTINGS},
    {"sys.settings", "app_set", VIA_SETTINGS},
    {"sys.settings", "app_reset", VIA_SETTINGS},
    {"sys.settings", "app_perm", VIA_SETTINGS},
    {"sys.settings", "clear_afterimage", VIA_SETTINGS},
    {"sys.install", "list", VIA_INSTALL},
    {"sys.install", "status", VIA_INSTALL},
    {"sys.install", "begin", VIA_INSTALL},
    {"sys.install", "chunk", VIA_INSTALL},
    {"sys.install", "commit", VIA_INSTALL},
    {"sys.install", "abort", VIA_INSTALL},
    {"sys.install", "remove", VIA_INSTALL},
    {"sys.install", "rollback", VIA_INSTALL},
    {"usb.debug", "hello", VIA_USB},             /* who is this and what is it doing */
    {"usb.debug", "key", VIA_USB},               /* {key: name or number, how: click | long | down | up} */
    {"usb.debug", "touch", VIA_USB},             /* {kind: tap | down | move | up, x, y} */
    {"usb.debug", "lock", VIA_USB},
    {"usb.debug", "unlock", VIA_USB},
    {"usb.debug", "sleep", VIA_USB},             /* {seconds}: the power policy of a device that is on battery and not in Debug Mode, for so long */
    {"usb.debug", "restart", VIA_USB},
    {"usb.debug", "off", VIA_USB},               /* close Debug Mode: only somebody at the device opens it for USB again */
};

typedef struct {
    char kind[24], method[24];
    const uint8_t *args;
    size_t args_len;
    int via;
} call;

struct ew_usb {
    /* the transport task's */
    ew_ud_rx recv;
    uint8_t *req[2];                             /* one is being put together, the other belongs to the call that waits or runs */
    unsigned cur;
    ew_ud_tx send;
    char ack[64];
    size_t ack_len;
    uint32_t last_id;                            /* the last request that was taken; the same id again is the same request: it is answered again, not done again */
    int have_last;
    uint8_t now[160];                            /* the reply of a call that did not wait */
    size_t now_len;
    int last_now;                                /* the reply to last_id is in `now` (else in rep) */
    /* between the two tasks: `job` under ew_lock. The call and rep belong to the ui task from QUEUED to DONE, to the transport otherwise */
    int job;
    uint32_t job_id;
    call c;
    uint8_t *rep;
    size_t rep_cap, rep_len;
    /* the ui task's */
    int calling;
    int act, act_arg;
    uint32_t act_at;
};

int ew_usb_calling(const ew_system *s)
{
    return s->usb != NULL && s->usb->calling;
}

int ew_usb_set_calling(ew_system *s, int calling)
{
    const int was = ew_usb_calling(s);

    if (s->usb != NULL) {
        s->usb->calling = calling;
    }
    return was;
}

static int allowed(const ew_system *s)
{
    return s->p.debug != NULL && s->p.debug->state(s->p.ctx) == EW_DBG_USB;
}

int ew_usb_hides(const ew_system *s, const ew_app_def *owner)
{
    return ew_usb_calling(s) || (allowed(s) && s->fg_def != owner);
}

/* ---- replies */

static size_t put_error(uint8_t *out, size_t cap, const char *error)
{
    ncbor_w w;

    ncbor_w_init(&w, out, cap);
    ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 0);
    ncbor_w_text(&w, "error");
    ncbor_w_text(&w, error);
    return w.overflow ? 0u : w.len;
}

/* {ok: true, result: ...: HEAD bytes; the result map comes right behind them. */
static void put_head(uint8_t *out)
{
    ncbor_w w;

    ncbor_w_init(&w, out, HEAD);
    ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "result");
}

static int text_eq(const char *s, size_t n, const char *lit)
{
    return strlen(lit) == n && memcmp(s, lit, n) == 0;
}

/* ---- the arguments of usb.debug (flat maps of text and integers) */
typedef struct {
    char key[16], how[8], kind[8];
    int64_t pkey, x, y, seconds;                 /* -1 = not given */
} uargs;

static int parse_uargs(const uint8_t *args, size_t n, uargs *u)
{
    ncbor_r r;
    uint64_t pairs, i;

    memset(u, 0, sizeof(*u));
    u->pkey = u->x = u->y = u->seconds = -1;
    if (n == 0u) {
        return 0;
    }
    ncbor_r_init(&r, args, n);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k, *v;
        size_t kl, vl;
        char *dst = NULL;
        size_t cap = 0;
        int64_t *num = NULL;

        if (ncbor_r_text(&r, &k, &kl) != 0) {
            return -1;
        }
        if (text_eq(k, kl, "key")) {
            const ncbor_r before = r;            /* a reader that failed stays failed */

            if (ncbor_r_int(&r, &u->pkey) == 0) {
                continue;
            }
            r = before;
            u->pkey = -1;
            dst = u->key;
            cap = sizeof(u->key);
        } else if (text_eq(k, kl, "how")) {
            dst = u->how;
            cap = sizeof(u->how);
        } else if (text_eq(k, kl, "kind")) {
            dst = u->kind;
            cap = sizeof(u->kind);
        } else if (text_eq(k, kl, "x")) {
            num = &u->x;
        } else if (text_eq(k, kl, "y")) {
            num = &u->y;
        } else if (text_eq(k, kl, "seconds")) {
            num = &u->seconds;
        }
        if (dst != NULL) {
            if (ncbor_r_text(&r, &v, &vl) != 0 || vl >= cap) {
                return -1;
            }
            memcpy(dst, v, vl);
            dst[vl] = '\0';
        } else if (num != NULL) {
            if (ncbor_r_int(&r, num) != 0) {
                return -1;
            }
        } else if (ncbor_r_skip(&r) != 0) {
            return -1;
        }
    }
    return 0;
}

/* ---- keys and touches: the transport task, at once */

/* {ok: true, result: {ok: true, locked: bool}}: a locked device takes only the slider (ew_system_post_key), and the caller should know why nothing happened. */
static size_t put_input_ok(ew_system *s, uint8_t *out, size_t cap)
{
    ncbor_w w;

    put_head(out);
    ncbor_w_init(&w, out + HEAD, cap - HEAD);
    ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "locked");
    ncbor_w_bool(&w, ew_system_lock_state(s, NULL) != EW_LOCK_OFF);
    return w.overflow ? 0u : HEAD + w.len;
}

static size_t do_key(ew_system *s, const uargs *u, uint8_t *out, size_t cap)
{
    const int nkeys = s->p.shell->keys.nkeys;
    int k = (int)(u->pkey >= 0 && u->pkey < nkeys ? u->pkey : -1), i;

    for (i = 0; u->key[0] != '\0' && s->p.debug->key_names != NULL && i < nkeys; ++i) {
        if (strcmp(u->key, s->p.debug->key_names[i]) == 0) {
            k = i;
        }
    }
    if (k < 0) {
        return put_error(out, cap, "bad_args: no such key (hello lists them)");
    }
    if (u->how[0] == '\0' || strcmp(u->how, "click") == 0) {
        ew_system_post_key(s, k, EW_KEY_DOWN);
        ew_system_post_key(s, k, EW_KEY_UP);
        ew_system_post_key(s, k, EW_KEY_CLICK);
    } else if (strcmp(u->how, "long") == 0) {
        ew_system_post_key(s, k, EW_KEY_DOWN);
        ew_system_post_key(s, k, EW_KEY_LONG);
        ew_system_post_key(s, k, EW_KEY_UP);
    } else if (strcmp(u->how, "down") == 0) {
        ew_system_post_key(s, k, EW_KEY_DOWN);
    } else if (strcmp(u->how, "up") == 0) {
        ew_system_post_key(s, k, EW_KEY_UP);
    } else {
        return put_error(out, cap, "bad_args: how is click, long, down or up");
    }
    return put_input_ok(s, out, cap);
}

static size_t do_touch(ew_system *s, const uargs *u, uint8_t *out, size_t cap)
{
    static const char *const names[] = {"", "tap", "down", "move", "up"};      /* the contract's TouchKind */
    const weave_spec *sp = &s->node->cfg.board->scene;
    int kind = 0, i;

    for (i = 1; i <= 4; ++i) {
        if (strcmp(u->kind, names[i]) == 0) {
            kind = i;
        }
    }
    if (kind == 0) {
        return put_error(out, cap, "bad_args: kind is tap, down, move or up");
    }
    if (u->x < 0 || u->y < 0 || u->x >= sp->width || u->y >= sp->height) {
        return put_error(out, cap, "bad_args: x and y have to be on the screen (hello says how big it is)");
    }
    if (kind == 1) {                             /* a tap is what the panel makes of a finger: down, up, tap */
        ew_system_post_touch(s, 2, (int)u->x, (int)u->y);
        ew_system_post_touch(s, 4, (int)u->x, (int)u->y);
    }
    ew_system_post_touch(s, kind, (int)u->x, (int)u->y);
    return put_input_ok(s, out, cap);
}

/* ---- the transport task */

void ew_usb_free(ew_system *s)
{
    if (s->usb != NULL) {
        ew_free(s, s->usb->req[0]);
        ew_free(s, s->usb->req[1]);
        ew_free(s, s->usb->rep);
        ew_free(s, s->usb);
        s->usb = NULL;
    }
}

void ew_system_usb_close(ew_system *s)
{
    struct ew_usb *u = s->usb;
    int running;

    if (u == NULL) {
        return;
    }
    ew_lock(s);
    running = u->job == JOB_RUNNING;
    if (!running) {
        u->job = JOB_NONE;
    }
    ew_unlock(s);
    u->send.active = 0;
    u->have_last = 0;
    u->recv.req = NULL;
    if (!running) {                              /* a call that hangs in an app keeps its buffers until the line is opened again */
        ew_free(s, u->rep);
        ew_free(s, u->req[0]);
        ew_free(s, u->req[1]);
        u->rep = u->req[0] = u->req[1] = NULL;
        u->rep_cap = u->rep_len = 0u;
    }
}

int ew_system_usb_open(ew_system *s)
{
    struct ew_usb *u = s->usb;
    unsigned i;

    if (s->p.debug == NULL) {
        return -1;
    }
    if (u == NULL) {
        u = (struct ew_usb *)ew_alloc(s, sizeof(*u));
        if (u == NULL) {
            return -1;
        }
        memset(u, 0, sizeof(*u));
        ew_lock(s);
        s->usb = u;                              /* stays until the system layer goes: the ui task looks at it in every step */
        ew_unlock(s);
    }
    for (i = 0; i < 2u; ++i) {
        if (u->req[i] == NULL && (u->req[i] = (uint8_t *)ew_alloc(s, REQ_MAX)) == NULL) {
            return -1;
        }
    }
    ew_ud_rx_init(&u->recv, u->req[u->cur], REQ_MAX);
    u->send.active = 0;
    u->ack_len = 0u;
    u->have_last = 0;
    return 0;
}

static void answer_now(struct ew_usb *u, size_t n)
{
    u->now_len = n;
    u->last_now = 1;
    ew_ud_tx_begin(&u->send, u->last_id, u->now, n);
}

static int parse_call(const uint8_t *p, size_t n, call *c)
{
    ncbor_r r;
    uint64_t pairs, i;
    unsigned k;

    memset(c, 0, sizeof(*c));
    ncbor_r_init(&r, p, n);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *key, *v;
        size_t kl, vl;

        if (ncbor_r_text(&r, &key, &kl) != 0) {
            return -1;
        }
        if (text_eq(key, kl, "k") || text_eq(key, kl, "m")) {
            char *dst = key[0] == 'k' ? c->kind : c->method;

            if (ncbor_r_text(&r, &v, &vl) != 0 || vl >= sizeof(c->kind)) {
                return -1;
            }
            memcpy(dst, v, vl);
            dst[vl] = '\0';
        } else {
            const size_t at = r.pos;

            if (ncbor_r_skip(&r) != 0) {
                return -1;
            }
            if (text_eq(key, kl, "a")) {
                c->args = p + at;
                c->args_len = r.pos - at;
            }
        }
    }
    for (k = 0; k < sizeof(CALLS) / sizeof(CALLS[0]); ++k) {
        if (strcmp(CALLS[k].kind, c->kind) == 0 && strcmp(CALLS[k].method, c->method) == 0) {
            c->via = CALLS[k].via;
            return 0;
        }
    }
    return 1;
}

static void take_request(ew_system *s, struct ew_usb *u)
{
    call c;
    uargs a;
    int rc, busy;
    char err[96];

    if (u->have_last && u->recv.id == u->last_id) {                    /* asked again: a line of the reply was lost */
        ew_lock(s);
        busy = u->job == JOB_QUEUED || u->job == JOB_RUNNING;
        ew_unlock(s);
        if (u->last_now) {
            ew_ud_tx_begin(&u->send, u->last_id, u->now, u->now_len);
        } else if (!busy) {
            ew_ud_tx_begin(&u->send, u->last_id, u->rep, u->rep_len);
        }
        return;
    }
    u->last_id = u->recv.id;
    u->have_last = 1;
    u->send.active = 0;
    rc = parse_call(u->recv.req, u->recv.req_len, &c);
    if (rc != 0) {
        snprintf(err, sizeof(err), rc < 0 ? "bad_request" : "not_allowed: %s.%s is not one of the calls over USB", c.kind, c.method);
        answer_now(u, put_error(u->now, sizeof(u->now), err));
        return;
    }
    if (c.via == VIA_USB && (strcmp(c.method, "key") == 0 || strcmp(c.method, "touch") == 0)) {
        if (parse_uargs(c.args, c.args_len, &a) != 0) {
            answer_now(u, put_error(u->now, sizeof(u->now), "bad_args"));
        } else {
            answer_now(u, c.method[0] == 'k' ? do_key(s, &a, u->now, sizeof(u->now)) : do_touch(s, &a, u->now, sizeof(u->now)));
        }
        return;
    }
    ew_lock(s);
    busy = u->job == JOB_RUNNING;
    if (!busy) {                                 /* one that still waits was given up by whoever asked */
        u->c = c;
        u->job_id = u->recv.id;
        u->job = JOB_QUEUED;
    }
    ew_unlock(s);
    if (busy) {
        answer_now(u, put_error(u->now, sizeof(u->now), "busy: the device is still doing the call before this one (the HOME key stops an app that hangs)"));
        return;
    }
    u->last_now = 0;
    u->cur ^= 1u;                                /* the arguments stay where they are until the call is done */
    u->recv.req = u->req[u->cur];
    if (s->p.wake != NULL) {
        s->p.wake(s->p.ctx);
    }
}

void ew_system_usb_rx(ew_system *s, const uint8_t *data, size_t n)
{
    struct ew_usb *u = s->usb;
    size_t i;

    if (u == NULL || u->recv.req == NULL || !allowed(s)) {
        return;
    }
    for (i = 0; i < n; ++i) {
        const int rc = ew_ud_feed(&u->recv, data[i]);

        if (rc == EW_UD_NONE) {
            continue;
        }
        if (rc == EW_UD_BAD) {
            u->ack_len = ew_ud_ack(u->ack, sizeof(u->ack), 0u, 0u, 0);
            continue;
        }
        u->ack_len = ew_ud_ack(u->ack, sizeof(u->ack), u->recv.id, u->recv.seq - 1u, 1);
        if (rc == EW_UD_DONE) {
            take_request(s, u);
        }
    }
}

size_t ew_system_usb_tx(ew_system *s, char *line, size_t cap)
{
    struct ew_usb *u = s->usb;
    int done;

    if (u == NULL || !allowed(s)) {
        return 0u;
    }
    if (u->ack_len > 0u && u->ack_len <= cap) {
        const size_t n = u->ack_len;

        memcpy(line, u->ack, n);
        u->ack_len = 0u;
        return n;
    }
    ew_lock(s);
    done = u->job == JOB_DONE;
    if (done) {
        u->job = JOB_NONE;
    }
    ew_unlock(s);
    if (done && u->have_last && !u->last_now && u->job_id == u->last_id) {
        if (u->rep_len > 0u) {
            ew_ud_tx_begin(&u->send, u->job_id, u->rep, u->rep_len);
        } else {
            answer_now(u, put_error(u->now, sizeof(u->now), "no_memory: the device has no room for the reply"));
        }
    }
    return ew_ud_tx_next(&u->send, line, cap);
}

/* ---- the ui task */

static const char *cap_id_of(const ew_system *s, const char *kind)
{
    const node_board *b = s->node->cfg.board;
    unsigned i;

    for (i = 0; i < b->ncaps; ++i) {
        if (strcmp(b->caps[i].kind, kind) == 0) {
            return b->caps[i].id;
        }
    }
    return NULL;
}

static void put_hello(ew_system *s, ncbor_w *w)
{
    const weave_spec *sp = &s->node->cfg.board->scene;
    const int nkeys = s->p.debug->key_names != NULL ? s->p.shell->keys.nkeys : 0;
    char id[17];
    ew_system_info in;
    ew_status st;
    int i;

    ew_system_info_get(s, &in);
    memset(&st, 0, sizeof(st));
    if (s->p.status != NULL) {
        s->p.status(s->p.ctx, &st);
    }
    snprintf(id, sizeof(id), "%08lx%08lx", (unsigned long)(s->node->node_id >> 32), (unsigned long)(s->node->node_id & 0xffffffffu));
    ncbor_w_map(w, 15);
    ncbor_w_text(w, "protocol");
    ncbor_w_uint(w, 1u);
    ncbor_w_text(w, "name");
    ncbor_w_text(w, s->node->cfg.name);
    ncbor_w_text(w, "node_id");
    ncbor_w_text(w, id);
    ncbor_w_text(w, "boot_id");
    ncbor_w_text(w, s->node->boot_id);
    ncbor_w_text(w, "version");
    ncbor_w_text(w, s->node->cfg.fw_version != NULL ? s->node->cfg.fw_version : "unknown");
    ncbor_w_text(w, "uptime_ms");
    ncbor_w_uint(w, (uint32_t)(s->p.now_ms(s->p.ctx) - s->boot_ms));
    ncbor_w_text(w, "width");
    ncbor_w_int(w, sp->width);
    ncbor_w_text(w, "height");
    ncbor_w_int(w, sp->height);
    ncbor_w_text(w, "keys");
    ncbor_w_array(w, (uint64_t)nkeys);
    for (i = 0; i < nkeys; ++i) {
        ncbor_w_text(w, s->p.debug->key_names[i]);
    }
    ncbor_w_text(w, "locked");
    ncbor_w_bool(w, in.standby);
    ncbor_w_text(w, "foreground");
    ncbor_w_text(w, in.fg_id);
    ncbor_w_text(w, "overlay");
    ncbor_w_text(w, in.overlay_id);
    ncbor_w_text(w, "notice");
    ncbor_w_text(w, in.notice);
    ncbor_w_text(w, "wifi");
    ncbor_w_bool(w, st.wifi != 0);
    ncbor_w_text(w, "hub");
    ncbor_w_bool(w, in.hub);
}

static size_t run_usb(ew_system *s, struct ew_usb *u, const call *c, uint8_t *out, size_t cap)
{
    ncbor_w w;
    uargs a;

    ncbor_w_init(&w, out, cap);
    if (strcmp(c->method, "hello") == 0) {
        put_hello(s, &w);
        return w.overflow ? 0u : w.len;
    }
    if (parse_uargs(c->args, c->args_len, &a) != 0) {
        return put_error(out, cap, "bad_args");
    }
    if (strcmp(c->method, "lock") == 0) {
        ew_system_request_lock(s);
    } else if (strcmp(c->method, "unlock") == 0) {
        ew_system_power_wake(s);
    } else {
        u->act_at = s->p.now_ms(s->p.ctx) + ACT_DELAY_MS;
        if (strcmp(c->method, "restart") == 0) {
            if (s->node->plat.restart == NULL) {
                return put_error(out, cap, "not_supported: this device cannot restart itself");
            }
            u->act = ACT_RESTART;
        } else if (strcmp(c->method, "off") == 0) {
            u->act = ACT_OFF;
        } else {
            if (s->p.debug->nap == NULL) {
                return put_error(out, cap, "not_supported: this device does not sleep");
            }
            if (a.seconds < 10 || a.seconds > 3600) {
                return put_error(out, cap, "bad_args: seconds is 10 to 3600");
            }
            u->act = ACT_NAP;
            u->act_arg = (int)a.seconds;
        }
    }
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    return w.len;
}

/* sys.apps.launch and stop, done here and not at the end of an app's turn: there may be no app (a picture of the Hub is in front), and the caller wants to know what came of it. */
static size_t run_launch(ew_system *s, const call *c)
{
    char id[sizeof(s->pending_launch)];
    size_t n;
    ncbor_w w;
    int ok;

    if (s->standby) {
        return ew_result_error(s, "locked: unlock the device first");
    }
    n = ew_prov_apps(s, c->method, c->args, c->args_len);
    if (s->pending_launch[0] == '\0') {
        return n;                                /* refused: no such app, bad arguments */
    }
    snprintf(id, sizeof(id), "%s", s->pending_launch);
    s->pending_launch[0] = '\0';
    ew_overlay_close(s, "switch");
    ew_fg_launch(s, id, NULL);
    ok = strcmp(id, "~remote") == 0 ? s->fg_kind == EW_FG_REMOTE : (s->fg_def != NULL && strcmp(s->fg_def->id, id) == 0);
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, ok ? 2 : 3);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, ok);
    ncbor_w_text(&w, "foreground");
    ncbor_w_text(&w, s->fg_kind == EW_FG_REMOTE ? "~remote" : (s->fg_def != NULL ? s->fg_def->id : ""));
    if (!ok) {
        ncbor_w_text(&w, "error");
        ncbor_w_text(&w, s->notice[0] != '\0' ? s->notice : "the app ended at once");
    }
    return w.len;
}

/* Run the call; the result map is in rep from HEAD on. Returns its length, 0 = `err` says why there is none. */
static size_t run_call(ew_system *s, struct ew_usb *u, const char **err)
{
    const call *c = &u->c;
    uint8_t *out = u->rep + HEAD;
    const size_t cap = u->rep_cap - HEAD;
    size_t n = 0;

    *err = "result_too_large";
    switch (c->via) {
    case VIA_NODE: {
        const char *id = cap_id_of(s, c->kind);

        if (id == NULL) {
            *err = "not_supported: this device does not have it";
            return 0u;
        }
        return node_local_call(s->node, id, c->method, c->args, c->args_len, out, cap, &n) == 0 ? n : 0u;
    }
    case VIA_USB:
        return run_usb(s, u, c, out, cap);
    case VIA_INSTALL:
        if (ew_install_call(s, c->method, c->args, c->args_len, out, cap, &n) != 0) {
            *err = "not_supported: this device installs no apps";
            return 0u;
        }
        return n;
    case VIA_STATUS:
        n = ew_prov_status(s, c->method, c->args, c->args_len);
        break;
    case VIA_SETTINGS:
        n = ew_prov_settings(s, c->method, c->args, c->args_len);
        break;
    default:
        n = strcmp(c->method, "list") == 0 ? ew_prov_apps(s, c->method, c->args, c->args_len) : run_launch(s, c);
        break;
    }
    if (n > cap) {
        return 0u;
    }
    memcpy(out, s->outbuf, n);
    return n;
}

static void run_job(ew_system *s, struct ew_usb *u)
{
    const weave_spec *sp = &s->node->cfg.board->scene;
    const int picture = strcmp(u->c.method, "snapshot") == 0;
    const size_t need = picture ? (size_t)sp->width * (size_t)sp->height + 2048u : HEAD + EW_OUT_MAX;
    const char *err = "no_memory";
    size_t n = 0;

    if (u->rep_cap != need) {                    /* a picture is big: its room does not stay */
        ew_free(s, u->rep);
        u->rep = (uint8_t *)ew_alloc(s, need);
        u->rep_cap = u->rep != NULL ? need : 0u;
    }
    if (u->rep != NULL) {
        (void)ew_usb_set_calling(s, 1);
        n = run_call(s, u, &err);
        (void)ew_usb_set_calling(s, 0);
    }
    if (n > 0u) {
        put_head(u->rep);
        u->rep_len = HEAD + n;
    } else {
        u->rep_len = u->rep != NULL ? put_error(u->rep, u->rep_cap, err) : 0u;
    }
    if (u->c.via == VIA_SETTINGS) {
        ew_fg_after_turn(s);                     /* what a setting changes on the screen, as after the settings app's own turn */
    }
}

static void do_act(ew_system *s, struct ew_usb *u)
{
    static const char who[] = "USB";
    const int act = u->act;

    u->act = ACT_NONE;
    if (act == ACT_RESTART) {
        ew_logf(s, "usb debug: restart asked over the cable");
        node_present_finish(s->node);
        (void)node_persist_flush(s->node);
        s->node->plat.restart(s->node->plat.ctx);            /* does not return on a device */
    } else if (act == ACT_OFF) {
        uint8_t args[48];
        size_t n = 0;
        const char *id = cap_id_of(s, "sys.debug");
        ncbor_w w;

        ncbor_w_init(&w, args, sizeof(args));
        ncbor_w_map(&w, 2);
        ncbor_w_text(&w, "by");
        ncbor_w_text(&w, who);
        ncbor_w_text(&w, "from");
        ncbor_w_text(&w, "cli");
        if (id != NULL) {
            (void)node_local_call(s->node, id, "disable", args, w.len, s->outbuf, EW_OUT_MAX, &n);
        }
    } else if (act == ACT_NAP && s->p.debug->nap(s->p.ctx, u->act_arg) == 0) {
        ew_system_request_lock(s);
    }
}

void ew_usb_step(ew_system *s)
{
    struct ew_usb *u;
    int run;

    ew_lock(s);
    u = s->usb;
    run = u != NULL && u->job == JOB_QUEUED;
    if (run) {
        u->job = JOB_RUNNING;
    }
    ew_unlock(s);
    if (u == NULL) {
        return;
    }
    if (run) {
        if (allowed(s)) {
            run_job(s, u);
        } else {
            u->rep_len = 0u;                     /* closed while it waited: nothing is done and nothing is said */
        }
        ew_lock(s);
        u->job = JOB_DONE;
        ew_unlock(s);
    }
    if (u->act != ACT_NONE && (int32_t)(s->p.now_ms(s->p.ctx) - u->act_at) >= 0) {
        do_act(s, u);
    }
}

int ew_usb_wait_ms(ew_system *s)
{
    int w = -1;

    ew_lock(s);
    if (s->usb != NULL) {
        if (s->usb->job == JOB_QUEUED) {
            w = 0;
        } else if (s->usb->act != ACT_NONE) {
            const int32_t d = (int32_t)(s->usb->act_at - s->p.now_ms(s->p.ctx));
            w = d < 0 ? 0 : (int)d;
        }
    }
    ew_unlock(s);
    return w;
}
