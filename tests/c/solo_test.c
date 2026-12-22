/* solo-test: the host of one app (firmware/ew_solo) with the real node_core, runtime and package rules on a model of a small device: memory with a hard end, NOR flash (a write only clears bits, an erase sets a sector), a
 * screen that takes rows, a store. Driven by tests/test_solo.py: one command per line on stdin, one JSON answer per line.
 *   solo-test <bytes of memory> <bytes of app flash> [manifest file, name, file, name, file, ...]   (the app in the firmware)
 *   step <ms>            the app's task runs for that long (the clock is a number, nothing waits)
 *   key <n> <code>       1 down, 2 up, 3 click, 4 long
 *   temp <value> | led
 *   call <method> <hex>  sys.install as the Hub calls it: the answer, as hex
 *   remote               a picture from the Hub: is it drawn
 *   info | log | screen  what the host says; the log lines since the last time; the rows of the last picture (one digit per pixel) and how many pictures were sent
 *   full 0|1             1 = the store of the node refuses to write
 *   reboot               power off and on: memory gone, flash and store kept
 * The app's task has a stack of its own of STACK bytes with nothing behind it: running over the end is a crash, as on the device.
 *   cut <n>              the power fails at the n-th flash operation from now (that one and all after it do nothing) */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>

#include BOARD_HEADER

#include "ew_solo.h"

#define W 128
#define H 128
#define ROWS 16
#define STACK 49152u                         /* of the app's task: the frames of this machine are about three times those of a chip */
#define STACK_KEEP 16384u                    /* what the last call may still take (a line of the log goes through printf) */

/* ---- memory: every block carries its size; used + n over the end = NULL, like a heap */
static size_t mem_max, mem_used, mem_peak;
static void *m_alloc(void *c, void *p, size_t n)
{
    size_t *h = p != NULL ? (size_t *)p - 2 : NULL, old = h != NULL ? h[0] : 0;

    (void)c;
    if (n == 0) {
        mem_used -= p != NULL ? old + 16u : 0u;
        free(h);
        return NULL;
    }
    if (mem_used - (h != NULL ? old + 16u : 0u) + n + 16u > mem_max) {
        return NULL;
    }
    mem_used = mem_used - (h != NULL ? old + 16u : 0u) + n + 16u;
    mem_peak = mem_used > mem_peak ? mem_used : mem_peak;
    h = (size_t *)realloc(h, n + 16u);
    if (h == NULL) {
        exit(3);
    }
    h[0] = n;
    return h + 2;
}
static size_t m_room(void *c) { (void)c; return mem_max - mem_used; }

/* ---- flash */
static uint8_t *flash;
static size_t flash_size;
static int cut_in = -1;
static int dead(void) { return cut_in >= 0 && cut_in-- <= 0 ? (cut_in = 0, 1) : 0; }
static int f_erase(void *c, size_t off, size_t n)
{
    (void)c;
    if (off % EW_SOLO_SECTOR != 0 || n % EW_SOLO_SECTOR != 0 || off + n > flash_size) { exit(4); }
    if (dead()) { return -1; }
    memset(flash + off, 0xff, n);
    return 0;
}
static int f_write(void *c, size_t off, const void *d, size_t n)
{
    size_t i;

    (void)c;
    if (off + n > flash_size) { exit(4); }
    if (dead()) { return -1; }
    for (i = 0; i < n; ++i) {
        flash[off + i] &= ((const uint8_t *)d)[i];
    }
    return 0;
}

/* ---- the platform */
static struct { char key[32]; uint8_t v[4096]; size_t n; } kv[8];
static int p_get(void *c, const char *key, void *b, size_t cap)
{
    unsigned i;
    (void)c;
    for (i = 0; i < 8; ++i) {
        if (strcmp(kv[i].key, key) == 0) { memcpy(b, kv[i].v, kv[i].n < cap ? kv[i].n : cap); return kv[i].n <= cap ? (int)kv[i].n : -1; }
    }
    return -1;
}
static int store_full;
static unsigned store_tries;
static int p_put(void *c, const char *key, const void *b, size_t n)
{
    unsigned i;
    (void)c;
    ++store_tries;
    if (store_full) { return -1; }
    for (i = 0; i < 8; ++i) {
        if (kv[i].key[0] == '\0' || strcmp(kv[i].key, key) == 0) { snprintf(kv[i].key, sizeof(kv[i].key), "%s", key); memcpy(kv[i].v, b, n); kv[i].n = n; return 0; }
    }
    return -1;
}
static uint32_t now_ms = 1000;
static int locked, lock_twice;
static int p_connect(void *c) { (void)c; return -1; }
static int p_send(void *c, const uint8_t *b, size_t n) { (void)c; (void)b; (void)n; return -1; }
static int p_recv(void *c, uint8_t *b, size_t cap, int t) { (void)c; (void)b; (void)cap; (void)t; return -1; }
static void p_close(void *c) { (void)c; }
static uint32_t p_now(void *c) { (void)c; return now_ms; }
static int p_random(void *c, void *b, size_t n) { (void)c; memset(b, 0xa5, n); return 0; }
static int p_wake(void *c) { (void)c; return NODE_WAKE_FIRST_BOOT; }
static void p_sleep(void *c, uint32_t s) { (void)c; (void)s; }
static void p_lock(void *c) { (void)c; lock_twice += locked; locked = 1; }
static void p_unlock(void *c) { (void)c; locked = 0; }
static uint8_t screen[W * H];
static unsigned pictures;
static int p_rows(void *c, const uint8_t *px, int width, int y, int rows) { (void)c; pictures += y == 0; memcpy(screen + y * width, px, (size_t)(rows * width)); return 0; }
static int keys[16][2];
static unsigned nkeys;
static int p_key(void *c, int *key, int *code)
{
    (void)c;
    if (nkeys == 0) { return 0; }
    *key = keys[0][0];
    *code = keys[0][1];
    memmove(keys, keys + 1, --nkeys * sizeof(keys[0]));
    return 1;
}
static double temp = 21.5;
static int p_sensor(void *c, int which, double *v) { (void)c; *v = temp; return which == NODE_SENSOR_TEMP ? 0 : -1; }
static char led[24] = "off";
static int p_led(void *c, const char *color, int on) { (void)c; snprintf(led, sizeof(led), "%s", on ? color : "off"); return 0; }
static int p_clock(void *c, node_clock *o) { (void)c; memset(o, 0, sizeof(*o)); o->h = 9; o->mi = 41; o->source = "rtc"; return 0; }
static char logs[65536];
static size_t logn;
static void p_log(void *c, const char *line)
{
    const char *q;
    (void)c;
    logn += (size_t)snprintf(logs + logn, sizeof(logs) - logn, "%s\"", logn > 0 ? "," : "");
    for (q = line; *q != '\0' && logn < sizeof(logs) - 8u; ++q) {
        if (*q == '"' || *q == '\\') { logs[logn++] = '\\'; }
        logs[logn++] = (unsigned char)*q < 0x20 ? ' ' : *q;
    }
    logs[logn++] = '"';
    logs[logn] = '\0';
}

/* ---- a power cycle */
static node N;
static node_platform plat;
static node_board board;
static uint8_t band[W * ROWS];
static ew_solo *S;
static ew_app_file files[16];
static ew_app_pkg pkg;
static ew_solo_flash fl = {NULL, NULL, 0, f_erase, f_write};

/* ew_solo_step on the stack of the app's task */
static ucontext_t back, task;
static uint8_t *stack;
static int slept;
static void on_task(void) { slept = ew_solo_step(S); }
static void make_stack(void)
{
    stack = (uint8_t *)mmap(NULL, STACK + 65536u, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stack == MAP_FAILED || mprotect(stack + 65536u, STACK, PROT_READ | PROT_WRITE) != 0) { exit(8); }
    stack += 65536u;
}
static int step(void)
{
    getcontext(&task);
    task.uc_stack.ss_sp = stack;
    task.uc_stack.ss_size = STACK;
    task.uc_link = &back;
    makecontext(&task, on_task, 0);
    swapcontext(&back, &task);
    return slept;
}

static void boot(void)
{
    ew_solo_cfg c;
    node_config cfg;

    memset(&c, 0, sizeof(c));
    c.alloc = m_alloc;
    c.room = m_room;
    c.builtin = pkg.manifest != NULL ? &pkg : NULL;
    c.instr_limit = 200000;
    c.stack_end = stack + STACK_KEEP;
    if (flash_size > 0) {
        fl.map = flash;
        fl.size = flash_size;
        c.flash = &fl;
    }
    memset(&plat, 0, sizeof(plat));
    plat.net_connect = p_connect; plat.net_send = p_send; plat.net_recv = p_recv; plat.net_close = p_close;
    plat.now_ms = p_now; plat.random = p_random; plat.display_rows = p_rows; plat.store_get = p_get; plat.store_put = p_put; plat.wake_reason = p_wake; plat.deep_sleep = p_sleep;
    plat.lock = p_lock; plat.unlock = p_unlock; plat.poll_key = p_key; plat.read_sensor = p_sensor; plat.led_set = p_led; plat.clock_now = p_clock; plat.log = p_log;
    board = EDGEWEAVE_BOARD;
    node_config_defaults(&cfg);
    cfg.board = &board;
    cfg.name = "solo-test";
    cfg.token = "";
    cfg.awake_forever = 1;
    cfg.fw_version = "solo-test";
    if ((S = ew_solo_new(&c)) == NULL) { exit(5); }
    ew_solo_attach(S, &plat);
    if (node_init(&N, &cfg, &plat, band, sizeof(band)) != 0) { exit(6); }
    ew_solo_start(S, &N);
}

static uint8_t *load(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b = (uint8_t *)malloc(1u << 20);

    if (f == NULL || b == NULL) { exit(2); }
    *n = fread(b, 1, 1u << 20, f);
    fclose(f);
    return b;
}

int main(int argc, char **argv)
{
    static char line[70000];
    static uint8_t in[32768], out[1536];
    int i;

    if (argc < 3) { return 2; }
    mem_max = strtoul(argv[1], NULL, 0);
    flash_size = strtoul(argv[2], NULL, 0);
    flash = (uint8_t *)malloc(flash_size + 1u);
    memset(flash, 0xff, flash_size + 1u);
    if (argc > 3) {
        pkg.manifest = load(argv[3], &pkg.manifest_len);
        for (i = 4; i + 1 < argc; i += 2) {
            files[pkg.nfiles].path = argv[i];
            files[pkg.nfiles].data = load(argv[i + 1], &files[pkg.nfiles].len);
            ++pkg.nfiles;
        }
        pkg.files = files;
    }
    make_stack();
    boot();
    while (fgets(line, sizeof(line), stdin) != NULL) {
        char *cmd = strtok(line, " \n"), *a = strtok(NULL, " \n"), *b = strtok(NULL, " \n");

        if (cmd == NULL) { continue; }
        if (strcmp(cmd, "step") == 0) {
            const uint32_t end = now_ms + (uint32_t)atoi(a);
            do {
                int ms = step();
                now_ms += ms > 0 ? (uint32_t)ms : 1u;
            } while ((int32_t)(end - now_ms) > 0);
            printf("{}\n");
        } else if (strcmp(cmd, "key") == 0) {
            keys[nkeys][0] = atoi(a);
            keys[nkeys++][1] = atoi(b);
            printf("{}\n");
        } else if (strcmp(cmd, "node_keys") == 0) {                  /* what the node would publish */
            int k, c;
            printf("[");
            for (i = 0; plat.poll_key(NULL, &k, &c); ++i) { printf("%s[%d,%d]", i > 0 ? "," : "", k, c); }
            printf("]\n");
        } else if (strcmp(cmd, "temp") == 0) {
            temp = atof(a);
            printf("{}\n");
        } else if (strcmp(cmd, "led") == 0) {
            printf("\"%s\"\n", led);
        } else if (strcmp(cmd, "call") == 0) {
            size_t n = 0, on = 0, k;
            int rc;
            for (; b != NULL && b[2 * n] != '\0' && n < sizeof(in); ++n) { unsigned v; (void)sscanf(b + 2 * n, "%2x", &v); in[n] = (uint8_t)v; }
            p_lock(NULL);
            rc = plat.ext_call != NULL ? plat.ext_call(NULL, "sys.install", a, in, n, out, sizeof(out), &on) : -2;
            p_unlock(NULL);
            printf("{\"rc\":%d,\"hex\":\"", rc);
            for (k = 0; k < on; ++k) { printf("%02x", out[k]); }
            printf("\"}\n");
        } else if (strcmp(cmd, "remote") == 0) {
            printf("%s\n", plat.scene_gate(NULL, NODE_ORIGIN_REMOTE) == NODE_GATE_PASS ? "true" : "false");
        } else if (strcmp(cmd, "info") == 0) {
            static const char *const ST[] = {"empty", "running", "stopped", "refused", "installing"};
            ew_solo_info x;
            char why[260];
            size_t k, j = 0;
            ew_solo_get(S, &x);
            for (k = 0; x.why[k] != '\0'; ++k) { if (x.why[k] == '"' || x.why[k] == '\\') { why[j++] = '\\'; } why[j++] = x.why[k] == '\n' ? ' ' : x.why[k]; }
            why[j] = '\0';
            printf("{\"state\":\"%s\",\"app\":\"%s\",\"why\":\"%s\",\"max\":%zu,\"limit\":%zu,\"used\":%zu,\"peak\":%zu,\"mem\":%zu,\"mem_peak\":%zu,\"lock_twice\":%d}\n", ST[x.state], x.app, why, x.app_max, x.limit, x.used, x.peak, mem_used, mem_peak, lock_twice);
        } else if (strcmp(cmd, "log") == 0) {
            printf("[%s]\n", logs);
            logn = 0;
            logs[0] = '\0';
        } else if (strcmp(cmd, "screen") == 0) {
            printf("{\"pictures\":%u,\"px\":\"", pictures);
            for (i = 0; i < W * H; ++i) { putchar('0' + screen[i]); }
            printf("\"}\n");
        } else if (strcmp(cmd, "full") == 0) {
            store_full = atoi(a);
            printf("{\"tries\": %u}\n", store_tries);
        } else if (strcmp(cmd, "reboot") == 0) {
            S = NULL;
            mem_used = 0;                                            /* what was allocated is lost with the power (leaked here on purpose) */
            cut_in = -1;
            boot();
            printf("{}\n");
        } else if (strcmp(cmd, "free") == 0) {
            ew_solo_free(S);
            printf("%zu\n", mem_used);
            return 0;
        } else if (strcmp(cmd, "cut") == 0) {
            cut_in = atoi(a);
            printf("{}\n");
        } else {
            return 7;
        }
        fflush(stdout);
    }
    return 0;
}
