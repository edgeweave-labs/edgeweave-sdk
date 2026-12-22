/* One net.http request through the host (borrow_net.h). See there for the layers and docs/reference/borrow-http-auth.md for the proof. */
#include "borrow_net.h"

#include <stdio.h>
#include <string.h>

#include <bl_driver.h>
#include <bl_http_client.h>
#include <borrowlink/http.h>

#include "node_sha256.h"

#define LABEL "edgeweave-http-v1"
#define PROBE_URL "http://edgeweave.invalid/"
#define SESSIONS_MAX 3u                 /* a probe, the real request, one retry after a stale nonce */
#define SLICE_MS 200                    /* how long one recv waits: the cancel flag and the deadline are looked at between slices */
#define HEAD_EXTRA 2048u                /* room in the receive head buffer: 4 + EW_BORROW_RESP_HEADERS_MAX */
#define AUTH_LINE_MAX 480u              /* "Proxy-Authorization: EdgeWeave " + the parameters (about 170) + ", proof=\"<64>\"" */

typedef struct {
    int kind;                           /* X_* */
    uint8_t reason;                     /* peer's RESET reason when kind == X_RESET */
    int status;                         /* the HTTP status of a complete response */
    int truncated;
    int has_nonce;
    uint8_t nonce[16];
} outcome;
_Static_assert(EW_BORROW_RECORD(0) == BORROWLINK_BINDING_HEADER_SIZE + BORROWLINK_FRAME_HEADER_SIZE, "borrow_net.h says how much a record is larger than its payload");

enum { X_DONE = 0, X_RESET, X_NO_LINK, X_LINK_LOST, X_TIMEOUT, X_CANCEL, X_BAD_REQUEST, X_NO_MEMORY, X_PROTOCOL };

typedef struct {
    const ew_borrow_cfg *cfg;
    const ew_borrow_env *env;
    const ew_http_req *rq;
    bl_driver drv;
    bl_http_rx hrx;
    /* buffers */
    uint8_t *b_tx, *b_wire, *b_rx, *b_in, *head, *scratch, *hblock;
    size_t b_tx_n, b_wire_n, b_rx_n, b_in_n, head_n, scratch_n, hblock_cap;
    /* what to send */
    int probe;
    const uint8_t *rest;                /* the app's headers in CRLF form (the part after the first line) */
    size_t rest_len;
    const uint8_t *nonce;               /* for a real request */
    /* progress */
    int opened;
    int sent;
    int finished;                       /* the driver's on_end fired */
    uint8_t end_type;
    uint8_t end_reason;
    uint8_t end_local;
    uint64_t hub_id;
    int send_failed;
    bl_result send_result;
    /* the answer */
    int got_head;
    int status;
    char hdrs[512];
    size_t hl;
    int truncated;
    int has_next;
    uint8_t next[16];
    uint8_t *ans;
    size_t ans_cap, ans_len;
} xch;

static void *mem(const ew_borrow_env *e, size_t n)
{
    return e->alloc(e->ctx, NULL, n);
}

static void unmem(const ew_borrow_env *e, void *p)
{
    if (p != NULL) {
        (void)e->alloc(e->ctx, p, 0);
    }
}

static void put_u16(uint8_t *o, uint16_t v)
{
    o[0] = (uint8_t)(v >> 8);
    o[1] = (uint8_t)v;
}

static void put_u64(uint8_t *o, uint64_t v)
{
    int i;
    for (i = 0; i < 8; ++i) {
        o[i] = (uint8_t)(v >> (56 - 8 * i));
    }
}

static void hex(char *out, const uint8_t *b, size_t n)
{
    static const char d[] = "0123456789abcdef";
    size_t i;
    for (i = 0; i < n; ++i) {
        out[2 * i] = d[b[i] >> 4];
        out[2 * i + 1] = d[b[i] & 15u];
    }
    out[2 * n] = '\0';
}

static int hexval(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : (c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1);
}

static int ieq(const char *a, size_t an, const char *b)
{
    size_t i;
    if (strlen(b) != an) {
        return 0;
    }
    for (i = 0; i < an; ++i) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') {
            x = (char)(x + 32);
        }
        if (y >= 'A' && y <= 'Z') {
            y = (char)(y + 32);
        }
        if (x != y) {
            return 0;
        }
    }
    return 1;
}

/* ---- the proof (docs/reference/borrow-http-auth.md) */

int ew_borrow_proof(const ew_borrow_env *env, const uint8_t *key, size_t key_len, uint64_t node_id, uint64_t hub_id, const char *params, uint8_t method, const char *url, size_t url_len,
                    const uint8_t *rest, size_t rest_len, const uint8_t *body, size_t body_len, uint8_t out[32])
{
    const size_t llen = sizeof(LABEL) - 1u, plen = strlen(params);
    const size_t total = llen + 16u + 2u + plen + 1u + 2u + url_len + 32u + 32u;
    uint8_t *m = (uint8_t *)mem(env, total);
    size_t o = 0;

    if (m == NULL) {
        return -1;
    }
    memcpy(m, LABEL, llen);
    o = llen;
    put_u64(m + o, node_id);
    put_u64(m + o + 8, hub_id);
    o += 16;
    put_u16(m + o, (uint16_t)plen);
    o += 2;
    memcpy(m + o, params, plen);
    o += plen;
    m[o++] = method;
    put_u16(m + o, (uint16_t)url_len);
    o += 2;
    memcpy(m + o, url, url_len);
    o += url_len;
    node_sha256_oneshot(rest != NULL ? rest : (const uint8_t *)"", rest_len, m + o);
    o += 32;
    node_sha256_oneshot(body != NULL ? body : (const uint8_t *)"", body_len, m + o);
    o += 32;
    node_hmac_sha256(key, key_len, m, o, out);
    memset(m, 0, total);
    unmem(env, m);
    return 0;
}

/* ---- the request */

/* The app's headers ("Name: value" lines separated by \n) in the form the profile wants: CRLF between lines, none after the last, no empty lines, and never a
 * Proxy-Authorization of the app's own (the proof is the system's). Writes into out (capacity cap); returns the length, or -1 when it does not fit. */
static long headers_crlf(const char *in, uint8_t *out, size_t cap)
{
    size_t o = 0;
    const char *p = in;

    while (p != NULL && *p != '\0') {
        const char *e = p;
        size_t n;

        while (*e != '\0' && *e != '\n') {
            ++e;
        }
        n = (size_t)(e - p);
        if (n > 0 && p[n - 1] == '\r') {
            --n;
        }
        if (n > 0) {
            const char *colon = (const char *)memchr(p, ':', n);
            if (colon == NULL || !ieq(p, (size_t)(colon - p), "Proxy-Authorization")) {
                if (o + n + 2u > cap) {
                    return -1;
                }
                if (o > 0) {
                    out[o++] = '\r';
                    out[o++] = '\n';
                }
                memcpy(out + o, p, n);
                o += n;
            }
        }
        p = *e == '\n' ? e + 1 : e;
    }
    return (long)o;
}

static uint8_t method_code(const char *m)
{
    static const char *const names[] = {"GET", "POST", "PUT", "PATCH", "DELETE", "HEAD", "OPTIONS"};
    unsigned i;
    for (i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (strcmp(m, names[i]) == 0) {
            return (uint8_t)(i + 1u);
        }
    }
    return 0;
}

/* Builds the header block and sends the request (the session is open: x->hub_id is known). Returns 0, or an X_* kind. */
static int send_request(xch *x)
{
    const ew_http_req *rq = x->rq;
    char line[AUTH_LINE_MAX + 1u];
    char params[AUTH_LINE_MAX];
    char nhex[33];
    uint8_t proof[32];
    char phex[65];
    const char *url = x->probe ? PROBE_URL : rq->url;
    const size_t url_len = strlen(url);
    const uint8_t *body = x->probe ? NULL : rq->body;
    const size_t body_len = x->probe ? 0u : rq->body_len;
    uint8_t method = x->probe ? 7u : method_code(rq->method);
    size_t hn;
    bl_http_limits lim;
    bl_result r;

    if (method == 0) {
        return X_BAD_REQUEST;
    }
    if (x->probe) {
        snprintf(line, sizeof(line), "Proxy-Authorization: EdgeWeave node=\"%s\"", x->cfg->node_name);
        hn = strlen(line);
    } else {
        const unsigned timeout_s = rq->timeout_ms / 1000u > 0 ? (unsigned)(rq->timeout_ms / 1000u) : 1u;
        int n;

        hex(nhex, x->nonce, 16);
        n = snprintf(params, sizeof(params), "node=\"%s\", app=\"%s\", net=\"auto\", max=\"%u\", timeout=\"%u\", nonce=\"%s\"", x->cfg->node_name, rq->app != NULL ? rq->app : "", (unsigned)rq->max_bytes,
                     timeout_s, nhex);
        if (n < 0 || (size_t)n >= sizeof(params) || rq->app == NULL || rq->app[0] == '\0') {
            return X_BAD_REQUEST;
        }
        if (ew_borrow_proof(x->env, x->cfg->key, x->cfg->key_len, x->cfg->node_id, x->hub_id, params, method, url, url_len, x->rest, x->rest_len, body, body_len, proof) != 0) {
            return X_NO_MEMORY;
        }
        hex(phex, proof, 32);
        n = snprintf(line, sizeof(line), "Proxy-Authorization: EdgeWeave %s, proof=\"%s\"", params, phex);
        if (n < 0 || (size_t)n >= sizeof(line)) {
            return X_BAD_REQUEST;
        }
        hn = (size_t)n;
    }
    if (hn + (x->probe ? 0u : (x->rest_len > 0 ? 2u + x->rest_len : 0u)) > x->hblock_cap) {
        return X_BAD_REQUEST;
    }
    memcpy(x->hblock, line, hn);
    if (!x->probe && x->rest_len > 0) {
        x->hblock[hn++] = '\r';
        x->hblock[hn++] = '\n';
        memcpy(x->hblock + hn, x->rest, x->rest_len);
        hn += x->rest_len;
    }
    lim.max_url = 512u;
    lim.max_headers = x->hblock_cap;
    lim.max_body = EW_HTTP_BODY_MAX;
    r = bl_http_client_send(&x->drv, method, url, url_len, (const char *)x->hblock, hn, body, body_len, &lim, x->scratch, x->scratch_n);
    memset(line, 0, sizeof(line));
    memset(params, 0, sizeof(params));
    if (r == BL_ERROR_MALFORMED || r == BL_ERROR_LIMIT_EXCEEDED) {
        return X_BAD_REQUEST;
    }
    if (r != BL_OK) {
        x->send_result = r;
        return X_LINK_LOST;
    }
    return 0;
}

/* ---- the response */

static void note_header(xch *x, const char *name, size_t nl, const char *value, size_t vl)
{
    static const char *const keep[] = {"Content-Type", "Content-Length", "ETag", "Last-Modified"};
    unsigned i;

    if (ieq(name, nl, "Proxy-Authenticate") || ieq(name, nl, "Proxy-Authentication-Info")) {
        const char *key = ieq(name, nl, "Proxy-Authenticate") ? "nonce=\"" : "nextnonce=\"";
        const size_t kl = strlen(key);
        size_t k;

        for (k = 0; k + kl + 33u <= vl; ++k) {
            if (memcmp(value + k, key, kl) == 0 && value[k + kl + 32u] == '"') {
                uint8_t b[16];
                int ok = 1, j;
                for (j = 0; j < 16 && ok; ++j) {
                    const int hi = hexval(value[k + kl + 2 * (size_t)j]), lo = hexval(value[k + kl + 2 * (size_t)j + 1]);
                    if (hi < 0 || lo < 0) {
                        ok = 0;
                    } else {
                        b[j] = (uint8_t)(hi * 16 + lo);
                    }
                }
                if (ok) {
                    memcpy(x->next, b, 16);
                    x->has_next = 1;
                }
                break;
            }
        }
        return;
    }
    if (ieq(name, nl, "EdgeWeave-Truncated")) {
        x->truncated = vl > 0 && value[0] != '0';
        return;
    }
    for (i = 0; i < sizeof(keep) / sizeof(keep[0]); ++i) {
        if (ieq(name, nl, keep[i])) {
            const int n = snprintf(x->hdrs + x->hl, sizeof(x->hdrs) - x->hl, "%s%.*s: %.*s", x->hl > 0 ? "\n" : "", (int)nl, name, (int)vl, value);
            if (n > 0 && x->hl + (size_t)n < sizeof(x->hdrs)) {
                x->hl += (size_t)n;
            } else {
                x->hdrs[x->hl] = '\0';
            }
            return;
        }
    }
}

static void note_headers(xch *x, const char *h, size_t n)
{
    size_t pos = 0;

    while (pos < n) {
        size_t e = pos;
        const char *colon;

        while (e < n && h[e] != '\r' && h[e] != '\n') {
            ++e;
        }
        colon = (const char *)memchr(h + pos, ':', e - pos);
        if (colon != NULL) {
            const char *v = colon + 1;
            size_t vl = (size_t)(h + e - v);
            while (vl > 0 && *v == ' ') {
                ++v;
                --vl;
            }
            note_header(x, h + pos, (size_t)(colon - (h + pos)), v, vl);
        }
        pos = e;
        while (pos < n && (h[pos] == '\r' || h[pos] == '\n')) {
            ++pos;
        }
    }
}

static void on_event(void *ctx, const bl_http_event *ev)
{
    xch *x = (xch *)ctx;

    if (ev->kind == BL_HTTP_EV_HEAD) {
        x->got_head = 1;
        x->status = ev->response.status;
        note_headers(x, ev->response.headers, ev->response.headers_len);
    } else if (ev->kind == BL_HTTP_EV_BODY) {
        const size_t room = x->ans_cap - x->ans_len;
        const size_t take = ev->size < room ? ev->size : room;

        if (x->ans != NULL && take > 0) {
            memcpy(x->ans + x->ans_len, ev->data, take);
        }
        x->ans_len += take;
        if (take < ev->size) {
            x->truncated = 1;
        }
    }
}

/* ---- the driver's hooks */

static int d_send(void *ctx, const uint8_t *b, size_t n)
{
    xch *x = (xch *)ctx;
    return x->cfg->link->send(x->cfg->link->ctx, b, n);
}

static void d_on_open(void *ctx, const bl_action *a)
{
    xch *x = (xch *)ctx;
    x->opened = 1;
    x->hub_id = a->peer_node_id;
}

static uint8_t d_on_data(void *ctx, const uint8_t *data, size_t size, int end_message, int end_stream)
{
    xch *x = (xch *)ctx;
    (void)end_message;
    return bl_http_client_feed(&x->drv, &x->hrx, data, size, end_stream, on_event, x);
}

static void d_on_end(void *ctx, const bl_action *a)
{
    xch *x = (xch *)ctx;
    x->finished = 1;
    x->end_type = a->type;
    x->end_reason = a->reset_reason;
    x->end_local = a->local;
}

/* ---- one session */

static int cancelled(const ew_http_req *rq)
{
    return rq->cancel != NULL && *rq->cancel != 0;
}

static int past(const ew_borrow_env *env, uint32_t deadline)
{
    return (int32_t)(env->now_ms(env->ctx) - deadline) >= 0;
}

static void release(xch *x)
{
    unmem(x->env, x->b_tx);
    unmem(x->env, x->b_wire);
    unmem(x->env, x->b_rx);
    unmem(x->env, x->b_in);
    unmem(x->env, x->head);
    unmem(x->env, x->scratch);
    unmem(x->env, x->hblock);
    x->b_tx = x->b_wire = x->b_rx = x->b_in = x->head = x->scratch = x->hblock = NULL;
}

/* One HELLO-to-end exchange. probe: the smallest request that earns a nonce; else the real request with `nonce`. A real answer's headers, body and flags go into rs. */
static outcome session(const ew_borrow_cfg *cfg, const ew_borrow_env *env, const ew_http_req *rq, int probe, const uint8_t *nonce, const uint8_t *rest, size_t rest_len, uint8_t *body_buf,
                       ew_http_resp *rs, uint32_t deadline)
{
    outcome o;
    xch x;
    bl_driver_config dc;
    bl_driver_ops ops;
    bl_http_limits rl;
    uint16_t xid, frame;
    uint8_t rnd[2];
    int early = -1;              /* an X_* decided inside the loop (cancel, deadline, a request that cannot be sent) */
    int lost = 0;                /* the link failed or was closed under us */

    memset(&o, 0, sizeof(o));
    memset(&x, 0, sizeof(x));
    x.cfg = cfg;
    x.env = env;
    x.rq = rq;
    x.probe = probe;
    x.rest = rest;
    x.rest_len = rest_len;
    x.nonce = nonce;
    x.ans = probe ? NULL : body_buf;
    x.ans_cap = probe ? 0u : rq->max_bytes;

    if (cfg->link->open(cfg->link->ctx, rq->cancel) != 0) {
        o.kind = cancelled(rq) ? X_CANCEL : X_NO_LINK;
        cfg->link->close(cfg->link->ctx);
        return o;
    }
    frame = cfg->link->max_frame(cfg->link->ctx);
    if (frame < 14u) {
        o.kind = X_NO_LINK;
        cfg->link->close(cfg->link->ctx);
        return o;
    }
    if (frame > EW_BORROW_MAX_RX_MAX) {
        frame = (uint16_t)EW_BORROW_MAX_RX_MAX;
    }
    x.b_tx_n = (size_t)frame + 3u;
    x.b_wire_n = x.b_tx_n + 3u;
    x.b_rx_n = (size_t)frame + 3u;
    x.b_in_n = EW_BORROW_RECORD(frame);
    x.head_n = BORROWLINK_HTTP_RESPONSE_FIXED_SIZE + EW_BORROW_RESP_HEADERS_MAX;
    x.hblock_cap = 1024u + 2u + AUTH_LINE_MAX;
    x.scratch_n = BORROWLINK_HTTP_REQUEST_FIXED_SIZE + 512u + x.hblock_cap;
    x.b_tx = (uint8_t *)mem(env, x.b_tx_n);
    x.b_wire = (uint8_t *)mem(env, x.b_wire_n);
    x.b_rx = (uint8_t *)mem(env, x.b_rx_n);
    x.b_in = (uint8_t *)mem(env, x.b_in_n);
    x.head = (uint8_t *)mem(env, x.head_n);
    x.scratch = (uint8_t *)mem(env, x.scratch_n);
    x.hblock = (uint8_t *)mem(env, x.hblock_cap);
    if (x.b_tx == NULL || x.b_wire == NULL || x.b_rx == NULL || x.b_in == NULL || x.head == NULL || x.scratch == NULL || x.hblock == NULL) {
        release(&x);
        o.kind = X_NO_MEMORY;
        cfg->link->close(cfg->link->ctx);
        return o;
    }
    memset(&dc, 0, sizeof(dc));
    dc.session.role = BL_ROLE_INITIATOR;
    dc.session.profile = BORROWLINK_PROFILE_HTTP;
    dc.session.delivery = BORROWLINK_DELIVERY_RELIABLE;
    dc.session.node_id = cfg->node_id;
    dc.session.max_rx_payload = frame;
    dc.session.handshake_timeout_ms = 8000u;
    dc.tx_buf = x.b_tx;
    dc.tx_buf_size = x.b_tx_n;
    dc.wire_buf = x.b_wire;
    dc.wire_buf_size = x.b_wire_n;
    dc.rx_buf = x.b_rx;
    dc.rx_buf_size = x.b_rx_n;
    memset(&ops, 0, sizeof(ops));
    ops.send = d_send;
    ops.on_open = d_on_open;
    ops.on_data = d_on_data;
    ops.on_end = d_on_end;
    rl.max_url = 0;
    rl.max_headers = EW_BORROW_RESP_HEADERS_MAX;
    rl.max_body = probe ? 256u : rq->max_bytes;     /* a probe's answer is a 407 with no body (what it carries is dropped); the real one is as large as the app asked: the Hub truncates to max itself, so one more byte is the Hub's fault */
    if (bl_driver_init(&x.drv, &dc, &ops, &x) != BL_OK || bl_http_rx_init(&x.hrx, 0, x.head, x.head_n, &rl) != BL_OK) {
        release(&x);
        o.kind = X_PROTOCOL;
        cfg->link->close(cfg->link->ctx);
        return o;
    }
    if (cfg->link->random(cfg->link->ctx, rnd, sizeof(rnd)) != 0) {
        rnd[0] = (uint8_t)env->now_ms(env->ctx);
        rnd[1] = 0x5a;
    }
    xid = (uint16_t)(((unsigned)rnd[0] << 8) | rnd[1]);
    if (xid == 0) {
        xid = 1;
    }
    (void)bl_driver_start(&x.drv, xid, env->now_ms(env->ctx));

    for (;;) {
        int n;

        if (x.opened && !x.sent) {
            const int sr = send_request(&x);
            x.sent = 1;
            if (sr != 0) {
                early = sr;
                if (sr == X_BAD_REQUEST || sr == X_NO_MEMORY) {
                    (void)bl_driver_reset(&x.drv, BORROWLINK_RESET_REJECTED);
                }
                break;
            }
        }
        if (x.finished) {
            break;
        }
        if (cancelled(rq)) {
            early = X_CANCEL;
            (void)bl_driver_reset(&x.drv, BORROWLINK_RESET_REJECTED);     /* "the initiator will not go on": BorrowLink has no cancel, the Host just needs the session over */
            break;
        }
        if (past(env, deadline)) {
            early = X_TIMEOUT;
            (void)bl_driver_reset(&x.drv, BORROWLINK_RESET_REJECTED);
            break;
        }
        n = cfg->link->recv(cfg->link->ctx, x.b_in, x.b_in_n, SLICE_MS);
        if (n == EW_BORROW_RECV_TIMEOUT) {
            (void)bl_driver_tick(&x.drv, env->now_ms(env->ctx));
            continue;
        }
        if (n == 0) {
            (void)bl_driver_link_closed(&x.drv);
            lost = !x.finished;
            break;
        }
        if (n < 0) {
            (void)bl_driver_link_lost(&x.drv);
            lost = 1;
            break;
        }
        (void)bl_driver_feed(&x.drv, x.b_in, (size_t)n);     /* a protocol fault becomes a RESET and an on_end inside the driver; the parser says what it was */
        (void)bl_driver_tick(&x.drv, env->now_ms(env->ctx));
    }

    if (early >= 0) {
        o.kind = early;
    } else if (x.finished && x.end_type == BL_ACT_SESSION_RESET) {
        o.kind = X_RESET;
        o.reason = x.end_reason;
        if (x.end_local && x.end_reason != BORROWLINK_RESET_LIMIT_EXCEEDED) {
            o.kind = X_PROTOCOL;                       /* we ended it ourselves for a malformed answer */
        }
    } else if (x.finished) {
        /* both directions closed: a complete answer only when the parser reached the end of the stream without a fault (a refusal in the final frame ends the session normally) */
        o.kind = x.hrx.ended && !x.hrx.failed && x.got_head ? X_DONE : X_PROTOCOL;
        if (x.hrx.failed == BL_ERROR_LIMIT_EXCEEDED) {      /* a limit, not garbage: the answer was larger than the call allows */
            o.kind = X_RESET;
            o.reason = BORROWLINK_RESET_LIMIT_EXCEEDED;
        }
    } else {
        o.kind = lost ? X_LINK_LOST : X_PROTOCOL;
    }
    o.status = x.status;
    o.truncated = x.truncated;
    o.has_nonce = x.has_next;
    memcpy(o.nonce, x.next, 16);
    if (!probe && o.kind == X_DONE) {
        rs->status = x.status;
        rs->body_len = x.ans_len;
        rs->truncated = x.truncated;
        snprintf(rs->headers, sizeof(rs->headers), "%s", x.hdrs);
    }
    cfg->link->close(cfg->link->ctx);
    release(&x);
    return o;
}

/* ---- the call */

static void fail(ew_http_resp *rs, const char *msg)
{
    snprintf(rs->err, sizeof(rs->err), "%s", msg);
}

static void fail_outcome(const outcome *o, const ew_http_req *rq, ew_http_resp *rs)
{
    char m[48];

    switch (o->kind) {
    case X_CANCEL:
        fail(rs, "cancelled: the home key was pressed");
        return;
    case X_TIMEOUT:
        snprintf(m, sizeof(m), "timeout: no answer in %u s", (unsigned)(rq->timeout_ms / 1000u));
        fail(rs, m);
        return;
    case X_NO_LINK:
        fail(rs, "offline: no host in reach");
        return;
    case X_NO_MEMORY:
        fail(rs, "busy: out of memory");
        return;
    case X_BAD_REQUEST:
        fail(rs, "bad_args: the host cannot take this request");
        return;
    case X_RESET:
        switch (o->reason) {
        case BORROWLINK_RESET_NO_NETWORK:
            fail(rs, "offline: the host has no network");
            return;
        case BORROWLINK_RESET_UPSTREAM_FAILED:
            fail(rs, "offline: the host could not reach it");
            return;
        case BORROWLINK_RESET_UPSTREAM_TIMEOUT:
            snprintf(m, sizeof(m), "timeout: no answer in %u s", (unsigned)(rq->timeout_ms / 1000u));
            fail(rs, m);
            return;
        case BORROWLINK_RESET_REJECTED:
            fail(rs, "denied: the host did not allow it");
            return;
        case BORROWLINK_RESET_SECURITY_ERROR:
            fail(rs, "denied: the host did not accept this device");
            return;
        case BORROWLINK_RESET_BUSY:
            fail(rs, "busy: the host is busy");
            return;
        case BORROWLINK_RESET_LIMIT_EXCEEDED:
            fail(rs, "too_large: over the host's limit");
            return;
        default:
            fail(rs, "offline: the host refused the session");
            return;
        }
    default:
        fail(rs, "offline: the link to the host failed");
        return;
    }
}

int ew_borrow_http(const ew_borrow_cfg *cfg, ew_borrow_state *st, const ew_borrow_env *env, const ew_http_req *rq, uint8_t *body_buf, ew_http_resp *rs)
{
    const uint32_t start = env->now_ms(env->ctx);
    const uint32_t deadline = start + rq->timeout_ms + 6000u;      /* the app's own wait, plus the round that earns a nonce and the link */
    uint8_t *rest;
    long rest_len;
    unsigned n;
    outcome o;
    int ret = -1;

    rs->err[0] = '\0';
    if (cfg == NULL || cfg->link == NULL || cfg->node_name == NULL || cfg->key == NULL || rq->app == NULL || rq->app[0] == '\0' || method_code(rq->method) == 0) {
        fail(rs, "bad_args: the host cannot take this request");
        return -1;
    }
    rest = (uint8_t *)mem(env, 1024u + 8u);
    if (rest == NULL) {
        fail(rs, "busy: out of memory");
        return -1;
    }
    rest_len = headers_crlf(rq->headers != NULL ? rq->headers : "", rest, 1024u + 8u);
    if (rest_len < 0) {
        unmem(env, rest);
        fail(rs, "too_large: headers are longer than 1024 bytes");
        return -1;
    }
    for (n = 0; n < SESSIONS_MAX; ++n) {
        const int fresh = st->have_nonce && (uint32_t)(env->now_ms(env->ctx) - st->nonce_at) < EW_BORROW_NONCE_MS;

        if (!fresh) {
            o = session(cfg, env, rq, 1, NULL, NULL, 0u, NULL, rs, deadline);
            if (o.kind != X_DONE) {
                fail_outcome(&o, rq, rs);
                break;
            }
            if (o.status != 407 || !o.has_nonce) {
                fail(rs, "denied: the host did not ask for a proof");
                break;
            }
            memcpy(st->nonce, o.nonce, 16);
            st->nonce_at = env->now_ms(env->ctx);
            st->have_nonce = 1;
            continue;
        }
        {
            uint8_t nonce[16];

            memcpy(nonce, st->nonce, 16);
            st->have_nonce = 0;                       /* single use: whatever happens, this one is gone */
            o = session(cfg, env, rq, 0, nonce, rest, (size_t)rest_len, body_buf, rs, deadline);
        }
        if (o.kind != X_DONE) {
            fail_outcome(&o, rq, rs);
            break;
        }
        if (o.status == 407) {                        /* the nonce was stale or already used: the answer brings a new one */
            if (!o.has_nonce) {
                fail(rs, "denied: the host did not accept this device");
                break;
            }
            memcpy(st->nonce, o.nonce, 16);
            st->nonce_at = env->now_ms(env->ctx);
            st->have_nonce = 1;
            continue;
        }
        if (o.has_nonce) {
            memcpy(st->nonce, o.nonce, 16);
            st->nonce_at = env->now_ms(env->ctx);
            st->have_nonce = 1;
        }
        ret = 0;
        break;
    }
    if (ret != 0 && rs->err[0] == '\0') {
        fail(rs, "denied: the host did not accept this device");
    }
    unmem(env, rest);
    return ret;
}
