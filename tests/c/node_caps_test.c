#define _POSIX_C_SOURCE 200809L
/*
 * node-caps-test: the tables that hold a board's capabilities, on the SDK's board that declares every kind (tests/fixtures/boards/test-full.toml).
 * One command per run, JSON lines for tests/test_node_caps.py:
 *   init <n>      node_init on a board of n capabilities (the fixture's, repeated): the return value, and the topic of the first data point of each capability
 *   manifest [n]  what the node announces for that board, as hex (empty: it did not fit)
 *   window        the ids of messages that wait for an ACK: the room in the node and the capacity that BorrowLink's client was told
 *   local         the capabilities that the device system layer (apphost.c) offers to apps when the platform gives every optional driver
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

static int init(unsigned ncaps)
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
    cfg.awake_forever = 1;
    cfg.fw_version = "caps-test";
    memset(&plat, 0, sizeof(plat));
    plat.net_connect = p_connect; plat.net_send = p_send; plat.net_recv = p_recv; plat.net_close = p_close;
    plat.now_ms = p_now; plat.random = p_random; plat.display_present_ex = p_present;
    plat.store_get = p_get; plat.store_put = p_put; plat.wake_reason = p_wake; plat.deep_sleep = p_sleep;
    return node_init(&N, &cfg, &plat, fb, sizeof(fb));
}

static int o_http(void *c, const ew_http_req *rq, uint8_t *b, ew_http_resp *rs) { (void)c; (void)rq; (void)b; (void)rs; return -1; }
static int o_haptic(void *c, int ms) { (void)c; (void)ms; return 0; }
static int o_motion(void *c, int *x, int *y, int *z) { (void)c; *x = *y = *z = 0; return 0; }

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "";
    const unsigned n = argc > 2 ? (unsigned)atoi(argv[2]) : EDGEWEAVE_BOARD.ncaps;
    unsigned i;
    int rc;

    if (n > sizeof(caps) / sizeof(caps[0])) {
        return 2;
    }
    rc = init(n);
    if (strcmp(cmd, "init") == 0) {
        printf("{\"rc\":%d,\"max\":%u,\"topics\":[", rc, (unsigned)NODE_MAX_CAPS);
        for (i = 0; rc == 0 && i < n; ++i) {
            printf("%s[%u,%u]", i > 0u ? "," : "", (unsigned)N.topic_base[i], caps[i].ndata);
        }
        printf("]}\n");
    } else if (strcmp(cmd, "manifest") == 0) {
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
