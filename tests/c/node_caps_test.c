#define _POSIX_C_SOURCE 200809L
/*
 * node-caps-test: the tables that hold a board's capabilities, on the SDK's board that declares every kind (tests/fixtures/boards/test-full.toml).
 * One command per run, JSON lines for tests/test_node_caps.py:
 *   init <n>      node_init on a board of n capabilities (the fixture's, repeated): the return value, and the topic of the first data point of each capability
 *   manifest [n] [callback]...   what the node announces for that board, as hex (empty: it did not fit). The platform has every callback a capability needs, except the ones named here (mic_read, led_set, ...; `all` = none of them)
 *   outputs - [callback]...      the same for a board of an LED and a buzzer (that fixture has neither)
 *   backlight - [callback]...    the same for a board of a backlight alone
 *   show <remote|local> <n>      display.scene.show of a scene of n rectangles on a node that renders 10 elements more than its screen tells apps (board.toml system_elements): the reply, as hex
 *   bands <rows> <n>   the same scene of n rectangles on a self-lit screen whose framebuffer holds <rows> rows and whose platform takes rows (display_rows): what node_init said, the reply, the pieces and whether
 *                 the picture they make is the one a full framebuffer gives; and the methods the screen announces
 *   window        the ids of messages that wait for an ACK: the room in the node and the capacity that BorrowLink's client was told
 *   local         the capabilities that the device system layer (apphost.c) offers to apps when its own optional drivers are there (and none of node_core's callbacks)
 * The driver includes node_core.c itself (build_manifest and session_start are static).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "node_core.c"

#include BOARD_HEADER

#include "ew_sys_priv.h"

const ew_kind_def ew_catalog[] = {{0}};
const unsigned ew_catalog_count = 0u;                       /* the names of the kinds' data points are not looked at here */

static node N;
static uint8_t fb[NODE_FB_MAX];
static node_cap_desc caps[NODE_MAX_CAPS + 8u];
static node_board board;

static int p_connect(void *c) { (void)c; return -1; }
static int p_send(void *c, const uint8_t *b, size_t n) { (void)c; (void)b; (void)n; return -1; }
static int p_recv(void *c, uint8_t *b, size_t cap, int t) { (void)c; (void)b; (void)cap; (void)t; return -1; }
static void p_close(void *c) { (void)c; }
static uint32_t p_now(void *c) { (void)c; return 1u; }
static int p_random(void *c, void *b, size_t n) { (void)c; memset(b, 0xa5, n); return 0; }
static int p_wake(void *c) { (void)c; return NODE_WAKE_FIRST_BOOT; }
static int p_present(void *c, const uint8_t *f, int w, int h, const node_present *i) { (void)c; (void)f; (void)w; (void)h; (void)i; return 0; }
static void p_sleep(void *c, uint32_t s) { (void)c; (void)s; }
static int p_get(void *c, const char *key, void *b, size_t cap) { (void)c; (void)key; (void)b; (void)cap; return -1; }
static int p_put(void *c, const char *key, const void *b, size_t len) { (void)c; (void)key; (void)b; (void)len; return 0; }

/* The callbacks that a capability of the board header needs. They are never called here: only whether they are there is looked at. */
static int d_mic_start(void *c, uint32_t s) { (void)c; (void)s; return -1; }
static int d_mic_read(void *c, int16_t *pcm, uint32_t t) { (void)c; (void)pcm; (void)t; return -1; }
static int d_stop(void *c) { (void)c; return -1; }
static int d_spk_chunk(void *c, const int16_t *pcm, size_t n) { (void)c; (void)pcm; (void)n; return -1; }
static int d_int(void *c, int v) { (void)c; (void)v; return -1; }
static int d_led(void *c, const char *color, int on) { (void)c; (void)color; (void)on; return -1; }
static int d_tone(void *c, int hz, int ms) { (void)c; (void)hz; (void)ms; return -1; }
static int d_clock(void *c, node_clock *o) { (void)c; (void)o; return -1; }
static int d_ext(void *c, const char *k, const char *m, const uint8_t *a, size_t an, uint8_t *o, size_t cap, size_t *on) { (void)c; (void)k; (void)m; (void)a; (void)an; (void)o; (void)cap; (void)on; return -1; }
static int d_log(void *c, int has, uint32_t after, uint32_t epoch, uint32_t max, char *t, size_t cap, node_logline *l, uint32_t lcap, node_logread *r)
{
    (void)c; (void)has; (void)after; (void)epoch; (void)max; (void)t; (void)cap; (void)l; (void)lcap; (void)r;
    return -1;
}
static int d_debug(void *c, node_debug_status *o) { (void)c; (void)o; return -1; }
static int d_begin(void *c, uint32_t n) { (void)c; (void)n; return -1; }
static int d_write(void *c, uint32_t off, const uint8_t *b, size_t n) { (void)c; (void)off; (void)b; (void)n; return -1; }

static int without(int argc, char **argv, const char *name)
{
    int i;

    for (i = 3; i < argc; ++i) {
        if (strcmp(argv[i], name) == 0 || strcmp(argv[i], "all") == 0) {
            return 1;
        }
    }
    return 0;
}

static void drivers(node_platform *p, int argc, char **argv)
{
#define GIVE(field, f) p->field = without(argc, argv, #field) ? NULL : (f)
    GIVE(mic_start, d_mic_start); GIVE(mic_read, d_mic_read); GIVE(mic_stop, d_stop);
    GIVE(speaker_chunk, d_spk_chunk); GIVE(speaker_stop, d_stop); GIVE(speaker_set_volume, d_int);
    GIVE(led_set, d_led); GIVE(tone_play, d_tone); GIVE(clock_now, d_clock); GIVE(ext_call, d_ext); GIVE(log_tail, d_log); GIVE(debug_status, d_debug);
    GIVE(ota_begin, d_begin); GIVE(ota_write, d_write); GIVE(ota_finish, d_stop); GIVE(ota_boot_factory, d_stop);
    GIVE(backlight_set, d_int); GIVE(backlight_get, d_stop); GIVE(screen_off, d_stop); GIVE(screen_wake, d_stop); GIVE(screen_idle, d_int);
#undef GIVE
}

static uint8_t seen[NODE_FB_MAX];
static unsigned pieces, tallest;
static int in_order = 1, next_row, rows_rc;
static int p_rows(void *c, const uint8_t *px, int width, int y, int rows)
{
    (void)c;
    in_order = in_order && y == next_row;
    next_row = y + rows;
    tallest = (unsigned)rows > tallest ? (unsigned)rows : tallest;
    ++pieces;
    memcpy(seen + (size_t)y * (size_t)width, px, (size_t)rows * (size_t)width);
    return rows_rc;
}

static unsigned band_rows;                                  /* not 0: the platform has display_rows and the framebuffer holds this many rows */

static int init(unsigned ncaps, int argc, char **argv)
{
    node_config cfg;
    node_platform plat;
    unsigned i;

    board = EDGEWEAVE_BOARD;
    for (i = 0; i < ncaps; ++i) {
        caps[i] = EDGEWEAVE_BOARD.caps[i % EDGEWEAVE_BOARD.ncaps];
    }
    board.caps = caps;
    board.ncaps = ncaps;
    node_config_defaults(&cfg);
    cfg.board = &board;
    cfg.name = "caps-test";
    cfg.token = "";
    cfg.trust_unproven_hub = 1;      /* no key here, and the calls "from the Hub" of this driver are about the firmware and Debug Mode: said on purpose (node_core.h) */
    cfg.awake_forever = 1;
    cfg.fw_version = "caps-test";
    memset(&plat, 0, sizeof(plat));
    plat.net_connect = p_connect; plat.net_send = p_send; plat.net_recv = p_recv; plat.net_close = p_close;
    plat.now_ms = p_now; plat.random = p_random; plat.display_present_ex = p_present;
    plat.store_get = p_get; plat.store_put = p_put; plat.wake_reason = p_wake; plat.deep_sleep = p_sleep;
    drivers(&plat, argc, argv);
    if (band_rows != 0u) {
        board.emissive = 1;
        board.ghost_low = board.ghost_hard = 0u;
        plat.display_present_ex = NULL;
        plat.display_rows = p_rows;
        return node_init(&N, &cfg, &plat, fb, (size_t)band_rows * (size_t)board.scene.width);
    }
    return node_init(&N, &cfg, &plat, fb, sizeof(fb));
}

static size_t scene_args(uint8_t *req, size_t cap, unsigned count)
{
    ncbor_w w;
    unsigned i;

    ncbor_w_init(&w, req, cap);
    ncbor_w_map(&w, 1); ncbor_w_text(&w, "scene"); ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "background"); ncbor_w_text(&w, "white"); ncbor_w_text(&w, "elements"); ncbor_w_array(&w, count);
    for (i = 0; i < count; ++i) {
        ncbor_w_map(&w, 6);
        ncbor_w_text(&w, "kind"); ncbor_w_text(&w, "rect"); ncbor_w_text(&w, "color"); ncbor_w_text(&w, "black");
        ncbor_w_text(&w, "x"); ncbor_w_uint(&w, 1u); ncbor_w_text(&w, "y"); ncbor_w_uint(&w, i); ncbor_w_text(&w, "w"); ncbor_w_uint(&w, 1u); ncbor_w_text(&w, "h"); ncbor_w_uint(&w, 1u);
    }
    return w.overflow ? 0u : w.len;
}

static int bands(unsigned rows, unsigned count)
{
    static uint8_t req[4096], rep[512], full[NODE_FB_MAX];
    size_t len, out = 0u, px;
    int rc, call, same;
    unsigned i, j;
    ncbor_r r;
    weave_scene sc;
    char err[96];
    uint64_t pairs;
    const char *k;
    size_t kl;

    band_rows = rows;
    rc = init(EDGEWEAVE_BOARD.ncaps, 0, NULL);
    if (rc != 0) {
        printf("{\"init\":%d}\n", rc);
        return 0;
    }
    px = (size_t)board.scene.width * (size_t)board.scene.height;
    len = scene_args(req, sizeof(req), count);
    call = node_local_call(&N, board.screen_cap_id, "show", req, len, rep, sizeof(rep), &out);
    ncbor_r_init(&r, req, len);
    (void)ncbor_r_map(&r, &pairs);
    (void)ncbor_r_text(&r, &k, &kl);
    same = node_scene_decode(&N, &r, &sc, err, sizeof(err)) == 0 && weave_render(&board.scene, &sc, full, sizeof(full)).code == WEAVE_OK && memcmp(full, seen, px) == 0;
    printf("{\"init\":%d,\"rc\":%d,\"pieces\":%u,\"tallest\":%u,\"in_order\":%d,\"end\":%d,\"same\":%d,\"presented\":%u,\"out\":\"", rc, call, pieces, tallest, in_order, next_row, same, N.lat.seq);
    for (i = 0; i < out; ++i) { printf("%02x", rep[i]); }
    (void)node_run_cycle(&N);                               /* no Hub: nothing of the round may touch a framebuffer that is not there */
    for (i = 0; i < 5u; ++i) { N.failures = 10u; (void)node_run_cycle(&N); }
    printf("\",\"after\":%u,\"methods\":[", pieces);
    for (i = 0, j = 0; i < board.ncaps; ++i) {
        unsigned m;
        for (m = 0; strcmp(caps[i].kind, "display.scene") == 0 && m < caps[i].nmethods; ++m) {
            if (method_declared(&N, &caps[i], caps[i].methods[m])) { printf("%s\"%s\"", j++ > 0u ? "," : "", caps[i].methods[m]); }
        }
    }
    printf("]}\n");
    return 0;
}

static int o_http(void *c, const ew_http_req *rq, uint8_t *b, ew_http_resp *rs) { (void)c; (void)rq; (void)b; (void)rs; return -1; }
static int o_haptic(void *c, int ms) { (void)c; (void)ms; return 0; }
static int o_motion(void *c, int *x, int *y, int *z) { (void)c; *x = *y = *z = 0; return 0; }

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "";
    const unsigned n = argc > 2 && strcmp(argv[2], "-") != 0 ? (unsigned)atoi(argv[2]) : EDGEWEAVE_BOARD.ncaps;
    unsigned i;
    int rc;

    if (strcmp(cmd, "show") == 0 && argc > 3) {
        static uint8_t req[4096], rep[512];
        const unsigned count = (unsigned)atoi(argv[3]);
        size_t len;
        rpc_req q;

        rc = init(EDGEWEAVE_BOARD.ncaps, 0, NULL);
        board.scene.max_elements += 10u;
        len = scene_args(req, sizeof(req), count);
        memset(&q, 0, sizeof(q));
        snprintf(q.cap, sizeof(q.cap), "%s", board.screen_cap_id);
        snprintf(q.method, sizeof(q.method), "show");
        q.args = req;
        q.args_len = len;
        N.call_origin = strcmp(argv[2], "remote") == 0 ? NODE_ORIGIN_REMOTE : NODE_ORIGIN_LOCAL;
        N.cap_buf = rep;
        N.cap_cap = sizeof(rep);
        rc = rc == 0 && len != 0u ? dispatch_req(&N, &q) : -2;
        printf("{\"rc\":%d,\"out\":\"", rc);
        for (i = 0; i < N.cap_len; ++i) { printf("%02x", rep[i]); }
        printf("\"}\n");
        return 0;
    }
    if (strcmp(cmd, "bands") == 0 && argc > 3) {
        rows_rc = argc > 4 ? atoi(argv[4]) : 0;
        return bands((unsigned)atoi(argv[2]), (unsigned)atoi(argv[3]));
    }
    if (n > sizeof(caps) / sizeof(caps[0])) {
        return 2;
    }
    rc = init(n, argc, argv);
    if (strcmp(cmd, "init") == 0) {
        printf("{\"rc\":%d,\"max\":%u,\"fb_needed\":%u,\"topics\":[", rc, (unsigned)NODE_MAX_CAPS, (unsigned)node_fb_needed(&board));
        for (i = 0; rc == 0 && i < n; ++i) {
            printf("%s[%u,%u]", i > 0u ? "," : "", (unsigned)N.topic_base[i], caps[i].ndata);
        }
        printf("]}\n");
    } else if (strcmp(cmd, "manifest") == 0 || strcmp(cmd, "outputs") == 0 || strcmp(cmd, "backlight") == 0) {
        static const uint8_t spec[] = {0xa0};
        static const char *const set[] = {"set"}, *const play[] = {"play"}, *const light[] = {"set", "get", "off", "idle", "wake"};

        if (strcmp(cmd, "outputs") == 0) {
            caps[0] = (node_cap_desc){"led", "actuator.led", spec, sizeof(spec), NULL, 0, set, 1};
            caps[1] = (node_cap_desc){"tone", "audio.tone", spec, sizeof(spec), NULL, 0, play, 1};
            board.ncaps = 2u;
        } else if (strcmp(cmd, "backlight") == 0) {
            caps[0] = (node_cap_desc){"backlight", "display.backlight", spec, sizeof(spec), NULL, 0, light, 5};
            board.ncaps = 1u;
        }
        const size_t len = rc == 0 ? build_manifest(&N, N.out, sizeof(N.out)) : 0u;

        printf("{\"rc\":%d,\"room\":%u,\"cbor\":\"", rc, (unsigned)sizeof(N.out));
        for (i = 0; i < len; ++i) {
            printf("%02x", N.out[i]);
        }
        printf("\"}\n");
    } else if (strcmp(cmd, "window") == 0) {
        (void)session_start(&N);                             /* nothing is connected: it fails after it has set up the client, which is what is looked at */
        printf("{\"rc\":%d,\"room\":%u,\"capacity\":%u}\n", rc, (unsigned)(sizeof(N.pending) / sizeof(N.pending[0])), (unsigned)N.client.capacity);
    } else if (strcmp(cmd, "local") == 0) {
        static ew_system s;
        static const ew_wifi_ops wifi;
        static const ew_cell_ops cell;
        static const ew_mic_ops mic;
        static const ew_speaker_ops speaker;
        static const ew_camera_ops camera;

        s.node = &N;
        s.p.http = o_http; s.p.haptic = o_haptic; s.p.motion = o_motion;
        s.p.wifi = &wifi; s.p.cellular = &cell; s.p.mic = &mic; s.p.speaker = &speaker; s.p.camera = &camera;
        ew_apphost_build_caps(&s);
        printf("{\"rc\":%d,\"max\":%u,\"kinds\":[", rc, (unsigned)EW_MAX_LCAPS);
        for (i = 0; i < s.nlcaps; ++i) {
            printf("%s\"%s\"", i > 0u ? "," : "", s.lcaps[i].kind);
        }
        printf("]}\n");
    } else {
        return 2;
    }
    return 0;
}
