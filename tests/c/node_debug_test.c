#define _POSIX_C_SOURCE 200809L
/*
 * node-debug-test: what node_core does for Debug Mode, through the real dispatch: who may say that the device itself opened it, what a reply over the network carries, and the mark on the screen
 * (node_platform.scene_drawn, node_local_paint). Commands from stdin, one JSON line each (tests/test_node_debug.py):
 *   remote|local <method> <args hex>   a call of the board's sys.debug capability as the Hub makes it / as the device makes it: the whole reply (or the result) as hex
 *   ask <cap> <method>                 a call of any capability of the board as the Hub makes it, without arguments: the whole reply as hex
 *   lines <hex>                        the text of the one line that the crash record, the debug log and the log buffer hold
 *   enabled                            what the platform was asked for so far: {"n":count,"from":"<the last one>"}
 *   show remote|local <white|black>    display.scene.show of an empty scene
 *   paint <0|1>                        node_local_paint that sets the mark (1) or takes it away (0)
 *   snapshot <args hex>                display.scene.snapshot as the Hub makes it: ok, the pixel (5, 3) that came back, the sha256 the reply carries
 *   stuck <0|1>                        1 = the platform cannot take the mark off for a snapshot
 *   px <x> <y>                         one pixel of the framebuffer, and how many times the panel was refreshed
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "node_core.c"

#include BOARD_HEADER

static node N;
static uint8_t *FB, out[4096], buf[NODE_RPC_MAX];
static unsigned enables, presents;
static char last_from[NODE_DEBUG_FROM], last_by[NODE_DEBUG_BY], held[64];
static int mark_on, stuck;

static int p_connect(void *c) { (void)c; return -1; }
static int p_send(void *c, const uint8_t *b, size_t n) { (void)c; (void)b; (void)n; return -1; }
static int p_recv(void *c, uint8_t *b, size_t cap, int t) { (void)c; (void)b; (void)cap; (void)t; return -1; }
static void p_close(void *c) { (void)c; }
static uint32_t p_now(void *c) { (void)c; return 1000u; }
static int p_random(void *c, void *b, size_t n) { (void)c; memset(b, 0xa5, n); return 0; }
static int p_wake(void *c) { (void)c; return NODE_WAKE_FIRST_BOOT; }
static int p_sensor(void *c, int which, double *v) { (void)c; (void)which; (void)v; return -1; }
static int p_present(void *c, const uint8_t *fb, int w, int h, const node_present *info) { (void)c; (void)fb; (void)w; (void)h; (void)info; ++presents; return 0; }
static void p_sleep(void *c, uint32_t s) { (void)c; (void)s; }
static int p_get(void *c, const char *key, void *b, size_t cap) { (void)c; (void)key; (void)b; (void)cap; return -1; }
static int p_put(void *c, const char *key, const void *b, size_t len) { (void)c; (void)key; (void)b; (void)len; return 0; }

static int d_status(void *c, node_debug_status *o)
{
    (void)c;
    o->enabled = 1;
    o->usb = 1;
    o->budget_left_min = 12;
    o->have_opener = last_by[0] != '\0';
    memcpy(o->by, last_by, sizeof(o->by));
    memcpy(o->from, last_from, sizeof(o->from));
    return 0;
}
static int d_enable(void *c, int32_t minutes, const char *by, const char *from, uint32_t *left)
{
    (void)c; (void)minutes;
    ++enables;
    snprintf(last_by, sizeof(last_by), "%s", by);
    snprintf(last_from, sizeof(last_from), "%s", from);
    *left = 30;
    return 0;
}
static int d_disable(void *c, const char *by, const char *from) { (void)c; (void)by; (void)from; return 0; }

static int d_read(void *c, uint32_t offset, char *text, size_t cap, node_debug_log *o)
{
    (void)c; (void)offset;
    o->id = 1u;
    o->len = o->size = o->next = (uint32_t)snprintf(text, cap, "%s\n", held);
    return 1;
}
static int d_ack(void *c, uint32_t id) { (void)c; (void)id; return 1; }
static int p_crash(void *c, node_crash *o)
{
    (void)c;
    o->id = 1u; o->same_image = -1; o->count = 1u;
    snprintf(o->lines[0], sizeof(o->lines[0]), "%s", held);
    return 1;
}
static int p_crash_ack(void *c, uint32_t id) { (void)c; (void)id; return 1; }
static int p_log_tail(void *c, int has_after, uint32_t after, uint32_t epoch, uint32_t max_lines, char *text, size_t text_cap, node_logline *lines, uint32_t lines_cap, node_logread *res)
{
    (void)c; (void)has_after; (void)after; (void)epoch; (void)max_lines; (void)lines_cap;
    lines[0].seq = 1u; lines[0].off = 0u;
    lines[0].len = (uint16_t)snprintf(text, text_cap, "%s", held);
    res->count = 1u; res->next = 2u;
    return 0;
}

static void mark(void *c, uint8_t *fb, int w, int h)
{
    (void)c; (void)h;
    if (mark_on) { fb[3 * w + 5] = 1u; }
}
static void unmark(void *c, uint8_t *fb, int w, int h) { (void)c; (void)h; fb[3 * w + 5] = 0u; }

static int lift(void *c, uint8_t *fb, int w, int h, int up)
{
    if (!mark_on) { return 0; }
    if (stuck) { return -1; }
    if (up) { unmark(c, fb, w, h); } else { mark(c, fb, w, h); }
    return 1;
}

static size_t unhex(const char *h, uint8_t *o, size_t cap)
{
    size_t n = 0;
    unsigned v;
    for (; h[0] && h[1] && n < cap && sscanf(h, "%2x", &v) == 1; h += 2) { o[n++] = (uint8_t)v; }
    return n;
}

static void hexout(const char *ev, const uint8_t *p, size_t n)
{
    size_t i;
    printf("{\"event\":\"%s\",\"hex\":\"", ev);
    for (i = 0; i < n; ++i) { printf("%02x", p[i]); }
    printf("\"}\n");
}

/* As a request from the Hub: the origin stays REMOTE; the reply is caught in a buffer instead of a link. */
static size_t remote_into(uint8_t *o, size_t room, const char *cap, const char *method, const uint8_t *args, size_t n)
{
    rpc_req q;

    memset(&q, 0, sizeof(q));
    q.id = 7u;
    copy_trunc(q.cap, sizeof(q.cap), cap, strlen(cap));
    copy_trunc(q.method, sizeof(q.method), method, strlen(method));
    q.args = args;
    q.args_len = n;
    N.call_origin = NODE_ORIGIN_REMOTE;
    N.cap_buf = o; N.cap_cap = room; N.cap_len = 0u; N.cap_overflow = 0;
    (void)dispatch_req(&N, &q);
    N.cap_buf = NULL;
    return N.cap_len;
}

static size_t remote(const char *cap, const char *method, const uint8_t *args, size_t n) { return remote_into(out, sizeof(out), cap, method, args, n); }

int main(void)
{
    node_config cfg;
    node_platform plat;
    char line[2048], who[16], a[32], b[1024];
    uint8_t *big = (uint8_t *)malloc((size_t)EDGEWEAVE_BOARD.scene.width * (size_t)EDGEWEAVE_BOARD.scene.height + 1024u);
    const size_t fb_bytes = node_fb_needed(&EDGEWEAVE_BOARD);

    node_config_defaults(&cfg);
    cfg.board = &EDGEWEAVE_BOARD;
    cfg.name = "debug-test";
    cfg.token = "t";
    cfg.trust_unproven_hub = 1;      /* no key here, and the calls "from the Hub" of this driver are about the firmware and Debug Mode: said on purpose (node_core.h) */
    memset(&plat, 0, sizeof(plat));
    plat.net_connect = p_connect; plat.net_send = p_send; plat.net_recv = p_recv; plat.net_close = p_close; plat.now_ms = p_now; plat.random = p_random;
    plat.display_present_ex = p_present; plat.store_get = p_get; plat.store_put = p_put; plat.read_sensor = p_sensor; plat.wake_reason = p_wake; plat.deep_sleep = p_sleep;
    plat.debug_status = d_status; plat.debug_enable = d_enable; plat.debug_disable = d_disable;
    plat.debug_read = d_read; plat.debug_ack = d_ack; plat.crash_last = p_crash; plat.crash_ack = p_crash_ack; plat.log_tail = p_log_tail;
    plat.scene_drawn = mark;
    plat.scene_lift = lift;
    FB = (uint8_t *)calloc(1, fb_bytes);
    if (big == NULL || FB == NULL || node_init(&N, &cfg, &plat, FB, fb_bytes) != 0) { return 4; }
    while (fgets(line, sizeof(line), stdin) != NULL) {
        size_t n = 0;
        int x, y;
        b[0] = '\0';
        if (sscanf(line, "show %15s %31s", who, a) == 2) {
            ncbor_w w;
            ncbor_w_init(&w, buf, sizeof(buf));
            ncbor_w_map(&w, 1); ncbor_w_text(&w, "scene");
            ncbor_w_map(&w, 2); ncbor_w_text(&w, "background"); ncbor_w_text(&w, a); ncbor_w_text(&w, "elements"); ncbor_w_array(&w, 0);
            if (!strcmp(who, "local")) { (void)node_local_call(&N, "screen", "show", buf, w.len, out, sizeof(out), &n); }
            else { n = remote("screen", "show", buf, w.len); }
            hexout("show", out, n);
        } else if (sscanf(line, "paint %d", &x) == 1) {
            mark_on = x;
            printf("{\"event\":\"paint\",\"rc\":%d}\n", node_local_paint(&N, x ? mark : unmark, NULL));
        } else if (sscanf(line, "stuck %d", &stuck) == 1) {
            printf("{\"event\":\"stuck\"}\n");
        } else if (sscanf(line, "snapshot %1023s", b) == 1) {
            const size_t al = unhex(b, buf, sizeof(buf)), px = (size_t)EDGEWEAVE_BOARD.scene.width * (size_t)EDGEWEAVE_BOARD.scene.height;
            size_t i;
            int ok = 0;
            char sha[65] = "";
            n = remote_into(big, px + 1024u, "screen", "snapshot", buf, al);
            for (i = 0; i + 80u < n && i < 1024u; ++i) {
                if (!memcmp(big + i, "sha256\x78\x40", 8)) { memcpy(sha, big + i + 8, 64); ok = 1; break; }
            }
            printf("{\"event\":\"snapshot\",\"ok\":%d,\"px\":%d,\"sha\":\"%s\"}\n", ok, ok ? big[n - px + 3u * (size_t)EDGEWEAVE_BOARD.scene.width + 5u] : -1, sha);
        } else if (sscanf(line, "px %d %d", &x, &y) == 2) {
            printf("{\"event\":\"px\",\"v\":%d,\"presents\":%u}\n", N.fb[y * EDGEWEAVE_BOARD.scene.width + x], presents);
        } else if (sscanf(line, "ask %15s %31s", who, a) == 2) {
            hexout("reply", out, remote(who, a, (const uint8_t *)"\xa0", 1u));
        } else if (sscanf(line, "lines %1023s", b) == 1) {
            held[unhex(b, (uint8_t *)held, sizeof(held) - 1u)] = '\0';
            printf("{\"event\":\"lines\"}\n");
        } else if (!strncmp(line, "enabled", 7)) {
            printf("{\"event\":\"enabled\",\"n\":%u,\"from\":\"%s\"}\n", enables, last_from);
        } else if (sscanf(line, "%15s %31s %1023s", who, a, b) >= 2) {
            const size_t al = unhex(b, buf, sizeof(buf));
            if (!strcmp(who, "local")) { (void)node_local_call(&N, "debug", a, buf, al, out, sizeof(out), &n); }
            else { n = remote("debug", a, buf, al); }
            hexout("reply", out, n);
        }
        fflush(stdout);
    }
    return 0;
}
