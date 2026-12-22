/* node_core on a board without a screen (tests/fixtures/boards/test-sensor.toml): no framebuffer, no display callback, nothing of the picture is stored (tests/test_node_sensor.py).
 *   node-sensor-test init [hook]      node_init without the named required callback ("-" = with all of them): prints the return value
 *   node-sensor-test call <cap> <m>   node_local_call: prints ok and the error
 *   node-sensor-test rounds <n>       n rounds that cannot reach the Hub (more than cfg.offline_after): prints how often the store was asked for a picture, the panel was moved, and the sleep that was asked for */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "node_core.h"
#include BOARD_HEADER

static node N;
static uint32_t clock_ms;
static int picture_keys, sleeps;
static uint32_t last_sleep;

static int p_connect(void *c) { (void)c; return -1; }
static int p_send(void *c, const uint8_t *b, size_t n) { (void)c; (void)b; (void)n; return -1; }
static int p_recv(void *c, uint8_t *b, size_t cap, int t) { (void)c; (void)b; (void)cap; (void)t; return -1; }
static void p_close(void *c) { (void)c; }
static uint32_t p_now(void *c) { (void)c; return clock_ms += 10u; }
static int p_random(void *c, void *b, size_t n) { (void)c; memset(b, 0x5a, n); return 0; }
static int p_wake(void *c) { (void)c; return NODE_WAKE_FIRST_BOOT; }
static int is_picture(const char *key) { return strcmp(key, "fb") == 0 || strcmp(key, "fbmark") == 0; }
static int p_get(void *c, const char *key, void *b, size_t n) { (void)c; (void)b; (void)n; picture_keys += is_picture(key); return -1; }
static int p_put(void *c, const char *key, const void *b, size_t n) { (void)c; (void)b; (void)n; picture_keys += is_picture(key); return 0; }
static void p_sleep(void *c, uint32_t s) { (void)c; ++sleeps; last_sleep = s; }

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "", *arg = argc > 2 ? argv[2] : "-";
    node_config cfg;
    node_platform p;
    int rc, i;

    node_config_defaults(&cfg);
    cfg.board = &EDGEWEAVE_BOARD;
    cfg.name = "sensor-test";
    cfg.token = "";
    cfg.deep = 1;
    memset(&p, 0, sizeof(p));
#define GIVE(field, f) p.field = strcmp(arg, #field) == 0 ? NULL : (f)
    GIVE(net_connect, p_connect); GIVE(net_send, p_send); GIVE(net_recv, p_recv); GIVE(net_close, p_close); GIVE(now_ms, p_now);
    GIVE(random, p_random); GIVE(store_get, p_get); GIVE(store_put, p_put); GIVE(wake_reason, p_wake); GIVE(deep_sleep, p_sleep);
#undef GIVE
    rc = node_init(&N, &cfg, &p, NULL, 0u);
    if (strcmp(cmd, "init") == 0) {
        printf("{\"rc\":%d,\"needed\":%u}\n", rc, (unsigned)node_fb_needed(&EDGEWEAVE_BOARD));
        return 0;
    }
    if (rc != 0) {
        return 3;
    }
    if (strcmp(cmd, "call") == 0 && argc > 3) {
        uint8_t out[512];
        size_t n = 0u, j;

        rc = node_local_call(&N, argv[2], argv[3], NULL, 0u, out, sizeof(out), &n);
        printf("{\"rc\":%d,\"out\":\"", rc);
        for (j = 0; j < n; ++j) { printf("%02x", out[j]); }
        printf("\"}\n");
    } else if (strcmp(cmd, "rounds") == 0) {
        for (i = 0; i < atoi(arg); ++i) {
            (void)node_run_cycle(&N);
        }
        printf("{\"picture\":%d,\"pending\":%d,\"flush\":%d,\"presented\":%d,\"sleeps\":%d,\"sleep_s\":%u}\n", picture_keys, node_persist_pending(&N), node_persist_flush(&N), N.result.presented, sleeps,
               (unsigned)last_sleep);
    }
    return 0;
}
