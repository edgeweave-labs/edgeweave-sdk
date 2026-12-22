/*
 * node-shown-test: node_shown_at, the answer to "which picture was finished on the panel at that moment", on the SDK's own monochrome fixture board.
 * The fake panel needs 450 ms and moves on its own (display_settle). One line per step: "<what>: <mark or none>" for tests/test_node_shown.py.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "node_cbor.h"
#include "node_core.h"

#include BOARD_HEADER

static node N;
static uint32_t T = 1000u;
static int on, fail;
static uint32_t until;

static int p_connect(void *c) { (void)c; return -1; }
static int p_send(void *c, const uint8_t *b, size_t n) { (void)c; (void)b; (void)n; return -1; }
static int p_recv(void *c, uint8_t *b, size_t cap, int t) { (void)c; (void)b; (void)cap; (void)t; return -1; }
static void p_close(void *c) { (void)c; }
static uint32_t p_now(void *c) { (void)c; return T; }
static int p_random(void *c, void *b, size_t n) { (void)c; memset(b, 0xa5, n); return 0; }
static int p_get(void *c, const char *key, void *buf, size_t cap) { (void)c; (void)key; (void)buf; (void)cap; return -1; }
static int p_put(void *c, const char *key, const void *buf, size_t len) { (void)c; (void)key; (void)buf; (void)len; return 0; }
static int p_wake(void *c) { (void)c; return NODE_WAKE_FIRST_BOOT; }
static void p_sleep(void *c, uint32_t s) { (void)c; (void)s; }

static int p_settle(void *c, int wait, uint32_t *ended)
{
    int rc = 0;

    (void)c;
    if (!on) { return 0; }
    if ((int32_t)(until - T) > 0) {
        if (!wait) { return 1; }
        T = until;
    }
    if (ended != NULL) { *ended = until; }
    on = 0;
    if (fail) { fail = 0; rc = -1; }
    return rc;
}

static int p_present(void *c, const uint8_t *fb, int w, int h, const node_present *info)
{
    (void)c; (void)fb; (void)w; (void)h;
    if (info->nowait) { on = 1; until = T + 450u; } else { T += 450u; }
    return 0;
}

static void show(uint32_t mark, int x)       /* a picture with one box at x */
{
    static uint8_t out[4096];
    uint8_t args[200];
    size_t olen = 0;
    ncbor_w w;

    ncbor_w_init(&w, args, sizeof(args));
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "scene");
    ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "background"); ncbor_w_text(&w, "white");
    ncbor_w_text(&w, "elements");
    ncbor_w_array(&w, 1);
    ncbor_w_map(&w, 7);
    ncbor_w_text(&w, "kind"); ncbor_w_text(&w, "rect");
    ncbor_w_text(&w, "x"); ncbor_w_int(&w, x);
    ncbor_w_text(&w, "y"); ncbor_w_int(&w, 8);
    ncbor_w_text(&w, "w"); ncbor_w_int(&w, 8);
    ncbor_w_text(&w, "h"); ncbor_w_int(&w, 8);
    ncbor_w_text(&w, "color"); ncbor_w_text(&w, "black");
    ncbor_w_text(&w, "filled"); ncbor_w_bool(&w, 1);
    node_show_mark(&N, mark);
    if (w.overflow || node_local_call(&N, "screen", "show", args, w.len, out, sizeof(out), &olen) != 0) {
        printf("show %u failed\n", (unsigned)mark);
    }
}

static void at(const char *what, uint32_t t)
{
    uint32_t mark = 0;

    if (node_shown_at(&N, t, &mark) != 0) { printf("%s: none\n", what); } else { printf("%s: %u\n", what, (unsigned)mark); }
}

int main(void)
{
    node_config cfg;
    node_platform plat;
    size_t fb_bytes = node_fb_needed(&EDGEWEAVE_BOARD);
    uint8_t *fb = (uint8_t *)calloc(1, fb_bytes);
    uint32_t t, i;

    node_config_defaults(&cfg);
    cfg.board = &EDGEWEAVE_BOARD; cfg.name = "shown-test"; cfg.token = ""; cfg.awake_forever = 1; cfg.fw_version = "shown-test";
    memset(&plat, 0, sizeof(plat));
    plat.net_connect = p_connect; plat.net_send = p_send; plat.net_recv = p_recv; plat.net_close = p_close;
    plat.now_ms = p_now; plat.random = p_random; plat.store_get = p_get; plat.store_put = p_put; plat.wake_reason = p_wake; plat.deep_sleep = p_sleep;
    plat.display_present_ex = p_present; plat.display_settle = p_settle;
    if (fb == NULL || node_init(&N, &cfg, &plat, fb, fb_bytes) != 0) { fprintf(stderr, "init failed\n"); return 4; }
    at("nothing was shown", T);
    show(1, 0);                              /* waits for the panel */
    at("the first picture", T);
    node_present_nowait(&N, 1);
    t = T;
    show(2, 16);
    T = t + 200u;
    at("while the second moves", T);
    show(3, 32);                             /* the panel is busy: it waits in the framebuffer */
    show(4, 48);                             /* ... and is replaced */
    T = t + 460u;
    at("after the second", T);
    at("before it ended", t + 440u);
    node_present_due_now(&N);
    T = t + 1000u;
    at("the one in between never was there", T);
    show(5, 48);                             /* not one pixel is different */
    at("the same picture under a new number", T);
    at("... also for a press before it was drawn", T - 10u);
    fail = 1;
    show(6, 64);
    T += 500u;
    at("a refresh that failed", T);
    for (i = 7; i < 7 + NODE_LIT_KEEP; ++i) { show(i, (int)(i % 2u) * 16); T += 500u; }
    at("the newest of many", T);
    at("older than what is kept", t);
    free(fb);
    return 0;
}
