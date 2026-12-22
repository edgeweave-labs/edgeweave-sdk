#define _POSIX_C_SOURCE 200809L
/*
 * node-persist-test: how node_core keeps the picture of the panel (RAM baseline, deferred store, marker) on a fake platform.
 * The board is the SDK's own fixture (tests/fixtures/boards/test-epaper-mono.toml; node-persist-lit-test: test-solo.toml, a screen that lights itself), nothing is connected. The flash store (key -> bytes) lives
 * outside the node, so a "boot" command makes a new node on top of the same store, the way a reboot does.
 * Reads commands from stdin, prints one JSON line per command (and one per store write, panel refresh and log line) for tests/test_node_persist.py:
 *   boot                    a new node on the current store (a reboot)
 *   boot_at_present         a reboot from the store as it was when the panel started its LAST refresh (the power failed in the refresh)
 *   show <hex>              node_local_call display.scene.show with these CBOR args
 *   flush                   node_persist_flush
 *   full_draw x y w h       what a sleeping screen's hold does: black rectangle into the framebuffer, then present_full (a whole-page refresh at once)
 *   restore                 a local call that changes nothing (a snapshot of the screen): the first call after a boot restores the picture from the store
 *   pending                 node_persist_pending
 *   cycle                   node_run_cycle (the hub is unreachable: the round fails and the node sleeps)
 *   compare                 is the RAM baseline (and the ledger) what the store holds
 *   store                   what is on flash: lengths, marker, counters
 *   fail_fb <n>             the next n writes of "fb" fail
 *   hook_show <hex>         when the next write of "fb" starts, a show happens (a present racing the flush)
 *   step <ms>               the fake clock advances this much on every read
 *   no_room                 the next boot gives the node only width*height bytes
 *   deep <0|1>              the next boot is a node that sleeps between two rounds (1), its RAM gone afterwards, or one that stays awake (0, the default)
 *   px <x> <y>              one pixel of the framebuffer
 *   quit
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "node_core.c"             /* the whole core in this translation unit: the driver reaches present_full, which is static */

#include BOARD_HEADER

#define MAXKEYS 8
typedef struct {
    char key[16];
    uint8_t data[4096];
    int len;
} entry;

static node N;
static uint8_t *FB;
static size_t fb_bytes;
static entry STORE[MAXKEYS], AT_PRESENT[MAXKEYS];
static int deep, have_at_present, lock_depth, fail_fb, no_room, in_hook;
static uint32_t clock_ms, step_ms = 1u;
static int gets_fb, puts_fb, puts_state, puts_mark, presents;
static char hook_hex[8192];
static uint8_t args[NODE_RPC_MAX], out[4096];

static void jbegin(const char *ev) { printf("{\"event\":\"%s\"", ev); }
static void jend(void) { printf("}\n"); fflush(stdout); }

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

static size_t unhex(const char *hex, uint8_t *dst, size_t cap)
{
    size_t n = 0u, hl = strlen(hex), i;

    for (i = 0; i + 1u < hl && n < cap; i += 2u) { dst[n++] = (uint8_t)(hexv(hex[i]) * 16 + hexv(hex[i + 1u])); }
    return n;
}

static void do_show(const char *hex)
{
    size_t alen = unhex(hex, args, sizeof(args)), olen = 0u;
    int rc = node_local_call(&N, "screen", "show", args, alen, out, sizeof(out), &olen);

    jbegin("show");
    printf(",\"rc\":%d", rc);
    jend();
}

/* ---- the fake platform */
static int p_connect(void *c) { (void)c; return -1; }
static int p_send(void *c, const uint8_t *b, size_t n) { (void)c; (void)b; (void)n; return -1; }
static int p_recv(void *c, uint8_t *b, size_t cap, int t) { (void)c; (void)b; (void)cap; (void)t; return -1; }
static void p_close(void *c) { (void)c; }
static uint32_t p_now(void *c) { (void)c; clock_ms += step_ms; return clock_ms; }
static int p_random(void *c, void *b, size_t n) { (void)c; memset(b, 0xa5, n); return 0; }
static int p_wake(void *c) { (void)c; return NODE_WAKE_FIRST_BOOT; }
static int p_sensor(void *c, int which, double *v) { (void)c; (void)which; (void)v; return -1; }
static void p_lock(void *c) { (void)c; ++lock_depth; }
static void p_unlock(void *c) { (void)c; --lock_depth; }

static void p_log(void *c, const char *line)
{
    char esc[200];
    size_t i, j = 0u;

    (void)c;
    for (i = 0; line[i] != '\0' && j + 2u < sizeof(esc); ++i) {
        if (line[i] == '"' || line[i] == '\\') { esc[j++] = '\\'; }
        esc[j++] = line[i];
    }
    esc[j] = '\0';
    jbegin("log");
    printf(",\"line\":\"%s\"", esc);
    jend();
}

static void p_sleep(void *c, uint32_t s) { (void)c; (void)s; jbegin("deep_sleep"); jend(); }

static int p_present(void *c, const uint8_t *fb, int w, int h, const node_present *info)
{
    (void)c; (void)fb; (void)w; (void)h;
    memcpy(AT_PRESENT, STORE, sizeof(STORE));          /* what flash holds the moment the panel starts to change */
    have_at_present = 1;
    ++presents;
    jbegin("present");
    printf(",\"partial\":%d,\"rect\":[%d,%d,%d,%d],\"ghost\":%u,\"lock_depth\":%d", info->partial, info->rect.x, info->rect.y, info->rect.w, info->rect.h, info->ghost, lock_depth);
    printf(",\"marker_on_flash\":%d", find(STORE, "fbmark", 0) != NULL && find(STORE, "fbmark", 0)->data[0] == 1u);
    jend();
    return 0;
}

static int p_get(void *c, const char *key, void *buf, size_t cap)
{
    entry *e = find(STORE, key, 0);

    (void)c;
    if (strcmp(key, "fb") == 0) { ++gets_fb; }
    if (e == NULL || (size_t)e->len > cap) { return -1; }
    memcpy(buf, e->data, (size_t)e->len);
    return e->len;
}

static int p_put(void *c, const char *key, const void *buf, size_t len)
{
    entry *e;

    (void)c;
    if (strcmp(key, "fb") == 0) {
        ++puts_fb;
        jbegin("put");
        printf(",\"key\":\"fb\",\"len\":%u,\"lock_depth\":%d", (unsigned)len, lock_depth);
        jend();
        if (hook_hex[0] != '\0' && !in_hook) {         /* a refresh happens while the slow write is running */
            char hex[sizeof(hook_hex)];

            snprintf(hex, sizeof(hex), "%s", hook_hex);
            hook_hex[0] = '\0';
            in_hook = 1;
            do_show(hex);
            in_hook = 0;
        }
        if (fail_fb > 0) { --fail_fb; return -1; }
    } else {
        if (strcmp(key, "state") == 0) { ++puts_state; }
        if (strcmp(key, "fbmark") == 0) { ++puts_mark; }
        jbegin("put");
        printf(",\"key\":\"%s\",\"len\":%u,\"value\":%u", key, (unsigned)len, len > 0u ? ((const uint8_t *)buf)[0] : 0u);
        jend();
    }
    if (len > sizeof(e->data)) { return -1; }
    e = find(STORE, key, 1);
    if (e == NULL) { return -1; }
    memcpy(e->data, buf, len);
    e->len = (int)len;
    return 0;
}

static void boot(void)
{
    node_config cfg;
    node_platform plat;

    node_config_defaults(&cfg);
    cfg.board = &EDGEWEAVE_BOARD;
    cfg.name = "persist-test";
    cfg.token = "";
    cfg.deep = deep;
    cfg.awake_forever = !deep;
    cfg.fw_version = "persist-test";
    memset(&plat, 0, sizeof(plat));
    plat.net_connect = p_connect; plat.net_send = p_send; plat.net_recv = p_recv; plat.net_close = p_close;
    plat.now_ms = p_now; plat.random = p_random; plat.display_present_ex = p_present;
    plat.store_get = p_get; plat.store_put = p_put; plat.read_sensor = p_sensor; plat.wake_reason = p_wake;
    plat.deep_sleep = p_sleep; plat.lock = p_lock; plat.unlock = p_unlock; plat.log = p_log;
    free(FB);
    fb_bytes = no_room ? (size_t)EDGEWEAVE_BOARD.scene.width * (size_t)EDGEWEAVE_BOARD.scene.height : node_fb_needed(&EDGEWEAVE_BOARD);
    no_room = 0;
    FB = (uint8_t *)calloc(1, fb_bytes);
    memset(&N, 0, sizeof(N));
    if (FB == NULL || node_init(&N, &cfg, &plat, FB, fb_bytes) != 0) {
        fprintf(stderr, "init failed\n");
        exit(4);
    }
    gets_fb = puts_fb = puts_state = puts_mark = presents = 0;
}

static size_t packed_bytes(void)
{
    size_t px = (size_t)EDGEWEAVE_BOARD.scene.width * (size_t)EDGEWEAVE_BOARD.scene.height;

    return (px * bpp_of(&EDGEWEAVE_BOARD) + 7u) / 8u;
}

int main(void)
{
    char *line = NULL;
    size_t cap = 0;

    boot();
    while (getline(&line, &cap, stdin) > 0) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strcmp(line, "quit") == 0) {
            break;
        } else if (strcmp(line, "boot") == 0) {
            boot();
            jbegin("boot"); jend();
        } else if (strcmp(line, "boot_at_present") == 0) {
            if (have_at_present) { memcpy(STORE, AT_PRESENT, sizeof(STORE)); }
            boot();
            jbegin("boot"); printf(",\"from_present\":%d", have_at_present); jend();
        } else if (strncmp(line, "show ", 5) == 0) {
            do_show(line + 5);
        } else if (strcmp(line, "flush") == 0) {
            int rc = node_persist_flush(&N);

            jbegin("flush"); printf(",\"rc\":%d,\"pending\":%d,\"lock_depth\":%d", rc, node_persist_pending(&N), lock_depth); jend();
        } else if (strncmp(line, "full_draw ", 10) == 0) {
            int x, y, w, h, i, j;

            if (sscanf(line + 10, "%d %d %d %d", &x, &y, &w, &h) == 4) {
                size_t olen = 0u;

                (void)node_local_call(&N, "screen", "snapshot", NULL, 0u, out, sizeof(out), &olen);   /* the first call restores the picture */
                for (j = y; j < y + h; ++j) {
                    for (i = x; i < x + w; ++i) { N.fb[j * EDGEWEAVE_BOARD.scene.width + i] = 1u; }
                }
                present_full(&N);
            }
            jbegin("full_draw"); jend();
        } else if (strcmp(line, "restore") == 0) {
            size_t olen = 0u;
            int rc = node_local_call(&N, "screen", "snapshot", NULL, 0u, out, sizeof(out), &olen);

            jbegin("restore"); printf(",\"rc\":%d", rc); jend();
        } else if (strcmp(line, "pending") == 0) {
            jbegin("pending"); printf(",\"pending\":%d", node_persist_pending(&N)); jend();
        } else if (strcmp(line, "cycle") == 0) {
            int rc = node_run_cycle(&N);

            jbegin("cycle"); printf(",\"rc\":%d", rc); jend();
        } else if (sscanf(line, "deep %d", &deep) == 1) {
            jbegin("deep"); jend();
        } else if (strncmp(line, "px ", 3) == 0) {
            int x = 0, y = 0;

            (void)sscanf(line + 3, "%d %d", &x, &y);
            jbegin("px"); printf(",\"v\":%d", FB[y * EDGEWEAVE_BOARD.scene.width + x]); jend();
        } else if (strcmp(line, "compare") == 0) {
            entry *fb = find(STORE, "fb", 0);
            size_t pk = packed_bytes(), led = node_ghost_bytes(&N.ghost);
            uint8_t ledger[256];
            int base_eq = fb != NULL && N.base != NULL && (size_t)fb->len >= pk && memcmp(fb->data, N.base, pk) == 0;
            int led_eq = 0;

            if (fb != NULL && led <= sizeof(ledger) && (size_t)fb->len == pk + led) {
                node_ghost_pack(&N.ghost, ledger);
                led_eq = memcmp(fb->data + pk, ledger, led) == 0;
            }
            jbegin("compare"); printf(",\"base_equals_store\":%d,\"ledger_equals_store\":%d", base_eq, led_eq); jend();
        } else if (strcmp(line, "store") == 0) {
            entry *fb = find(STORE, "fb", 0), *mk = find(STORE, "fbmark", 0);

            jbegin("store");
            printf(",\"fb_len\":%d,\"mark\":%d,\"gets_fb\":%d,\"puts_fb\":%d,\"puts_state\":%d,\"puts_mark\":%d,\"presents\":%d,\"pending\":%d,\"stale\":%d,\"panel_unsure\":%d",
                   fb != NULL ? fb->len : -1, mk != NULL ? mk->data[0] : -1, gets_fb, puts_fb, puts_state, puts_mark, presents, N.persist_dirty, N.store_stale, N.panel_unsure);
            printf(",\"packed\":%u,\"needed\":%u", (unsigned)packed_bytes(), (unsigned)node_fb_needed(&EDGEWEAVE_BOARD));
            jend();
        } else if (strncmp(line, "fail_fb ", 8) == 0) {
            fail_fb = atoi(line + 8);
        } else if (strncmp(line, "hook_show ", 10) == 0) {
            snprintf(hook_hex, sizeof(hook_hex), "%s", line + 10);
        } else if (strncmp(line, "step ", 5) == 0) {
            step_ms = (uint32_t)atoi(line + 5);
        } else if (strcmp(line, "no_room") == 0) {
            no_room = 1;
        } else if (strcmp(line, "ghost") == 0) {
            unsigned max_all = 0u, max_touched = 0u;
            node_rect all;

            all.x = 0; all.y = 0; all.w = EDGEWEAVE_BOARD.scene.width; all.h = EDGEWEAVE_BOARD.scene.height;
            node_ghost_summary(&N.ghost, &all, &max_all, &max_touched);
            jbegin("ghost"); printf(",\"max\":%u", max_all); jend();
        }
    }
    free(line);
    return 0;
}
