#define _POSIX_C_SOURCE 200809L
/*
 * node-crash-test: sys.firmware.last_crash / ack_crash and the way the manifest declares them, on a fake platform (the SDK's own board fixture).
 * The crash record lives outside the node (like the coredump partition of a board): a "boot" command makes a new node on top of it.
 * Reads commands from stdin, prints one JSON line per command for tests/test_node_crash.py:
 *   boot hooks|nohooks         a new node; "nohooks" gives it no crash_last / crash_ack (a board that keeps no crash record)
 *   crash <id> <same> <n>      a crash happens: the record becomes id, same_image (1 / 0 / -1), n lines ("line <k> of <id>"); a new crash replaces the old one
 *   last                       node_local_call fw.last_crash: the reply (the result map) as hex
 *   ack <id>                   node_local_call fw.ack_crash with this id: the reply as hex
 *   ack_noargs                 fw.ack_crash with no id
 *   manifest                   the methods the manifest declares for sys.firmware (what the Hub reads)
 *   record                     what the record holds now (id, lines), and how many times crash_last / crash_ack ran
 *   quit
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "node_core.c"

#include BOARD_HEADER

static node N;
static uint8_t *FB;
static uint8_t out[4096], buf[NODE_RPC_MAX];

static struct { uint32_t id; int same; unsigned n; } REC;
static unsigned last_calls, ack_calls;
static int fail_read, fail_ack;

static void jbegin(const char *ev) { printf("{\"event\":\"%s\"", ev); }
static void jend(void) { printf("}\n"); fflush(stdout); }

static int p_ota_begin(void *c, uint32_t n) { (void)c; (void)n; return -1; }
static int p_ota_write(void *c, uint32_t off, const uint8_t *b, size_t n) { (void)c; (void)off; (void)b; (void)n; return -1; }
static int p_ota_one(void *c) { (void)c; return -1; }
static int p_connect(void *c) { (void)c; return -1; }
static int p_send(void *c, const uint8_t *b, size_t n) { (void)c; (void)b; (void)n; return -1; }
static int p_recv(void *c, uint8_t *b, size_t cap, int t) { (void)c; (void)b; (void)cap; (void)t; return -1; }
static void p_close(void *c) { (void)c; }
static uint32_t p_now(void *c) { (void)c; return 1u; }
static int p_random(void *c, void *b, size_t n) { (void)c; memset(b, 0xa5, n); return 0; }
static int p_wake(void *c) { (void)c; return NODE_WAKE_FIRST_BOOT; }
static int p_sensor(void *c, int which, double *v) { (void)c; (void)which; (void)v; return -1; }
static int p_present(void *c, const uint8_t *fb, int w, int h, const node_present *info) { (void)c; (void)fb; (void)w; (void)h; (void)info; return 0; }
static void p_sleep(void *c, uint32_t s) { (void)c; (void)s; }
static int p_get(void *c, const char *key, void *b, size_t cap) { (void)c; (void)key; (void)b; (void)cap; return -1; }
static int p_put(void *c, const char *key, const void *b, size_t len) { (void)c; (void)key; (void)b; (void)len; return 0; }

static int p_crash_last(void *c, node_crash *o)
{
    unsigned k;

    (void)c;
    ++last_calls;
    if (fail_read) { return -1; }
    if (REC.id == 0u) { return 0; }
    o->id = REC.id;
    o->same_image = REC.same;
    o->count = REC.n;                                        /* may claim more than fits: node_core must clamp it */
    for (k = 0; k < REC.n && k < NODE_CRASH_LINES; ++k) { snprintf(o->lines[k], NODE_CRASH_LINE, "line %u of %u", k, (unsigned)REC.id); }
    return 1;
}

static int p_crash_ack(void *c, uint32_t id)
{
    (void)c;
    ++ack_calls;
    if (fail_ack) { return -1; }
    if (REC.id == 0u || REC.id != id) { return 0; }
    memset(&REC, 0, sizeof(REC));
    return 1;
}

static void boot(int hooks)
{
    node_config cfg;
    node_platform plat;
    size_t fb_bytes = node_fb_needed(&EDGEWEAVE_BOARD);

    node_config_defaults(&cfg);
    cfg.board = &EDGEWEAVE_BOARD;
    cfg.name = "crash-test";
    cfg.token = "";
    cfg.trust_unproven_hub = 1;      /* no key here, and the calls "from the Hub" of this driver are about the firmware and Debug Mode: said on purpose (node_core.h) */
    cfg.awake_forever = 1;
    cfg.fw_version = "crash-test";
    memset(&plat, 0, sizeof(plat));
    plat.net_connect = p_connect; plat.net_send = p_send; plat.net_recv = p_recv; plat.net_close = p_close;
    plat.now_ms = p_now; plat.random = p_random; plat.display_present_ex = p_present;
    plat.store_get = p_get; plat.store_put = p_put; plat.read_sensor = p_sensor; plat.wake_reason = p_wake;
    plat.deep_sleep = p_sleep;
    plat.ota_begin = p_ota_begin; plat.ota_write = p_ota_write; plat.ota_finish = p_ota_one; plat.ota_boot_factory = p_ota_one;      /* a board with two slots and a rescue image: it declares every method of sys.firmware */
    if (hooks) { plat.crash_last = p_crash_last; plat.crash_ack = p_crash_ack; }
    free(FB);
    FB = (uint8_t *)calloc(1, fb_bytes);
    memset(&N, 0, sizeof(N));
    if (FB == NULL || node_init(&N, &cfg, &plat, FB, fb_bytes) != 0) {
        fprintf(stderr, "init failed\n");
        exit(4);
    }
}

static void print_hex(const uint8_t *p, size_t n)
{
    size_t i;

    for (i = 0; i < n; ++i) { printf("%02x", p[i]); }
}

static void call(const char *event, const char *method, const uint8_t *args, size_t alen)
{
    size_t olen = 0u;
    int rc = node_local_call(&N, "fw", method, args, alen, out, sizeof(out), &olen);

    jbegin(event);
    printf(",\"rc\":%d,\"reply\":\"", rc);
    print_hex(out, olen);
    printf("\"");
    jend();
}

int main(void)
{
    char *line = NULL;
    size_t cap = 0;

    boot(1);
    while (getline(&line, &cap, stdin) > 0) {
        unsigned id;
        int same, n;

        line[strcspn(line, "\r\n")] = '\0';
        if (strcmp(line, "quit") == 0) {
            break;
        } else if (strcmp(line, "boot hooks") == 0 || strcmp(line, "boot nohooks") == 0) {
            boot(strcmp(line, "boot hooks") == 0);
            jbegin("boot"); jend();
        } else if (sscanf(line, "crash %u %d %d", &id, &same, &n) == 3) {
            REC.id = id; REC.same = same; REC.n = (unsigned)n;
            jbegin("crash"); jend();
        } else if (strcmp(line, "fail_read") == 0) {
            fail_read = 1;
        } else if (strcmp(line, "fail_ack") == 0) {
            fail_ack = 1;
        } else if (strcmp(line, "last") == 0) {
            call("last", "last_crash", NULL, 0u);
        } else if (sscanf(line, "ack %u", &id) == 1) {
            ncbor_w w;

            ncbor_w_init(&w, buf, sizeof(buf));
            ncbor_w_map(&w, 1);
            ncbor_w_text(&w, "id");
            ncbor_w_uint(&w, id);
            call("ack", "ack_crash", buf, w.len);
        } else if (strcmp(line, "ack_noargs") == 0) {
            call("ack", "ack_crash", NULL, 0u);
        } else if (strcmp(line, "manifest") == 0) {
            uint8_t m[2048];
            size_t len = build_manifest(&N, m, sizeof(m));

            jbegin("manifest");
            printf(",\"len\":%u,\"hex\":\"", (unsigned)len);
            print_hex(m, len);
            printf("\"");
            jend();
        } else if (strcmp(line, "record") == 0) {
            jbegin("record");
            printf(",\"id\":%u,\"last_calls\":%u,\"ack_calls\":%u", (unsigned)REC.id, last_calls, ack_calls);
            jend();
        }
    }
    free(line);
    return 0;
}
