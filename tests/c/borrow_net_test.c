/* firmware/ew_system/borrow_net.c against a scripted Host (BorrowLink's own fake host: stream binding, ACCEPT, frames, no sockets, no clock).
 *
 * The Host here knows the same golden vector as tests/test_link_borrow_auth.py (the proof of docs/reference/borrow-http-auth.md): the request line the device
 * makes must equal the Python one byte for byte, so the device's C and the Hub's Python agree without either importing the other.
 * Every session is a new fake Host (a link carries one session at a time, and the bridge opens a new Hub connection for each). */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <borrowlink/http.h>
#include <fake_host.h>

#include "borrow_net.h"

#define NODE_ID UINT64_C(0x1122334455667788)
#define HUB_ID UINT64_C(0x99aabbccddeeff00)
#define PARAMS "node=\"metalio-1\", app=\"brief\", net=\"auto\", max=\"8192\", timeout=\"10\", nonce=\"a0a1a2a3a4a5a6a7a8a9aaabacadaeaf\""
#define GET_PROOF "c1bc223b8a9cf0ba72771362709ebb8367d81ff1dc9c32f585753ca7e3c432a0"
#define POST_PROOF "23821f607474e15d779da9090cecd3fa3354adff68830ba06392f7eb5e87da70"
#define GET_LINE "Proxy-Authorization: EdgeWeave " PARAMS ", proof=\"" GET_PROOF "\""

static const uint8_t KEY[32] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15,
                                16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31};
#define NONCE_A "a0a1a2a3a4a5a6a7a8a9aaabacadaeaf"
#define NONCE_B "b0b1b2b3b4b5b6b7b8b9babbbcbdbebf"
#define NONCE_C "c0c1c2c3c4c5c6c7c8c9cacbcccdcecf"

/* what the Host does in one session */
typedef struct {
    int status;                 /* 0 = RESET with `reset` instead of an answer */
    uint8_t reset;
    const char *headers;        /* the answer's headers (CRLF) */
    const uint8_t *body;
    size_t body_len;
    int chunk;                  /* DATA frame size of the answer (0 = as large as the device allows) */
    int close_link;             /* drop the link instead of answering */
    int silent;                 /* read the request and say nothing */
} step;

static struct {
    fake_host host;
    step steps[6];
    int nsteps;
    int session;                /* sessions opened so far */
    uint8_t request[2048];      /* the request of the last session */
    size_t request_len;
    int requests_seen;
    int answered;
    int fail_open;
    int closes;
    uint32_t now;
    volatile int cancel;
    int closed_by_host;
    char first_line[512];       /* first header line of the last real or probe request */
    uint8_t probe[2048];        /* the request of the first session */
    size_t probe_len;
    uint8_t out[1024];
    size_t out_len;
    uint16_t max_frame;         /* what the link says it carries; 0 = 100 */
    int gatt;                   /* a carriage of whole records (firmware/idf/common/ew_ble_gatt): one record a receive, and one that does not fit ends the link */
    size_t largest;             /* the largest record it handed out */
} W;

static void *t_alloc(void *c, void *p, size_t n)
{
    (void)c;
    if (n == 0) {
        free(p);
        return NULL;
    }
    return realloc(p, n);
}

static uint32_t t_now(void *c)
{
    (void)c;
    return W.now;
}

static const ew_borrow_env ENV = {NULL, t_now, t_alloc};

static void respond(const step *s)
{
    uint8_t head[600];
    size_t hl = 0;
    static uint8_t all[8192];
    size_t n, off = 0;
    const size_t chunk = s->chunk > 0 ? (size_t)s->chunk : W.host.hello.max_rx_payload;
    char h[600];

    if (s->status == 0) {
        fh_send(&W.host, BL_CHANNEL_CONTROL, BORROWLINK_OPCODE_RESET, &s->reset, 1u);
        return;
    }
    snprintf(h, sizeof(h), "%s", s->headers != NULL ? s->headers : "");
    assert(bl_http_encode_response(head, sizeof(head), &hl, (uint16_t)s->status, h, strlen(h)) == BL_OK);
    assert(hl + s->body_len <= sizeof(all));
    memcpy(all, head, hl);
    memcpy(all + hl, s->body, s->body_len);
    n = hl + s->body_len;
    do {
        const size_t p = n - off < chunk ? n - off : chunk;
        const int last = off + p == n;

        fh_send(&W.host, BL_CHANNEL_RELIABLE, last ? BORROWLINK_OPCODE_DATA_END_MESSAGE_STREAM : BORROWLINK_OPCODE_DATA, all + off, p);
        off += p;
    } while (off < n);
}

static int l_open(void *c, volatile const int *cancel)
{
    (void)c;
    if (W.fail_open || (cancel != NULL && *cancel)) {
        return -1;
    }
    fh_init(&W.host, 100u);
    W.host.node_id = HUB_ID;
    W.session++;
    W.request_len = 0;
    W.answered = 0;
    W.closed_by_host = 0;
    W.out_len = 0;
    return 0;
}

static void host_after_request(void)
{
    uint8_t msg[2048];
    size_t len = 0;
    const step *s;
    bl_http_limits lim = {600u, 2400u, 9000u};
    bl_http_request_view v;

    if (W.answered || fh_messages(&W.host, 0u, NULL, 0, NULL) == 0u) {
        return;
    }
    assert(fh_messages(&W.host, 0u, msg, sizeof(msg), &len) == 1u);
    memcpy(W.request, msg, len);
    W.request_len = len;
    assert(bl_http_decode_request(msg, len, &v, &lim) == BL_OK);
    {
        const char *nl = memchr(v.headers, '\r', v.headers_len);
        const size_t fl = nl != NULL ? (size_t)(nl - v.headers) : v.headers_len;
        assert(fl < sizeof(W.first_line));
        memcpy(W.first_line, v.headers, fl);
        W.first_line[fl] = '\0';
    }
    if (W.requests_seen == 0) {
        memcpy(W.probe, msg, len);
        W.probe_len = len;
    }
    W.requests_seen++;
    W.answered = 1;
    assert(W.session >= 1 && W.session <= W.nsteps);
    s = &W.steps[W.session - 1];
    if (s->silent) {
        return;
    }
    if (s->close_link) {
        W.closed_by_host = 1;
        return;
    }
    respond(s);
}

static int l_send(void *c, const uint8_t *b, size_t n)
{
    (void)c;
    fh_receive(&W.host, b, n);
    host_after_request();
    return 0;
}

static int l_recv(void *c, uint8_t *buf, size_t cap, int timeout_ms)
{
    size_t n;
    (void)c;
    if (W.host.out_len == 0) {
        if (W.closed_by_host) {
            return 0;
        }
        W.now += (uint32_t)timeout_ms;
        return EW_BORROW_RECV_TIMEOUT;
    }
    if (W.gatt) {
        n = 3u + (((size_t)W.host.out[1] << 8) | W.host.out[2]);
        if (n > cap) {
            return -1;
        }
        W.largest = n > W.largest ? n : W.largest;
        return (int)fh_take(&W.host, buf, n);
    }
    n = fh_take(&W.host, buf, cap < 37u ? cap : 37u);       /* awkward pieces: records straddle the reads */
    return (int)n;
}

static void l_close(void *c)
{
    (void)c;
    W.closes++;
}

static uint16_t l_max_frame(void *c)
{
    (void)c;
    return W.max_frame != 0u ? W.max_frame : 100u;
}

static int l_random(void *c, void *b, size_t n)
{
    (void)c;
    memset(b, 0x42, n);
    return 0;
}

static const ew_borrow_link LINK = {NULL, l_open, l_send, l_recv, l_close, l_max_frame, l_random};
static const ew_borrow_cfg CFG = {&LINK, "metalio-1", NODE_ID, KEY, sizeof(KEY)};

static void reset(void)
{
    memset(&W, 0, sizeof(W));
    W.now = 1000u;
}

static ew_http_req request(const char *method, const char *headers, const uint8_t *body, size_t body_len)
{
    ew_http_req rq;

    memset(&rq, 0, sizeof(rq));
    rq.method = method;
    rq.url = "http://example.com/a";
    rq.headers = headers;
    rq.body = body;
    rq.body_len = body_len;
    rq.timeout_ms = 10000u;
    rq.max_bytes = 8192u;
    rq.cancel = &W.cancel;
    rq.app = "brief";
    return rq;
}

static const step CHALLENGE = {407, 0, "Proxy-Authenticate: EdgeWeave nonce=\"" NONCE_A "\"", (const uint8_t *)"", 0, 0, 0, 0};

static void test_golden_line_cold_start(void)
{
    ew_borrow_state st;
    ew_http_req rq = request("GET", "Accept: */*", NULL, 0);
    static uint8_t body[8192];
    ew_http_resp rs;
    static const uint8_t hello[] = "hello";
    step ok = {200, 0, "Content-Type: text/plain\r\nSet-Cookie: a=b\r\nProxy-Authentication-Info: nextnonce=\"" NONCE_B "\"\r\nETag: \"x\"", hello, 5, 7, 0, 0};

    reset();
    memset(&st, 0, sizeof(st));
    memset(&rs, 0, sizeof(rs));
    W.steps[0] = CHALLENGE;
    W.steps[1] = ok;
    W.nsteps = 2;
    assert(ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs) == 0);
    assert(W.session == 2 && W.closes == 2);
    /* the real request's first line is the golden line: the device's C and the Hub's Python agree on the proof */
    assert(strcmp(W.first_line, GET_LINE) == 0);
    {
        bl_http_limits lim = {600u, 2400u, 9000u};
        bl_http_request_view v;
        assert(bl_http_decode_request(W.request, W.request_len, &v, &lim) == BL_OK);
        assert(v.method == BL_HTTP_GET && v.url_len == 20u && memcmp(v.url, "http://example.com/a", 20u) == 0);
        assert(v.body_len == 0u);
        assert(strstr(v.headers, "\r\nAccept: */*") != NULL && memcmp(v.headers + v.headers_len - 11, "Accept: */*", 11u) == 0);
    }
    assert(rs.status == 200 && rs.body_len == 5u && memcmp(body, "hello", 5u) == 0 && rs.truncated == 0);
    /* only the four headers the Wi-Fi route returns, one per line */
    assert(strcmp(rs.headers, "Content-Type: text/plain\nETag: \"x\"") == 0);
    assert(st.have_nonce && memcmp(st.nonce, "\xb0\xb1\xb2\xb3\xb4\xb5\xb6\xb7\xb8\xb9\xba\xbb\xbc\xbd\xbe\xbf", 16) == 0);
}

static void test_the_probe_is_the_smallest_request(void)
{
    ew_borrow_state st;
    ew_http_req rq = request("POST", "Accept: */*", (const uint8_t *)"secret body", 11);
    static uint8_t body[8192];
    ew_http_resp rs;
    step refuse = {0, BORROWLINK_RESET_REJECTED, NULL, NULL, 0, 0, 0, 0};
    bl_http_limits lim = {600u, 2400u, 9000u};
    bl_http_request_view v;

    reset();
    memset(&st, 0, sizeof(st));
    W.steps[0] = CHALLENGE;
    W.steps[1] = refuse;
    W.nsteps = 2;
    (void)ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs);
    /* nothing of the real request (not its url, not its body, not the app's headers) is sent before the Hub has asked for a proof */
    assert(bl_http_decode_request(W.probe, W.probe_len, &v, &lim) == BL_OK);
    assert(v.method == BL_HTTP_OPTIONS && v.url_len == strlen("http://edgeweave.invalid/") && memcmp(v.url, "http://edgeweave.invalid/", v.url_len) == 0);
    assert(v.body_len == 0u);
    assert(v.headers_len == strlen("Proxy-Authorization: EdgeWeave node=\"metalio-1\"") && memcmp(v.headers, "Proxy-Authorization: EdgeWeave node=\"metalio-1\"", v.headers_len) == 0);
}

static void test_warm_call_is_one_session_and_the_nonce_is_used_once(void)
{
    ew_borrow_state st;
    ew_http_req rq = request("GET", "Accept: */*", NULL, 0);
    static uint8_t body[8192];
    ew_http_resp rs;
    static const uint8_t hello[] = "hello";
    step ok1 = {200, 0, "Proxy-Authentication-Info: nextnonce=\"" NONCE_B "\"", hello, 5, 0, 0, 0};
    step ok2 = {200, 0, "Proxy-Authentication-Info: nextnonce=\"" NONCE_C "\"", hello, 5, 0, 0, 0};
    step ok3 = {200, 0, "", hello, 5, 0, 0, 0};

    reset();
    memset(&st, 0, sizeof(st));
    W.steps[0] = CHALLENGE;
    W.steps[1] = ok1;
    W.steps[2] = ok2;
    W.steps[3] = ok3;
    W.nsteps = 4;
    assert(ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs) == 0);          /* probe + real */
    assert(W.session == 2);
    assert(ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs) == 0);          /* the nextnonce: one session */
    assert(W.session == 3);
    assert(strstr(W.first_line, "nonce=\"" NONCE_B "\"") != NULL);
    assert(ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs) == 0);
    assert(W.session == 4);
    assert(strstr(W.first_line, "nonce=\"" NONCE_C "\"") != NULL);
    assert(!st.have_nonce);                                                 /* the last answer brought none: the next call earns one again */
    /* a nonce that is too old is not used */
    W.now += EW_BORROW_NONCE_MS + 1u;
    st.have_nonce = 1;
    memset(st.nonce, 7, 16);
    st.nonce_at = W.now - EW_BORROW_NONCE_MS - 1u;
    W.nsteps = 6;
    W.steps[4] = CHALLENGE;
    W.steps[5] = ok3;
    assert(ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs) == 0);
    assert(W.session == 6);
}

static void test_stale_nonce_is_retried_once(void)
{
    ew_borrow_state st;
    ew_http_req rq = request("GET", "Accept: */*", NULL, 0);
    static uint8_t body[8192];
    ew_http_resp rs;
    static const uint8_t hello[] = "hello";
    step again = {407, 0, "Proxy-Authenticate: EdgeWeave nonce=\"" NONCE_B "\"", (const uint8_t *)"", 0, 0, 0, 0};
    step ok = {200, 0, "", hello, 5, 0, 0, 0};

    reset();
    memset(&st, 0, sizeof(st));
    W.steps[0] = CHALLENGE;
    W.steps[1] = again;          /* the real request is told its nonce is stale */
    W.steps[2] = ok;
    W.nsteps = 3;
    assert(ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs) == 0);
    assert(W.session == 3 && rs.status == 200);
    assert(strstr(W.first_line, "nonce=\"" NONCE_B "\"") != NULL);
    /* but only once: a Hub that keeps asking is not obeyed forever */
    reset();
    memset(&st, 0, sizeof(st));
    W.steps[0] = CHALLENGE;
    W.steps[1] = again;
    W.steps[2] = again;
    W.nsteps = 3;
    assert(ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs) == -1);
    assert(W.session == 3 && strncmp(rs.err, "denied", 6) == 0);
}

static void test_post_proof_and_body(void)
{
    ew_borrow_state st;
    static const uint8_t hi[] = "hi";
    ew_http_req rq = request("POST", "Content-Type: text/plain", hi, 2);
    static uint8_t body[8192];
    ew_http_resp rs;
    static const uint8_t ok[] = "ok";
    step answer = {200, 0, "", ok, 2, 0, 0, 0};
    bl_http_limits lim = {600u, 2400u, 9000u};
    bl_http_request_view v;

    reset();
    memset(&st, 0, sizeof(st));
    W.steps[0] = CHALLENGE;
    W.steps[1] = answer;
    W.nsteps = 2;
    assert(ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs) == 0);
    assert(strstr(W.first_line, "proof=\"" POST_PROOF "\"") != NULL);
    assert(bl_http_decode_request(W.request, W.request_len, &v, &lim) == BL_OK);
    assert(v.method == BL_HTTP_POST && v.body_len == 2u && memcmp(v.body, "hi", 2u) == 0);
}

static void test_the_apps_proxy_authorization_is_never_sent(void)
{
    ew_borrow_state st;
    ew_http_req rq = request("GET", "Proxy-Authorization: EdgeWeave node=\"someone\"\nAccept: */*\n\nproxy-authorization: x\nX-A: 1\n", NULL, 0);
    static uint8_t body[8192];
    ew_http_resp rs;
    static const uint8_t ok[] = "ok";
    step answer = {200, 0, "", ok, 2, 0, 0, 0};
    bl_http_limits lim = {600u, 2400u, 9000u};
    bl_http_request_view v;
    const char *rest;

    reset();
    memset(&st, 0, sizeof(st));
    W.steps[0] = CHALLENGE;
    W.steps[1] = answer;
    W.nsteps = 2;
    assert(ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs) == 0);
    assert(bl_http_decode_request(W.request, W.request_len, &v, &lim) == BL_OK);
    rest = memchr(v.headers, '\n', v.headers_len);
    assert(rest != NULL);
    ++rest;
    assert((size_t)(v.headers + v.headers_len - rest) == strlen("Accept: */*\r\nX-A: 1") && memcmp(rest, "Accept: */*\r\nX-A: 1", strlen("Accept: */*\r\nX-A: 1")) == 0);
    assert(strstr((const char *)v.headers, "someone") == NULL);
}

static int err_is(const ew_http_resp *rs, const char *code)
{
    return strncmp(rs->err, code, strlen(code)) == 0;
}

static void test_refusals_map_to_the_codes_of_the_wifi_route(void)
{
    static const struct { uint8_t reason; const char *code; } cases[] = {
        {BORROWLINK_RESET_NO_NETWORK, "offline"}, {BORROWLINK_RESET_UPSTREAM_FAILED, "offline"}, {BORROWLINK_RESET_UPSTREAM_TIMEOUT, "timeout"},
        {BORROWLINK_RESET_REJECTED, "denied"}, {BORROWLINK_RESET_SECURITY_ERROR, "denied"}, {BORROWLINK_RESET_BUSY, "busy"},
        {BORROWLINK_RESET_LIMIT_EXCEEDED, "too_large"}, {BORROWLINK_RESET_PROTOCOL_ERROR, "offline"}};
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        ew_borrow_state st;
        ew_http_req rq = request("GET", "", NULL, 0);
        static uint8_t body[8192];
        ew_http_resp rs;
        step refuse = {0, cases[i].reason, NULL, NULL, 0, 0, 0, 0};

        reset();
        memset(&st, 0, sizeof(st));
        W.steps[0] = CHALLENGE;
        W.steps[1] = refuse;
        W.nsteps = 2;
        assert(ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs) == -1);
        assert(err_is(&rs, cases[i].code));
        assert(W.session == 2 && W.closes == 2);
        assert(!st.have_nonce);                            /* the nonce of a refused request is gone */
    }
}

static void test_a_host_that_does_not_ask_for_a_proof_is_refused(void)
{
    ew_borrow_state st;
    ew_http_req rq = request("GET", "", NULL, 0);
    static uint8_t body[8192];
    ew_http_resp rs;
    static const uint8_t x[] = "x";
    step no_challenge = {200, 0, "", x, 1, 0, 0, 0};
    step no_nonce = {407, 0, "", (const uint8_t *)"", 0, 0, 0, 0};

    reset();
    memset(&st, 0, sizeof(st));
    W.steps[0] = no_challenge;
    W.nsteps = 1;
    assert(ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs) == -1 && err_is(&rs, "denied"));
    reset();
    memset(&st, 0, sizeof(st));
    W.steps[0] = no_nonce;
    W.nsteps = 1;
    assert(ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs) == -1 && err_is(&rs, "denied"));
}

static void test_truncated_answer_and_the_limit(void)
{
    ew_borrow_state st;
    ew_http_req rq = request("GET", "", NULL, 0);
    static uint8_t body[8192];
    static uint8_t big[8200];
    ew_http_resp rs;
    step cut = {200, 0, "EdgeWeave-Truncated: 1\r\nContent-Length: 20000", big, 600, 90, 0, 0};
    step too_much = {200, 0, "", big, 601, 90, 0, 0};

    memset(big, 'z', sizeof(big));
    rq.max_bytes = 600u;
    reset();
    memset(&st, 0, sizeof(st));
    W.steps[0] = CHALLENGE;
    W.steps[1] = cut;
    W.nsteps = 2;
    assert(ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs) == 0);
    assert(rs.body_len == 600u && rs.truncated == 1 && strcmp(rs.headers, "Content-Length: 20000") == 0);
    /* more than the app asked for is the host breaking the rule: refused, nothing past max_bytes written */
    reset();
    memset(&st, 0, sizeof(st));
    memset(body, 0, sizeof(body));
    W.steps[0] = CHALLENGE;
    W.steps[1] = too_much;
    W.nsteps = 2;
    assert(ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs) == -1 && err_is(&rs, "too_large"));
}

static void test_a_small_max_bytes_is_the_limit_in_the_proof(void)
{
    ew_borrow_state st;
    ew_http_req rq = request("GET", "", NULL, 0);
    static uint8_t body[100];
    static uint8_t data[100];
    ew_http_resp rs;
    step ok = {200, 0, "", data, 100, 0, 0, 0};

    memset(data, 'd', sizeof(data));
    rq.max_bytes = 100u;
    reset();
    memset(&st, 0, sizeof(st));
    W.steps[0] = CHALLENGE;
    W.steps[1] = ok;
    W.nsteps = 2;
    assert(ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs) == 0 && rs.body_len == 100u);
    assert(strstr(W.first_line, "max=\"100\"") != NULL);
}

static void test_link_failures_cancel_and_timeout(void)
{
    ew_borrow_state st;
    ew_http_req rq = request("GET", "", NULL, 0);
    static uint8_t body[8192];
    ew_http_resp rs;
    step drop = {200, 0, NULL, (const uint8_t *)"", 0, 0, 1, 0};

    reset();
    memset(&st, 0, sizeof(st));
    W.fail_open = 1;
    assert(ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs) == -1 && err_is(&rs, "offline: no host"));
    assert(W.closes == 1);
    reset();
    memset(&st, 0, sizeof(st));
    W.cancel = 1;
    assert(ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs) == -1 && err_is(&rs, "cancelled"));
    /* the host drops the link instead of answering */
    reset();
    memset(&st, 0, sizeof(st));
    W.steps[0] = drop;
    W.nsteps = 1;
    assert(ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs) == -1 && err_is(&rs, "offline"));
    /* the host reads the request and never answers: the call ends at the app's own limit plus the margin, neither earlier nor never */
    reset();
    memset(&st, 0, sizeof(st));
    st.have_nonce = 1;
    st.nonce_at = W.now;
    memset(st.nonce, 1, 16);
    rq.timeout_ms = 3000u;
    W.steps[0].silent = 1;
    W.nsteps = 1;
    {
        const uint32_t t0 = W.now;
        assert(ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs) == -1 && err_is(&rs, "timeout: no answer in 3 s"));
        assert(W.now - t0 >= 3000u + 6000u && W.now - t0 < 3000u + 6000u + 1000u);
        assert(W.closes == 1);
    }
}

/* The Bluetooth carriage hands out whole records, and a frame may be as large as the link says it carries: every size of answer around the largest frame, and answers of many frames, on every size of link. */
static void test_an_answer_of_any_size_on_a_link_that_carries_whole_records(void)
{
    static const uint16_t links[] = {17u, 100u, 247u, 250u, 253u, 506u, 512u};       /* 506: ATT_MTU 512, 17: ATT_MTU 23 */
    static uint8_t data[4000], body[8192];
    size_t i, k, z;

    for (i = 0; i < sizeof(data); ++i) {
        data[i] = (uint8_t)(i * 7u + (i >> 8));
    }
    for (i = 0; i < sizeof(links) / sizeof(links[0]); ++i) {
        static const char HEADERS[] = "Content-Type: text/plain\r\nProxy-Authentication-Info: nextnonce=\"" NONCE_B "\"";
        const size_t f = links[i], head = BORROWLINK_HTTP_RESPONSE_FIXED_SIZE + sizeof(HEADERS) - 1u;
        size_t sizes[16], n = 0;

        for (k = 1; k <= 3u; ++k) {
            for (z = 0; z < 3u; ++z) {
                if (k * f + z > head) { sizes[n++] = k * f + z - 1u - head; }      /* the whole answer one byte below, exactly, and one byte above 1, 2 and 3 frames */
            }
        }
        sizes[n++] = 0u;
        sizes[n++] = 200u;
        sizes[n++] = f < 100u ? 1000u : sizeof(data);
        for (k = 0; k < n; ++k) {
            ew_borrow_state st;
            ew_http_req rq = request("GET", "Accept: */*", NULL, 0);
            ew_http_resp rs;
            step ok = {200, 0, HEADERS, data, 0, 0, 0, 0};

            ok.body_len = sizes[k];
            reset();
            memset(&st, 0, sizeof(st));
            memset(body, 0, sizeof(body));
            W.gatt = 1;
            W.max_frame = links[i];
            W.steps[0] = CHALLENGE;
            W.steps[1] = ok;
            W.nsteps = 2;
            if (ew_borrow_http(&CFG, &st, &ENV, &rq, body, &rs) != 0) {
                fprintf(stderr, "frames of %u, a body of %u: %s\n", (unsigned)f, (unsigned)sizes[k], rs.err);
                exit(1);
            }
            assert(rs.status == 200 && rs.body_len == sizes[k] && memcmp(body, data, sizes[k]) == 0 && !rs.truncated);
            assert(W.host.hello.max_rx_payload == f);
            assert(head + sizes[k] < f || W.largest == f + BORROWLINK_FRAME_HEADER_SIZE + BORROWLINK_BINDING_HEADER_SIZE);     /* the Host did use what it was told */
        }
    }
}

int main(void)
{
    test_golden_line_cold_start();
    test_the_probe_is_the_smallest_request();
    test_warm_call_is_one_session_and_the_nonce_is_used_once();
    test_stale_nonce_is_retried_once();
    test_post_proof_and_body();
    test_the_apps_proxy_authorization_is_never_sent();
    test_refusals_map_to_the_codes_of_the_wifi_route();
    test_a_host_that_does_not_ask_for_a_proof_is_refused();
    test_truncated_answer_and_the_limit();
    test_a_small_max_bytes_is_the_limit_in_the_proof();
    test_link_failures_cancel_and_timeout();
    test_an_answer_of_any_size_on_a_link_that_carries_whole_records();
    puts("borrow_net_test ok");
    return 0;
}
