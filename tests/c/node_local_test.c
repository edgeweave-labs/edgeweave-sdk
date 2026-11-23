#define _POSIX_C_SOURCE 200809L
/*
 * node-local-test：node_core 的本機入口（node_local_call、node_local_sample）在「完全沒有連線」的平台上的行為。
 * 假平台：net_connect 一律失敗、framebuffer 與持久資料在記憶體、鎖只記帳。板子用 3.49 Touch LCD（有觸控、電量、背光）。
 * 從 stdin 讀指令、每個指令印一行 JSON，給 tests/test_node_local.py 看：
 *   call <cap> <method> <args 的十六進位|->   node_local_call
 *   sample                                    node_local_sample
 *   gate stash|pass                           scene_gate 的回答（本機呼叫的來源是 LOCAL）
 *   cycle                                     跑一輪 node_run_cycle（連不上：失敗退避），看本機畫過的畫面不會被它洗掉
 *   quit
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "node_core.h"
#include "node_sha256.h"

#include BOARD_HEADER

static node N;
static uint8_t *FB;
static int presents, lock_depth, lock_count, unlock_count, lock_nested, gate_stash;
static struct { char key[16]; uint8_t data[200000]; int len; } MEM[4];

static int p_connect(void *c) { (void)c; return -1; }
static int p_send(void *c, const uint8_t *b, size_t n) { (void)c; (void)b; (void)n; return -1; }
static int p_recv(void *c, uint8_t *b, size_t cap, int t) { (void)c; (void)b; (void)cap; (void)t; return -1; }
static void p_close(void *c) { (void)c; }
static uint32_t p_now(void *c) { (void)c; static uint32_t t; return t += 10u; }
static int p_random(void *c, void *b, size_t n) { (void)c; memset(b, 0xa5, n); return 0; }
static int p_present(void *c, const uint8_t *fb, int w, int h) { (void)c; (void)fb; (void)w; (void)h; ++presents; return 0; }

static int p_get(void *c, const char *key, void *buf, size_t cap)
{
    unsigned i;

    (void)c;
    for (i = 0; i < 4; ++i) {
        if (MEM[i].len > 0 && strcmp(MEM[i].key, key) == 0) {
            if ((size_t)MEM[i].len > cap) { return -1; }
            memcpy(buf, MEM[i].data, (size_t)MEM[i].len);
            return MEM[i].len;
        }
    }
    return -1;
}

static int p_put(void *c, const char *key, const void *buf, size_t len)
{
    unsigned i;

    (void)c;
    for (i = 0; i < 4; ++i) {
        if (MEM[i].len == 0 || strcmp(MEM[i].key, key) == 0) {
            if (len > sizeof(MEM[i].data)) { return -1; }
            snprintf(MEM[i].key, sizeof(MEM[i].key), "%s", key);
            memcpy(MEM[i].data, buf, len);
            MEM[i].len = (int)len;
            return 0;
        }
    }
    return -1;
}

static int p_sensor(void *c, int which, double *v)
{
    (void)c;
    if (which == NODE_SENSOR_BATTERY) { *v = 55.0; return 0; }
    if (which == NODE_SENSOR_BATTERY_MV) { *v = 3900.0; return 0; }
    return -1;
}

static int p_wake(void *c) { (void)c; return NODE_WAKE_FIRST_BOOT; }
static void p_sleep(void *c, uint32_t s) { (void)c; (void)s; }
static int p_bl_set(void *c, int level) { (void)c; (void)level; return 0; }
static int p_bl_get(void *c) { (void)c; return 100; }

static void p_lock(void *c)
{
    (void)c;
    if (lock_depth != 0) { ++lock_nested; }
    ++lock_depth;
    ++lock_count;
}

static void p_unlock(void *c) { (void)c; --lock_depth; ++unlock_count; }

static void print_hex(const uint8_t *b, size_t n)
{
    size_t i;

    for (i = 0; i < n; ++i) { printf("%02x", b[i]); }
}

static void p_on_publish(void *c, const char *cap, const char *data, const uint8_t *cbor, size_t len)
{
    (void)c;
    printf("{\"event\":\"on_publish\",\"cap\":\"%s\",\"data\":\"%s\",\"cbor\":\"", cap, data);
    print_hex(cbor, len);
    printf("\"}\n");
}

static int p_gate(void *c, int origin) { (void)c; (void)origin; return gate_stash ? NODE_GATE_STASH : NODE_GATE_PASS; }

static void p_stash(void *c, const uint8_t *cbor, size_t len)
{
    (void)c;
    printf("{\"event\":\"stash\",\"cbor\":\"");
    print_hex(cbor, len);
    printf("\"}\n");
}

static int hexv(char c)
{
    if (c >= '0' && c <= '9') { return c - '0'; }
    if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
    return -1;
}

static void fb_sha(char out[65])
{
    uint8_t d[32];
    unsigned i;

    node_sha256_oneshot(FB, (size_t)EDGEWEAVE_BOARD.scene.width * (size_t)EDGEWEAVE_BOARD.scene.height, d);
    for (i = 0; i < 32; ++i) { snprintf(out + 2 * i, 3, "%02x", d[i]); }
}

int main(void)
{
    node_config cfg;
    node_platform plat;
    size_t fb_bytes = node_fb_needed(&EDGEWEAVE_BOARD);
    char *line = NULL;
    size_t cap = 0;
    static uint8_t args[NODE_RPC_MAX], out[8192];

    node_config_defaults(&cfg);
    cfg.board = &EDGEWEAVE_BOARD;
    cfg.name = "local-test";
    cfg.token = "";
    cfg.awake_forever = 1;
    cfg.fw_version = "local-test";
    memset(&plat, 0, sizeof(plat));
    plat.net_connect = p_connect; plat.net_send = p_send; plat.net_recv = p_recv; plat.net_close = p_close;
    plat.now_ms = p_now; plat.random = p_random; plat.display_present = p_present;
    plat.store_get = p_get; plat.store_put = p_put; plat.read_sensor = p_sensor; plat.wake_reason = p_wake;
    plat.deep_sleep = p_sleep; plat.backlight_set = p_bl_set; plat.backlight_get = p_bl_get;
    plat.lock = p_lock; plat.unlock = p_unlock; plat.on_publish = p_on_publish;
    plat.scene_gate = p_gate; plat.scene_stash = p_stash;
    FB = (uint8_t *)calloc(1, fb_bytes);
    if (FB == NULL || node_init(&N, &cfg, &plat, FB, fb_bytes) != 0) {
        fprintf(stderr, "init failed\n");
        return 4;
    }
    while (getline(&line, &cap, stdin) > 0) {
        char c1[48], c2[48];
        char *hex;
        char sha[65];

        line[strcspn(line, "\r\n")] = '\0';
        if (strcmp(line, "quit") == 0) {
            break;
        }
        if (strncmp(line, "call ", 5) == 0) {
            size_t alen = 0u, olen = 0u, hl, i;
            int rc;

            hex = line + 5;
            if (sscanf(hex, "%47s %47s", c1, c2) != 2) { continue; }
            hex += strlen(c1) + 1u + strlen(c2) + 1u;
            hl = strlen(hex);
            if (strcmp(hex, "-") != 0) {
                for (i = 0; i + 1u < hl && alen < sizeof(args); i += 2u) {
                    args[alen++] = (uint8_t)(hexv(hex[i]) * 16 + hexv(hex[i + 1u]));
                }
            }
            rc = node_local_call(&N, c1, c2, alen != 0u ? args : NULL, alen, out, sizeof(out), &olen);
            fb_sha(sha);
            printf("{\"event\":\"call\",\"rc\":%d,\"presents\":%d,\"fb_sha\":\"%s\",\"locks\":%d,\"unlocks\":%d,\"depth\":%d,\"nested\":%d,\"result\":\"",
                   rc, presents, sha, lock_count, unlock_count, lock_depth, lock_nested);
            print_hex(out, olen);
            printf("\"}\n");
        } else if (strcmp(line, "sample") == 0) {
            printf("{\"event\":\"sample\",\"rc\":%d,\"depth\":%d}\n", node_local_sample(&N), lock_depth);
        } else if (strncmp(line, "gate ", 5) == 0) {
            gate_stash = strcmp(line + 5, "stash") == 0;
            printf("{\"event\":\"gate\",\"stash\":%d}\n", gate_stash);
        } else if (strcmp(line, "cycle") == 0) {
            int rc = node_run_cycle(&N);

            fb_sha(sha);
            printf("{\"event\":\"cycle\",\"rc\":%d,\"connected\":%d,\"failures\":%u,\"presents\":%d,\"fb_sha\":\"%s\",\"depth\":%d,\"nested\":%d}\n",
                   rc, N.result.connected, (unsigned)N.result.failures, presents, sha, lock_depth, lock_nested);
        }
        fflush(stdout);
    }
    free(line);
    return 0;
}
