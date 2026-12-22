#define _POSIX_C_SOURCE 200809L
/*
 * node-trial-test: sys.firmware.trial_log / ack_trial_log through the real node_core, with the real trial log store (firmware/ew_system/ew_triallog.c) on a NOR flash model that lives outside
 * the node (like the flash of a board: a "boot" command makes a new node on top of it) and a fake remote log. Reads commands from stdin, prints one JSON line per command for tests/test_node_trial.py:
 *   boot hooks|nohooks|crashonly <reset>   a new node (and a new store over the same flash, told the reset reason of this boot); "nohooks" gives it no trial hooks (a board that keeps no
 *                              trial log), "crashonly" gives it only the crash hooks (a board of the version before this one)
 *   begin <version> <app>      this boot is a trial: the store starts a new log
 *   log <n> <tag>              n lines go into the remote log ("<tag> line <k>")
 *   pump <now_ms> <force>      what the board's background task does
 *   validate                   the image was marked valid (what ota_mark_valid does)
 *   trial <offset>             node_local_call fw.trial_log: the reply as hex
 *   ack <id>, ack_noargs       fw.ack_trial_log
 *   manifest                   the methods the manifest declares for sys.firmware
 *   flash                      what the flash was asked to do so far (programs, erases, bytes) and a checksum of its content
 *   fail read|write|none       make the flash fail
 *   tear <done>                the power went while the last page of the log was programmed: its first <done> bytes are there, of the next three one cell that was to become 0 still reads 1, the rest was not reached
 * The trial deadline and the reasons a round did not connect (tests/test_node_trial_deadline.py): the node's own settings and clocks are scripted here, the store is the real one.
 *   trialcfg <windows> <busy 0|1>   the settings of the next "boot" (node_config.trial_windows; the platform's trial_busy answer); the node's log goes into the remote log from now on
 *   busy <0|1>                 what trial_busy answers from now on (the owner is using the device)
 *   pending <0|1>              the next boot starts as a trial image (ota_info says pending) and the store begins a log
 *   now <ms>                  the platform's now_ms
 *   reason <code>              what net_fail answers (a contract FailCode name)
 *   detail <0|1>               whether the next "boot" gives the platform's net_fail_detail (the step and the raw code of why net_connect failed); step <name>, raw <n>: what it answers (a contract FailStep name)
 *   connect <0|1>              net_connect succeeds (1; the session then fails because nothing can be sent: node_core's own step) or fails (0, the default)
 *   power <has_win 0|1> <syncs_ok> <ip list "ms:direct,ms:direct" or "-">   the platform's power record for the next "boot": the window fields it reports (0: a platform that does not report them)
 *   window <id>                the next "boot" gives the platform's net_window and it answers this id (the radio's window the round is in); without this command the platform has no such hook
 *   accept, revert             the owner's answer to "the new image has not reached the Hub" (node_trial_accept, node_trial_revert): the result and the counters
 *   gate <0|1>                 what the platform's net_gate answers from now on (0: the radio is off on purpose, 1: it is on; the default is 1)
 *   sleeper <awake s> <wait 0|1> <round ms>   the next "boot" is a node that sleeps between two rounds (config.deep; trial_awake_s; the platform gives wait_ms or not) and every attempt to connect takes that long.
 *                              On such a node "cycle" ends with the boot: a restart or a deep sleep does not come back; `end` says which it was
 *   mark_fails <n>             the next n times the platform cannot mark the image valid (plat.ota_mark_valid fails)
 *   valid_after <n>            the Hub accepts the image (here: node_trial_accept) during the n-th pause between two rounds
 *   ontrial                    node_on_trial
 *   cycle                      node_run_cycle once (net_connect fails); prints how many restarts there were, how many times net_connect was called and the counters
 *   woke                       publish_woke: the payload that went to the local subscribers, as hex
 *   quit
 */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "node_core.c"
#include "../../firmware/ew_system/ew_triallog.c"
#include "../../firmware/ew_system/ew_triallog_node.h"

#include BOARD_HEADER

#define FLASH_BYTES (7u * EW_TL_SECTOR)

static node N;
static uint8_t *FB;
static uint8_t out[4096], buf[NODE_RPC_MAX];

static uint8_t FLASH[FLASH_BYTES];
static unsigned programs, erases;
static uint32_t last_off, last_n;                             /* the last program outside the first sector (the header of the store): a page of the log */
static unsigned long program_bytes;
static int fail_mode;                                         /* 0 none, 1 read, 2 write */
static ew_tl TL;
static ew_tl_node_source SRC;

static struct { uint32_t seq; char text[96]; } LOG[512];
static unsigned nlog;
static uint32_t lognext = 1u;

static void jbegin(const char *ev) { printf("{\"event\":\"%s\"", ev); }
static void jend(void) { printf("}\n"); fflush(stdout); }

static uint32_t now_t = 1u;
static int conn_reason, cfg_busy, cfg_pending, capture_log;
static uint32_t cfg_windows;
static int win_hook;
static uint32_t win_id;
static unsigned valid_marks;
static int mark_fails;                                   /* the next n times the bootloader cannot be told that the image is good */
static unsigned restarts;
static char woke_hex[2048];

static int gate_on = 1;
static unsigned connects;
static int connect_ok;
static int p_ota_begin(void *c, uint32_t n) { (void)c; (void)n; return -1; }
static int p_ota_write(void *c, uint32_t off, const uint8_t *b, size_t n) { (void)c; (void)off; (void)b; (void)n; return -1; }
static int p_ota_one(void *c) { (void)c; return -1; }
static int sleeper, has_wait, valid_after;               /* a node that sleeps: a restart and a deep sleep end the boot */
static uint32_t awake_s, round_ms, slept_s;
static unsigned waits;
static jmp_buf boot_over;
static const char *ended = "";
static int p_connect(void *c) { (void)c; ++connects; now_t += round_ms; return connect_ok ? 0 : -1; }
static int p_net_gate(void *c, int timeout_ms) { (void)c; (void)timeout_ms; return gate_on; }
static int p_net_fail(void *c) { (void)c; return conn_reason; }
static int detail_cfg, conn_step, conn_raw;
static int p_net_fail_detail(void *c, int *step, int *raw) { (void)c; *step = conn_step; *raw = conn_raw; return 0; }
static int power_cfg, power_ok;
static unsigned power_ip_n;
static unsigned power_ip_ms[8];
static int power_ip_direct[8];
static int p_power_record(void *c, node_power_record *o)
{
    unsigned i;

    (void)c;
    memset(o, 0, sizeof(*o));
    o->mv = 3700u; o->pct = 80; o->vbus = -1; o->syncs = 5u;
    o->has_win = 1;
    o->syncs_ok = (uint32_t)power_ok;
    o->ip_n = power_ip_n;
    for (i = 0; i < power_ip_n; ++i) { o->ip_ms[i] = power_ip_ms[i]; o->ip_direct[i] = power_ip_direct[i]; }
    return 0;
}
static int p_power_record_none(void *c, node_power_record *o)
{
    (void)c;
    memset(o, 0, sizeof(*o));
    o->mv = 3700u; o->pct = 80; o->vbus = -1; o->syncs = 5u;      /* a platform of the version before: no window fields */
    return 0;
}
static uint32_t p_net_window(void *c) { (void)c; return win_id; }
static int p_trial_busy(void *c) { (void)c; return cfg_busy; }
static int p_send(void *c, const uint8_t *b, size_t n) { (void)c; (void)b; (void)n; return -1; }
static int p_recv(void *c, uint8_t *b, size_t cap, int t) { (void)c; (void)b; (void)cap; (void)t; return -1; }
static void p_close(void *c) { (void)c; }
static uint32_t p_now(void *c) { (void)c; return now_t; }
static int p_random(void *c, void *b, size_t n) { (void)c; memset(b, 0xa5, n); return 0; }
static int p_wake(void *c) { (void)c; return NODE_WAKE_FIRST_BOOT; }
static int p_sensor(void *c, int which, double *v) { (void)c; (void)which; (void)v; return -1; }
static int p_present(void *c, const uint8_t *fb, int w, int h, const node_present *info) { (void)c; (void)fb; (void)w; (void)h; (void)info; return 0; }
static void p_sleep(void *c, uint32_t s) { (void)c; slept_s = s; if (sleeper) { ended = "deep_sleep"; longjmp(boot_over, 1); } }
static void p_wait(void *c, uint32_t ms);
static int p_get(void *c, const char *key, void *b, size_t cap) { (void)c; (void)key; (void)b; (void)cap; return -1; }
static int p_put(void *c, const char *key, const void *b, size_t len) { (void)c; (void)key; (void)b; (void)len; return 0; }

/* the NOR flash model: a program only turns 1 into 0, a page is programmed once between erases */
static uint8_t page_programmed[FLASH_BYTES / EW_TL_PAGE];

static int f_read(void *c, uint32_t off, void *b, size_t n)
{
    (void)c;
    if (fail_mode == 1 || off + n > FLASH_BYTES) { return -1; }
    memcpy(b, FLASH + off, n);
    return 0;
}

static int f_write(void *c, uint32_t off, const void *b, size_t n)
{
    const uint8_t *p = (const uint8_t *)b;
    size_t i;

    (void)c;
    if (fail_mode == 2 || off + n > FLASH_BYTES || off / EW_TL_PAGE != (off + n - 1u) / EW_TL_PAGE || page_programmed[off / EW_TL_PAGE]) { return -1; }
    for (i = 0; i < n; ++i) {
        if ((FLASH[off + i] & p[i]) != p[i]) { return -1; }
        FLASH[off + i] = p[i];
    }
    page_programmed[off / EW_TL_PAGE] = 1;
    if (off >= EW_TL_SECTOR) { last_off = off; last_n = (uint32_t)n; }
    ++programs;
    program_bytes += n;
    return 0;
}

static int f_erase(void *c, uint32_t off)
{
    (void)c;
    if (fail_mode == 2 || off % EW_TL_SECTOR != 0u || off + EW_TL_SECTOR > FLASH_BYTES) { return -1; }
    memset(FLASH + off, 0xff, EW_TL_SECTOR);
    memset(page_programmed + off / EW_TL_PAGE, 0, EW_TL_SECTOR / EW_TL_PAGE);
    ++erases;
    return 0;
}

/* the remote log: sys.log.tail's rules in short (lines after a cursor, one NUL after each) */
static int p_log_tail(void *c, int has_after, uint32_t after, uint32_t epoch, uint32_t max_lines, char *text, size_t cap, node_logline *lines, uint32_t lines_cap, node_logread *res)
{
    unsigned i;
    size_t pos = 0u;

    (void)c; (void)epoch;
    memset(res, 0, sizeof(*res));
    res->epoch = 5u;
    res->next = has_after ? after : 0u;
    for (i = 0; i < nlog; ++i) {
        const size_t l = strlen(LOG[i].text);

        if (has_after && LOG[i].seq <= after) { continue; }
        if (res->count >= max_lines || res->count >= lines_cap || pos + l + 1u > cap) { res->more = 1; break; }
        memcpy(text + pos, LOG[i].text, l + 1u);
        lines[res->count].seq = LOG[i].seq;
        lines[res->count].off = (uint16_t)pos;
        lines[res->count].len = (uint16_t)l;
        pos += l + 1u;
        res->next = LOG[i].seq;
        ++res->count;
    }
    return 0;
}

static int h_trial_read(void *c, uint32_t offset, char *text, size_t cap, node_trial *o) { (void)c; return ew_tl_node_read(&TL, offset, text, cap, o); }
static int h_trial_ack(void *c, uint32_t id) { (void)c; return ew_tl_node_ack(&TL, id); }

/* the platform's Bluetooth address for the manifest: bleaddr <text> gives it (the text is what the platform returns, whatever it is), bleaddr fail makes the hook say it cannot, bleaddr none removes the hook */
static char ble_text[64];
static int ble_cfg, ble_rc;
static int p_ble_addr(void *c, char *out, size_t cap)
{
    (void)c;
    if (ble_rc != 0) { return ble_rc; }
    memset(out, 0, cap);
    memcpy(out, ble_text, strlen(ble_text) < cap - 1u ? strlen(ble_text) : cap - 1u);          /* what the platform returns, cut where the buffer ends (as a platform that fills it would) */
    return 0;
}

static void p_log(void *c, const char *line)
{
    (void)c;
    if (capture_log && nlog < 512u) { snprintf(LOG[nlog].text, sizeof(LOG[nlog].text), "%s", line); LOG[nlog++].seq = lognext++; }
}

/* what the board layer wraps around plat.restart (ew_trial_log.hpp): the log that is still in RAM is written first, whatever the budget says */
static void p_restart(void *c) { (void)c; ++restarts; (void)ew_tl_pump(&TL, now_t, ew_tl_node_source_read, &SRC, 1); if (sleeper) { ended = "restart"; longjmp(boot_over, 1); } }
static void p_ota_info(void *c, char *slot, size_t slot_cap, int *pending, char *image, size_t image_cap, int *rejected)
{
    (void)c;
    snprintf(slot, slot_cap, "ota_1");
    snprintf(image, image_cap, "trial-test");
    *pending = cfg_pending;
    *rejected = 0;
}
static int p_mark_valid(void *c) { (void)c; ++valid_marks; if (mark_fails > 0) { --mark_fails; return -1; } return 0; }
static void p_on_publish(void *c, const char *cap_id, const char *data_name, const uint8_t *cbor, size_t len)
{
    size_t i;

    (void)c; (void)cap_id;
    if (strcmp(data_name, "woke") != 0 || len * 2u + 1u > sizeof(woke_hex)) { return; }
    for (i = 0; i < len; ++i) { snprintf(woke_hex + i * 2u, 3u, "%02x", cbor[i]); }
}

/* crash hooks of the version before this one: they must keep working next to the new methods */
static int p_crash_last(void *c, node_crash *o) { (void)c; (void)o; return 0; }
static int p_crash_ack(void *c, uint32_t id) { (void)c; (void)id; return 0; }

static void p_wait(void *c, uint32_t ms)
{
    (void)c;
    now_t += ms;
    if (++waits == (unsigned)valid_after) { (void)node_trial_accept(&N); }
}

static void boot(int mode, const char *reset)
{
    node_config cfg;
    node_platform plat;
    size_t fb_bytes = node_fb_needed(&EDGEWEAVE_BOARD);
    ew_tl_flash fl;
    memset(&fl, 0, sizeof(fl));   /* erase_gate 等新欄位：沒設定的留 NULL（不設閘） */

    node_config_defaults(&cfg);
    cfg.board = &EDGEWEAVE_BOARD;
    cfg.name = "trial-test";
    cfg.token = "";
    cfg.trust_unproven_hub = 1;      /* no key here, and the calls "from the Hub" of this driver are about the firmware and Debug Mode: said on purpose (node_core.h) */
    cfg.awake_forever = !sleeper;
    cfg.deep = sleeper;
    if (sleeper) { cfg.trial_awake_s = awake_s; }
    cfg.fw_version = "trial-test";
    cfg.trial_windows = cfg_windows;
    memset(&plat, 0, sizeof(plat));
    plat.net_connect = p_connect; plat.net_send = p_send; plat.net_recv = p_recv; plat.net_close = p_close;
    plat.now_ms = p_now; plat.random = p_random; plat.display_present_ex = p_present;
    plat.store_get = p_get; plat.store_put = p_put; plat.read_sensor = p_sensor; plat.wake_reason = p_wake;
    plat.deep_sleep = p_sleep;
    if (has_wait) { plat.wait_ms = p_wait; }
    waits = 0u;
    plat.ota_begin = p_ota_begin; plat.ota_write = p_ota_write; plat.ota_finish = p_ota_one; plat.ota_boot_factory = p_ota_one;      /* a board with two slots and a rescue image: it declares every method of sys.firmware */
    plat.log_tail = p_log_tail;
    if (capture_log) {
        plat.log = p_log;
        plat.net_fail = p_net_fail;
        plat.net_gate = p_net_gate;
        if (detail_cfg) { plat.net_fail_detail = p_net_fail_detail; }
        plat.power_record = power_cfg ? p_power_record : NULL;
        if (power_cfg == 2) { plat.power_record = p_power_record_none; }
        plat.trial_busy = p_trial_busy;
        plat.restart = p_restart;
        plat.ota_info = p_ota_info;
        plat.ota_mark_valid = p_mark_valid;
        plat.on_publish = p_on_publish;
        if (win_hook) { plat.net_window = p_net_window; }
    }
    if (ble_cfg) { plat.ble_addr = p_ble_addr; }
    if (mode == 1 || mode == 3) { plat.crash_last = p_crash_last; plat.crash_ack = p_crash_ack; }
    if (mode == 1) { plat.trial_read = h_trial_read; plat.trial_ack = h_trial_ack; }
    free(FB);
    FB = (uint8_t *)calloc(1, fb_bytes);
    memset(&N, 0, sizeof(N));
    if (FB == NULL || node_init(&N, &cfg, &plat, FB, fb_bytes) != 0) {
        fprintf(stderr, "init failed\n");
        exit(4);
    }
    fl.ctx = NULL; fl.read = f_read; fl.write = f_write; fl.erase = f_erase; fl.size = FLASH_BYTES;
    if (ew_tl_init(&TL, &fl) != 0) { exit(4); }
    SRC.log_tail = p_log_tail;
    SRC.ctx = NULL;
    restarts = 0u;
    valid_marks = 0u;
    connects = 0u;
    gate_on = 1;
    woke_hex[0] = '\0';
    nlog = 0u;                                                 /* a boot starts a new remote log (the real one keeps the old lines; the marker line tells them apart, tests/test_ew_triallog.py) */
    if (mode == 1) { (void)ew_tl_end_previous(&TL, reset); }
    if (mode == 1 && cfg_pending) {
        nlog = 0u;
        snprintf(LOG[nlog].text, sizeof(LOG[nlog].text), "=== boot #7 reset=software kept=0 ==="); LOG[nlog++].seq = lognext++;
        (void)ew_tl_begin(&TL, "v0.2.33", "1a2b3c4d", now_t);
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

    memset(FLASH, 0xff, sizeof(FLASH));
    boot(1, "power_on");
    while (getline(&line, &cap, stdin) > 0) {
        unsigned n;
        unsigned long v;
        char a[64], b[64];
        int force;

        line[strcspn(line, "\r\n")] = '\0';
        if (strcmp(line, "quit") == 0) {
            break;
        } else if (sscanf(line, "boot %63s %63s", a, b) == 2) {
            boot(strcmp(a, "hooks") == 0 ? 1 : strcmp(a, "crashonly") == 0 ? 3 : 2, b);
            jbegin("boot"); jend();
        } else if (sscanf(line, "begin %63s %63s", a, b) == 2) {
            int rc = ew_tl_begin(&TL, a, b, 0u);
            jbegin("begin"); printf(",\"rc\":%d", rc); jend();
        } else if (sscanf(line, "log %u %63s", &n, a) == 2) {
            unsigned k;
            if (nlog == 0u) { snprintf(LOG[nlog].text, sizeof(LOG[nlog].text), "=== boot #7 reset=software kept=0 ==="); LOG[nlog++].seq = lognext++; }
            for (k = 0; k < n && nlog < 512u; ++k) { snprintf(LOG[nlog].text, sizeof(LOG[nlog].text), "%s line %u", a, k); LOG[nlog++].seq = lognext++; }
            jbegin("log"); jend();
        } else if (sscanf(line, "pump %lu %d", &v, &force) == 2) {
            unsigned w = ew_tl_pump(&TL, (uint32_t)v, ew_tl_node_source_read, &SRC, force);
            jbegin("pump"); printf(",\"wrote\":%u", w); jend();
        } else if (strcmp(line, "validate") == 0) {
            int rc = ew_tl_validate(&TL);
            jbegin("validate"); printf(",\"rc\":%d", rc); jend();
        } else if (sscanf(line, "trial %lu", &v) == 1) {
            ncbor_w w;

            ncbor_w_init(&w, buf, sizeof(buf));
            ncbor_w_map(&w, 1);
            ncbor_w_text(&w, "offset");
            ncbor_w_uint(&w, v);
            call("trial", "trial_log", buf, w.len);
        } else if (strcmp(line, "trial_noargs") == 0) {
            call("trial", "trial_log", NULL, 0u);
        } else if (sscanf(line, "ack %lu", &v) == 1) {
            ncbor_w w;

            ncbor_w_init(&w, buf, sizeof(buf));
            ncbor_w_map(&w, 1);
            ncbor_w_text(&w, "id");
            ncbor_w_uint(&w, v);
            call("ack", "ack_trial_log", buf, w.len);
        } else if (strcmp(line, "ack_noargs") == 0) {
            call("ack", "ack_trial_log", NULL, 0u);
        } else if (strcmp(line, "manifest") == 0) {
            uint8_t m[2048];
            size_t len = build_manifest(&N, m, sizeof(m));

            jbegin("manifest");
            printf(",\"len\":%u,\"hex\":\"", (unsigned)len);
            print_hex(m, len);
            printf("\"");
            jend();
        } else if (sscanf(line, "tear %lu", &v) == 1) {
            uint32_t k;

            for (k = (uint32_t)v; k < last_n; ++k) { FLASH[last_off + k] = k < (uint32_t)v + 3u ? (uint8_t)(FLASH[last_off + k] | 0x80u) : 0xffu; }
            jbegin("tear"); printf(",\"page\":%lu,\"bytes\":%lu", (unsigned long)last_off, (unsigned long)last_n); jend();
        } else if (strcmp(line, "flash") == 0) {
            unsigned long sum = 5381ul;
            size_t i;

            for (i = 0; i < sizeof(FLASH); ++i) { sum = sum * 33ul + FLASH[i]; }
            jbegin("flash");
            printf(",\"programs\":%u,\"erases\":%u,\"bytes\":%lu,\"sum\":%lu", programs, erases, program_bytes, sum);
            jend();
        } else if (sscanf(line, "trialcfg %lu %d", &v, &force) == 2) {
            cfg_windows = (uint32_t)v; cfg_busy = force; capture_log = 1;
            jbegin("trialcfg"); jend();
        } else if (sscanf(line, "busy %d", &force) == 1) {
            cfg_busy = force;
            jbegin("busy"); jend();
        } else if (sscanf(line, "pending %d", &force) == 1) {
            cfg_pending = force;
            jbegin("pending"); jend();
        } else if (sscanf(line, "now %lu", &v) == 1) {
            now_t = (uint32_t)v;
            jbegin("now"); jend();
        } else if (sscanf(line, "window %lu", &v) == 1) {
            win_id = (uint32_t)v; win_hook = 1;
            jbegin("window"); jend();
        } else if (sscanf(line, "sleeper %lu %d %d", &v, &has_wait, &force) == 3) {
            sleeper = 1; awake_s = (uint32_t)v; round_ms = (uint32_t)force;
            jbegin("sleeper"); jend();
        } else if (sscanf(line, "valid_after %d", &valid_after) == 1) {
            jbegin("valid_after"); jend();
        } else if (sscanf(line, "mark_fails %d", &mark_fails) == 1) {
            jbegin("mark_fails"); jend();
        } else if (strcmp(line, "ontrial") == 0) {
            jbegin("ontrial"); printf(",\"on\":%d", node_on_trial(&N)); jend();
        } else if (strcmp(line, "accept") == 0) {
            const int rc = node_trial_accept(&N);
            jbegin("accept"); printf(",\"rc\":%d,\"valid\":%d,\"marks\":%u,\"restarts\":%u", rc, N.fw_pending ? 0 : 1, valid_marks, restarts); jend();
        } else if (sscanf(line, "bleaddr %63s", a) == 1) {
            snprintf(ble_text, sizeof(ble_text), "%s", strcmp(a, "none") == 0 ? "" : a);
            ble_cfg = strcmp(a, "none") != 0; ble_rc = strcmp(a, "fail") == 0 ? 1 : 0;
            jbegin("bleaddr"); jend();
        } else if (strcmp(line, "back") == 0) {
            char word[16] = "";
            uint32_t tid = 0u;
            const int rc = node_trial_back(&N, word, sizeof(word), &tid);
            jbegin("back"); printf(",\"rc\":%d,\"why\":\"%s\",\"id\":%u", rc, word, (unsigned)tid); jend();
        } else if (strcmp(line, "revert") == 0) {
            const int rc = node_trial_revert(&N);
            jbegin("revert"); printf(",\"rc\":%d,\"valid\":%d,\"marks\":%u,\"restarts\":%u", rc, N.fw_pending ? 0 : 1, valid_marks, restarts); jend();
        } else if (sscanf(line, "reason %63s", a) == 1) {
            static const char *const names[] = WEAVE_FAILCODE_NAMES;
            unsigned k;
            conn_reason = 0;
            for (k = 0; k < WEAVE_FAILCODE__COUNT; ++k) { if (strcmp(names[k], a) == 0) { conn_reason = (int)k; } }
            jbegin("reason"); printf(",\"code\":%d", conn_reason); jend();
        } else if (sscanf(line, "detail %lu", &v) == 1) {
            detail_cfg = v != 0u;
            jbegin("detail"); jend();
        } else if (sscanf(line, "step %63s", a) == 1) {
            static const char *const names[] = WEAVE_FAILSTEP_NAMES;
            unsigned k;
            conn_step = 0;
            for (k = 0; k < WEAVE_FAILSTEP__COUNT; ++k) { if (strcmp(names[k], a) == 0) { conn_step = (int)k; } }
            jbegin("step"); printf(",\"code\":%d", conn_step); jend();
        } else if (sscanf(line, "raw %lu", &v) == 1) {
            conn_raw = (int)v;
            jbegin("raw"); jend();
        } else if (sscanf(line, "connect %lu", &v) == 1) {
            connect_ok = v != 0u;
            jbegin("connect"); jend();
        } else if (strncmp(line, "power ", 6) == 0) {
            unsigned long hw = 0, ok = 0;
            char list[256] = "-";
            char *tok, *save = NULL;

            if (sscanf(line + 6, "%lu %lu %255s", &hw, &ok, list) >= 2) {
                power_cfg = hw == 0u ? 2 : 1; power_ok = (int)ok; power_ip_n = 0u;
                for (tok = strcmp(list, "-") == 0 ? NULL : strtok_r(list, ",", &save); tok != NULL && power_ip_n < 8u; tok = strtok_r(NULL, ",", &save)) {
                    unsigned long ms = 0, d = 0;
                    if (sscanf(tok, "%lu:%lu", &ms, &d) == 2) { power_ip_ms[power_ip_n] = (unsigned)ms; power_ip_direct[power_ip_n++] = (int)d; }
                }
            }
            jbegin("power"); jend();
        } else if (sscanf(line, "gate %lu", &v) == 1) {
            gate_on = v != 0u;
            jbegin("gate"); jend();
        } else if (strcmp(line, "cycle") == 0) {
            static int rc;      /* survives the longjmp */
            ended = ""; rc = -1;
            if (setjmp(boot_over) == 0) { rc = node_run_cycle(&N); }
            jbegin("cycle"); printf(",\"end\":\"%s\",\"at\":%lu,\"slept\":%lu,\"waits\":%u", ended, (unsigned long)now_t, (unsigned long)slept_s, waits);
            printf(",\"rounds_ok\":%u,\"rc\":%d,\"connects\":%u,\"restarts\":%u,\"failures\":%u,\"trial_bad\":%u,\"valid\":%d,\"fail_n\":%u", (unsigned)node_rounds_ok(&N), rc, connects, restarts, (unsigned)N.failures, (unsigned)N.trial_bad, N.fw_pending ? 0 : 1, N.fail_n); jend();
        } else if (strcmp(line, "woke") == 0) {
            int rc;
            woke_hex[0] = '\0';
            rc = publish_woke(&N, NODE_WAKE_TIMER);
            jbegin("woke"); printf(",\"rc\":%d,\"hex\":\"%s\",\"fail_n\":%u", rc, woke_hex, N.fail_n); jend();
        } else if (sscanf(line, "fail %63s", a) == 1) {
            fail_mode = strcmp(a, "read") == 0 ? 1 : strcmp(a, "write") == 0 ? 2 : 0;
            jbegin("fail"); jend();
        }
    }
    free(line);
    return 0;
}
