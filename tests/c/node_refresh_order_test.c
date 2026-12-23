#define _POSIX_C_SOURCE 200809L
/*
 * node-refresh-order-test: what node_core has done, and what it has not done yet, at the moment a picture is handed to the panel.
 * The board is the SDK's own fixture (tests/fixtures/boards/test-epaper-mono.toml). It only reports: every present carries the ledger, the baseline and the new picture as they are at that moment,
 * and "state" reports them afterwards. The arithmetic (what the ledger has to become) is in tests/test_node_refresh_order.py, written from the rules and not from node_refresh.c.
 * Reads commands from stdin, prints one JSON line per event:
 *   boot | boot_at_present  a new node on the current store | on the store as it was when the panel started its last refresh (the power failed in the refresh)
 *   show <hex>              node_local_call screen.show with these CBOR args
 *   full                    present_full of the framebuffer (what the hold of a sleeping screen does)
 *   cycle                   node_run_cycle (the hub is unreachable: after a few of them the offline marker is drawn)
 *   nowait <0|1>            node_present_nowait
 *   quick <0|1>             node_set_quick_start
 *   busy <n>                the panel answers "still moving" to the next n questions that do not wait
 *   due | finish | flush    node_present_due_now | node_present_finish | node_persist_flush
 *   fail <n>                the next n presents fail
 *   fail_end <n>            the next n refreshes that were not waited for end badly
 *   state                   the ledger, the baseline and the result
 *   quit
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "node_core.c"             /* the whole core in this translation unit: the driver reaches present_full and the ledger */

#include BOARD_HEADER

#define MAXKEYS 8
typedef struct {
    char key[16];
    uint8_t data[4096];
    int len;
} entry;

static node N;
static uint8_t *FB;
static entry STORE[MAXKEYS], AT_PRESENT[MAXKEYS];
static int busy, fail_present, fail_end, open_nowait;
static uint32_t clock_ms;
static uint8_t args[NODE_RPC_MAX], out[4096];

static entry *find(entry *s, const char *key, int create)
{
    int i;

    for (i = 0; i < MAXKEYS; ++i) {
        if (s[i].len > 0 && strcmp(s[i].key, key) == 0) { return &s[i]; }
    }
    if (!create) { return NULL; }
    for (i = 0; i < MAXKEYS; ++i) {
        if (s[i].len == 0) { snprintf(s[i].key, sizeof(s[i].key), "%s", key); return &s[i]; }
    }
    return NULL;
}

static int hexv(char c)
{
    if (c >= '0' && c <= '9') { return c - '0'; }
    if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
    return -1;
}

static void say_end(void) { printf("}\n"); fflush(stdout); }

/* the ledger, the baseline (packed, 1 bit per pixel, low bit first) and the framebuffer packed the same way */
static void say_state(void)
{
    size_t px = (size_t)EDGEWEAVE_BOARD.scene.width * (size_t)EDGEWEAVE_BOARD.scene.height, i, tiles = (size_t)N.ghost.cols * (size_t)N.ghost.rows;
    unsigned byte = 0u;

    printf(",\"ledger\":[");
    for (i = 0; i < tiles; ++i) { printf("%s%u", i > 0u ? "," : "", N.ghost.debt[i]); }
    printf("],\"base\":\"");
    for (i = 0; N.base != NULL && i < px / 8u; ++i) { printf("%02x", N.base[i]); }
    printf("\",\"base_valid\":%d,\"fb\":\"", N.base_valid);
    for (i = 0; i < px; ++i) {
        byte |= (unsigned)(N.fb[i] & 1u) << (i % 8u);
        if (i % 8u == 7u) { printf("%02x", byte); byte = 0u; }
    }
    printf("\",\"offline\":%d,\"dirty\":%d", N.offline, N.fb_dirty);
}

/* ---- the fake platform */
static int p_connect(void *c) { (void)c; return -1; }
static int p_send(void *c, const uint8_t *b, size_t n) { (void)c; (void)b; (void)n; return -1; }
static int p_recv(void *c, uint8_t *b, size_t cap, int t) { (void)c; (void)b; (void)cap; (void)t; return -1; }
static void p_close(void *c) { (void)c; }
static uint32_t p_now(void *c) { (void)c; return ++clock_ms; }
static int p_random(void *c, void *b, size_t n) { (void)c; memset(b, 0xa5, n); return 0; }
static int p_wake(void *c) { (void)c; return NODE_WAKE_FIRST_BOOT; }
static int p_sensor(void *c, int which, double *v) { (void)c; (void)which; (void)v; return -1; }
static void p_log(void *c, const char *line) { (void)c; (void)line; }
static void p_sleep(void *c, uint32_t s) { (void)c; (void)s; }

static int p_present(void *c, const uint8_t *fb, int w, int h, const node_present *info)
{
    entry *mark = find(STORE, "fbmark", 0);

    (void)c; (void)fb; (void)w; (void)h;
    memcpy(AT_PRESENT, STORE, sizeof(STORE));
    printf("{\"event\":\"present\",\"partial\":%d,\"rect\":[%d,%d,%d,%d],\"nowait\":%d,\"late_end\":%d,\"overlap\":%d,\"mark\":%d", info->partial, info->rect.x, info->rect.y, info->rect.w, info->rect.h, info->nowait,
           info->late_end, open_nowait, mark != NULL && mark->data[0] == 1u);
    say_state();
    say_end();
    if (fail_present > 0) { --fail_present; return -1; }
    open_nowait = info->nowait;
    return 0;
}

static int p_settle(void *c, int wait, uint32_t *ended)
{
    (void)c; (void)ended;
    if (!wait && busy > 0) { --busy; return 1; }
    open_nowait = 0;
    if (fail_end > 0) { --fail_end; return -1; }
    return 0;
}

static int p_get(void *c, const char *key, void *buf, size_t cap)
{
    entry *e = find(STORE, key, 0);

    (void)c;
    if (e == NULL || (size_t)e->len > cap) { return -1; }
    memcpy(buf, e->data, (size_t)e->len);
    return e->len;
}

static int p_put(void *c, const char *key, const void *buf, size_t len)
{
    entry *e = find(STORE, key, 1);

    (void)c;
    if (e == NULL || len > sizeof(e->data)) { return -1; }
    memcpy(e->data, buf, len);
    e->len = (int)len;
    return 0;
}

static void boot(void)
{
    node_config cfg;
    node_platform plat;
    size_t need = node_fb_needed(&EDGEWEAVE_BOARD);

    node_config_defaults(&cfg);
    cfg.board = &EDGEWEAVE_BOARD;
    cfg.name = "order-test";
    cfg.token = "";
    cfg.awake_forever = 1;
    cfg.fw_version = "order-test";
    memset(&plat, 0, sizeof(plat));
    plat.net_connect = p_connect; plat.net_send = p_send; plat.net_recv = p_recv; plat.net_close = p_close;
    plat.now_ms = p_now; plat.random = p_random; plat.display_present_ex = p_present; plat.display_settle = p_settle;
    plat.store_get = p_get; plat.store_put = p_put; plat.read_sensor = p_sensor; plat.wake_reason = p_wake;
    plat.deep_sleep = p_sleep; plat.log = p_log;
    free(FB);
    FB = (uint8_t *)calloc(1, need);
    memset(&N, 0, sizeof(N));
    if (FB == NULL || node_init(&N, &cfg, &plat, FB, need) != 0) {
        fprintf(stderr, "init failed\n");
        exit(4);
    }
    busy = fail_present = fail_end = open_nowait = 0;
}

int main(void)
{
    char *line = NULL;
    size_t cap = 0;

    boot();
    while (getline(&line, &cap, stdin) > 0) {
        size_t olen = 0u;
        int rc = 0;

        line[strcspn(line, "\r\n")] = '\0';
        if (strcmp(line, "quit") == 0) {
            break;
        } else if (strcmp(line, "boot") == 0) {
            boot();
        } else if (strcmp(line, "boot_at_present") == 0) {
            memcpy(STORE, AT_PRESENT, sizeof(STORE));
            boot();
        } else if (strncmp(line, "show ", 5) == 0) {
            const char *hex = line + 5;
            size_t i, hl = strlen(hex), n = 0u;

            for (i = 0; i + 1u < hl && n < sizeof(args); i += 2u) { args[n++] = (uint8_t)(hexv(hex[i]) * 16 + hexv(hex[i + 1u])); }
            rc = node_local_call(&N, "screen", "show", args, n, out, sizeof(out), &olen);
        } else if (strcmp(line, "full") == 0) {
            present_full(&N);
        } else if (strcmp(line, "cycle") == 0) {
            rc = node_run_cycle(&N);
        } else if (strncmp(line, "nowait ", 7) == 0) {
            node_present_nowait(&N, atoi(line + 7));
        } else if (strncmp(line, "quick ", 6) == 0) {
            node_set_quick_start(&N, atoi(line + 6));
        } else if (strncmp(line, "busy ", 5) == 0) {
            busy = atoi(line + 5);
        } else if (strcmp(line, "due") == 0) {
            node_present_due_now(&N);
        } else if (strcmp(line, "finish") == 0) {
            node_present_finish(&N);
        } else if (strcmp(line, "flush") == 0) {
            rc = node_persist_flush(&N);
        } else if (strncmp(line, "fail ", 5) == 0) {
            fail_present = atoi(line + 5);
        } else if (strncmp(line, "fail_end ", 9) == 0) {
            fail_end = atoi(line + 9);
        } else if (strcmp(line, "state") != 0) {
            fprintf(stderr, "unknown command: %s\n", line);
            return 5;
        }
        printf("{\"event\":\"done\",\"rc\":%d,\"due\":%d,\"unsure\":%d,\"result_ghost\":%u,\"result_mode\":%d,\"presented\":%d", rc, N.present_due, N.panel_unsure, N.result.ghost_max, N.result.present_mode,
               N.result.presented);
        say_state();
        say_end();
    }
    free(line);
    return 0;
}
