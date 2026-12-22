#define _POSIX_C_SOURCE 200809L
/*
 * node-panel-test: a panel that moves on its own while the caller goes on (node_present_nowait, plat.display_settle), with the real node_core on a fake platform. The board is the SDK's own fixture
 * (tests/fixtures/boards/test-epaper-mono.toml). The panel here moves until it is told to stop, or until somebody waits for it. One command per line, one JSON line per answer, for tests/test_node_panel.py:
 *   nowait <0|1>            node_present_nowait
 *   show <hex>              node_local_call display.scene.show with these CBOR args
 *   stop | fail             the panel comes to its end: well, or not
 *   due_now | finish        node_present_due_now, node_present_finish
 *   moving                  node_panel_moving
 *   cycle                   node_run_cycle (the Hub is unreachable: the round fails and the node sleeps)
 *   revert                  node_trial_revert (the image is on trial): a restart
 *   trial                   from the next boot on the platform can mark an image valid: the node stays awake until the trial has cost too much, and goes back
 *   rescue                  node_request_rescue: a restart into the rescue image
 *   no_settle               a platform without display_settle, from the next boot on          boot    a new node
 * Every answer: what the platform was asked since the last one, in order (`did`: present, present_nowait, wait, restart, deep_sleep, flush), `mode` full|partial of the last present, `panel` the first pixel the panel has,
 * `fb` the first pixel of the framebuffer, `due`, `open`, and `took` = the end of the last refresh less its start (node_last_present), as far as node_core knows it.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "node_core.c"

#include BOARD_HEADER

static node N;
static uint8_t *FB;
static int trial, no_settle, moving, ends_bad, told = 1, panel = -1, last_partial;
static uint32_t clock_ms = 1000u, ended_at;
static char did[512];
static uint8_t args[NODE_RPC_MAX], out[4096];

static void note(const char *w) { snprintf(did + strlen(did), sizeof(did) - strlen(did), "%s\"%s\"", did[0] ? "," : "", w); }

static int p_connect(void *c) { (void)c; return -1; }
static int p_send(void *c, const uint8_t *b, size_t n) { (void)c; (void)b; (void)n; return -1; }
static int p_recv(void *c, uint8_t *b, size_t cap, int t) { (void)c; (void)b; (void)cap; (void)t; return -1; }
static void p_close(void *c) { (void)c; }
static uint32_t p_now(void *c) { (void)c; return ++clock_ms; }
static int p_random(void *c, void *b, size_t n) { (void)c; memset(b, 0xa5, n); return 0; }
static int p_wake(void *c) { (void)c; return NODE_WAKE_FIRST_BOOT; }
static int p_sensor(void *c, int which, double *v) { (void)c; (void)which; (void)v; return -1; }
static int p_get(void *c, const char *key, void *buf, size_t cap) { (void)c; (void)key; (void)buf; (void)cap; return -1; }
static int p_put(void *c, const char *key, const void *buf, size_t len) { (void)c; (void)buf; (void)len; if (strcmp(key, "fb") == 0) { note("flush"); } return 0; }
static void p_sleep(void *c, uint32_t s) { (void)c; (void)s; note("deep_sleep"); }
static int p_mark_valid(void *c) { (void)c; return 0; }
static void p_wait_ms(void *c, uint32_t ms) { (void)c; clock_ms += ms; }
static int p_factory(void *c) { (void)c; note("boot_factory"); return 0; }
static void p_restart(void *c) { (void)c; note("restart"); }
static void p_ota_info(void *c, char *slot, size_t sc, int *pending, char *image, size_t ic, int *rejected) { (void)c; snprintf(slot, sc, "ota_1"); snprintf(image, ic, "x"); *pending = 1; *rejected = 0; }

static void end_now(int bad) { moving = 0; ends_bad = bad; told = 0; clock_ms += 500u; ended_at = clock_ms; }
static int p_present(void *c, const uint8_t *fb, int w, int h, const node_present *info)
{
    (void)c; (void)w; (void)h;
    if (moving) { note("OVERLAP"); }                       /* never: the one in flight has to be waited for */
    note(info->nowait ? "present_nowait" : "present");
    last_partial = info->partial;
    panel = fb[0];
    clock_ms += info->nowait ? 5u : 500u;
    moving = info->nowait;
    return 0;
}
static int p_settle(void *c, int wait, uint32_t *ended)
{
    int rc;

    (void)c;
    if (moving && !wait) { return 1; }
    if (moving) { note("wait"); end_now(0); }
    if (ended != NULL) { *ended = ended_at; }
    rc = !told && ends_bad ? -1 : 0;
    told = 1;
    return rc;
}

static void boot(void)
{
    node_config cfg;
    node_platform plat;
    const size_t need = node_fb_needed(&EDGEWEAVE_BOARD);

    node_config_defaults(&cfg);
    cfg.board = &EDGEWEAVE_BOARD;
    cfg.name = "panel-test";
    cfg.token = "";
    cfg.deep = 1;
    cfg.fw_version = "panel-test";
    memset(&plat, 0, sizeof(plat));
    plat.net_connect = p_connect; plat.net_send = p_send; plat.net_recv = p_recv; plat.net_close = p_close; plat.now_ms = p_now; plat.random = p_random;
    plat.display_present_ex = p_present; plat.store_get = p_get; plat.store_put = p_put; plat.read_sensor = p_sensor; plat.wake_reason = p_wake; plat.deep_sleep = p_sleep;
    plat.restart = p_restart; plat.ota_boot_factory = p_factory; plat.ota_info = p_ota_info;
    if (trial) { plat.ota_mark_valid = p_mark_valid; plat.wait_ms = p_wait_ms; cfg.trial_awake_s = 0u; }
    if (!no_settle) { plat.display_settle = p_settle; }
    free(FB);
    FB = (uint8_t *)calloc(1, need);
    memset(&N, 0, sizeof(N));
    if (FB == NULL || node_init(&N, &cfg, &plat, FB, need) != 0) { fprintf(stderr, "init failed\n"); exit(4); }
}

static size_t unhex(const char *h, uint8_t *b, size_t cap)
{
    size_t n = 0;
    unsigned v;

    while (n < cap && sscanf(h + 2u * n, "%2x", &v) == 1) { b[n++] = (uint8_t)v; }
    return n;
}

int main(void)
{
    static char line[2u * NODE_RPC_MAX + 16u];

    boot();
    while (fgets(line, sizeof(line), stdin) != NULL) {
        size_t olen = 0u;
        int rc = 0;
        node_present_stat st;

        line[strcspn(line, "\r\n")] = '\0';
        did[0] = '\0';
        if (strncmp(line, "nowait ", 7) == 0) { node_present_nowait(&N, atoi(line + 7)); }
        else if (strncmp(line, "show ", 5) == 0) { rc = node_local_call(&N, "screen", "show", args, unhex(line + 5, args, sizeof(args)), out, sizeof(out), &olen); }
        else if (strcmp(line, "stop") == 0) { end_now(0); }
        else if (strcmp(line, "fail") == 0) { end_now(1); }
        else if (strcmp(line, "due_now") == 0) { node_present_due_now(&N); }
        else if (strcmp(line, "finish") == 0) { node_present_finish(&N); }
        else if (strcmp(line, "moving") == 0) { rc = node_panel_moving(&N); }
        else if (strcmp(line, "cycle") == 0) { rc = node_run_cycle(&N); }
        else if (strcmp(line, "revert") == 0) { rc = node_trial_revert(&N); }
        else if (strcmp(line, "trial") == 0) { trial = 1; }
        else if (strcmp(line, "rescue") == 0) { rc = node_request_rescue(&N); }
        else if (strcmp(line, "no_settle") == 0) { no_settle = 1; }
        else if (strcmp(line, "boot") == 0) { boot(); }
        else { rc = -99; }
        node_last_present(&N, &st);
        printf("{\"rc\":%d,\"did\":[%s],\"mode\":\"%s\",\"panel\":%d,\"fb\":%d,\"due\":%d,\"open\":%d,\"seq\":%u,\"took\":%d}\n", rc, did, last_partial ? "partial" : "full", panel, FB[0], node_present_due(&N), N.panel_open,
               st.seq, (int)(st.t_end - st.t_start));
        fflush(stdout);
    }
    free(FB);
    return 0;
}
