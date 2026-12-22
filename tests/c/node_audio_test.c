#define _POSIX_C_SOURCE 200809L
/*
 * node-audio-test: audio.mic / audio.speaker streaming on node_core with a fake platform.
 * The board is the SDK's own fixture (tests/fixtures/boards/test-audio.toml): a screen (node_core wants one),
 * a mic and a speaker. Nothing is connected; the fake platform answers from scripted state.
 * Reads commands from stdin, prints one JSON line per command for tests/test_node_audio.py:
 *   call <cap> <method> <hexargs|->   node_local_call, prints {"event":"call","rc":..,"out":hex}
 *   tick <ms>                          advance the fake clock (p_now steps by it)
 *   broken 0|1                          1 = the microphone and the speaker fail from now on
 *   round                               one round that cannot reach the Hub
 *   drivers                             what the fake drivers were asked: one line
 *   mic_drip 0|1                        0 = the next reads time out (no samples); 1 = samples come back
 *   quit
 * Datapoints the node publishes (level, ended) come out as {"event":"publish",...} through plat.on_publish.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "node_core.h"

#include BOARD_HEADER

static node N;
static uint8_t *FB;
static int presents, lock_depth;

static uint32_t clock_ms;
static int mic_on, mic_drip = 1, mic_stops, mic_broken, spk_broken;
static uint32_t mic_waited;
static int32_t pcm_ctr;
static int spk_chunks;
static uint32_t spk_samples;
static int spk_stops, spk_volume = -1;

static uint8_t args[NODE_RPC_MAX], out[8192];

static void jbegin(const char *ev) { printf("{\"event\":\"%s\"", ev); }
static void jend(void) { printf("}\n"); fflush(stdout); }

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

static void print_hex(const uint8_t *b, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++) { printf("%02x", b[i]); }
}

/* ---- the fake platform */

static int p_connect(void *c) { (void)c; return -1; }
static int p_send(void *c, const uint8_t *b, size_t n) { (void)c; (void)b; (void)n; return -1; }
static int p_recv(void *c, uint8_t *b, size_t cap, int t) { (void)c; (void)b; (void)cap; (void)t; return -1; }
static void p_close(void *c) { (void)c; }
static uint32_t p_now(void *c) { (void)c; return clock_ms; }
static int p_random(void *c, void *b, size_t n) { (void)c; memset(b, 0xa5, n); return 0; }
static int p_present(void *c, const uint8_t *fb, int w, int h, const node_present *info) { (void)c; (void)fb; (void)w; (void)h; (void)info; ++presents; return 0; }
static int p_wake(void *c) { (void)c; return NODE_WAKE_FIRST_BOOT; }
static void p_sleep(void *c, uint32_t s) { (void)c; (void)s; }
static void p_log(void *c, const char *line) { (void)c; (void)line; }

static int p_get(void *c, const char *key, void *buf, size_t cap) { (void)c; (void)key; (void)buf; (void)cap; return -1; }
static int p_put(void *c, const char *key, const void *buf, size_t len) { (void)c; (void)key; (void)buf; (void)len; return -1; }
static void p_lock(void *c) { (void)c; ++lock_depth; }
static void p_unlock(void *c) { (void)c; --lock_depth; }

static void p_on_publish(void *c, const char *cap, const char *data, const uint8_t *cbor, size_t len)
{
    (void)c;
    jbegin("publish");
    printf(",\"cap\":\"%s\",\"data\":\"%s\",\"cbor\":\"", cap, data);
    print_hex(cbor, len);
    printf("\"");
    jend();
}

/* mic: scripted pcm, sample i is (i mod 32767) - 16383 so order is checkable. drip off = timeouts. */
static int p_mic_start(void *c, uint32_t max_s) { (void)c; (void)max_s; mic_on = 1; return 0; }

static int p_mic_read(void *c, int16_t *pcm1600, uint32_t timeout_ms)
{
    int i;

    (void)c;
    mic_waited = timeout_ms;
    if (mic_broken) { return -1; }
    if (!mic_on || !mic_drip) { return 0; }
    for (i = 0; i < 1600; i++) {
        pcm1600[i] = (int16_t)((pcm_ctr & 0x7fff) - 16383);
        pcm_ctr++;
    }
    return 1600;
}

static int p_mic_level(void *c, int *level_0_100)
{
    (void)c;
    if (!mic_on) { return -1; }
    *level_0_100 = 42;
    return 0;
}

static int p_mic_stop(void *c) { (void)c; mic_on = 0; mic_stops++; return 0; }

static int p_spk_chunk(void *c, const int16_t *pcm, size_t samples)
{
    (void)c;
    if (pcm == NULL || samples == 0u || spk_broken) { return -1; }
    spk_chunks++;
    spk_samples += (uint32_t)samples;
    return 0;
}

static int p_spk_stop(void *c) { (void)c; spk_stops++; return 0; }

static int p_spk_volume(void *c, int vol) { (void)c; spk_volume = vol; return 0; }

/* ---- commands */

static void do_call(const char *cap, const char *method, const char *hex)
{
    size_t alen = 0u, olen = 0u;
    int rc;

    if (hex != NULL && strcmp(hex, "-") != 0) {
        alen = unhex(hex, args, sizeof(args));
    }
    rc = node_local_call(&N, cap, method, alen ? args : NULL, alen, out, sizeof(out), &olen);
    jbegin("call");
    printf(",\"rc\":%d,\"out\":\"", rc);
    print_hex(out, olen);
    printf("\"");
    jend();
}

int main(void)
{
    static char line[131072];
    node_config cfg;

    node_config_defaults(&cfg);
    cfg.board = &EDGEWEAVE_BOARD;
    cfg.name = "audio-test";
    cfg.token = "";
    cfg.awake_forever = 1;
    cfg.fw_version = "audio-test";
    cfg.deep = 0;

    {
        static node_platform plat;
        memset(&plat, 0, sizeof(plat));
        plat.net_connect = p_connect;
        plat.net_send = p_send;
        plat.net_recv = p_recv;
        plat.net_close = p_close;
        plat.now_ms = p_now;
        plat.random = p_random;
        plat.display_present_ex = p_present;
        plat.wake_reason = p_wake;
        plat.deep_sleep = p_sleep;
        plat.store_get = p_get;
        plat.store_put = p_put;
        plat.lock = p_lock;
        plat.unlock = p_unlock;
        plat.log = p_log;
        plat.on_publish = p_on_publish;
        plat.mic_start = p_mic_start;
        plat.mic_read = p_mic_read;
        plat.mic_level = p_mic_level;
        plat.mic_stop = p_mic_stop;
        plat.speaker_chunk = p_spk_chunk;
        plat.speaker_stop = p_spk_stop;
        plat.speaker_set_volume = p_spk_volume;
        size_t fb_bytes = node_fb_needed(&EDGEWEAVE_BOARD);
        FB = malloc(fb_bytes ? fb_bytes : 64u);
        if (FB == NULL) { return 2; }
        if (node_init(&N, &cfg, &plat, FB, fb_bytes ? fb_bytes : 64u) != 0) { return 3; }
    }
    jbegin("boot");
    printf(",\"fb\":%u", (unsigned)(FB != NULL));
    jend();

    while (fgets(line, sizeof(line), stdin) != NULL) {
        char *nl = strchr(line, '\n');
        if (nl != NULL) { *nl = '\0'; }
        if (!strncmp(line, "call ", 5)) {
            char cap[32], method[32], hex[131072];
            hex[0] = '\0';
            if (sscanf(line + 5, "%31s %31s %131071s", cap, method, hex) >= 2) {
                do_call(cap, method, hex[0] ? hex : "-");
            }
        } else if (!strncmp(line, "tick ", 5)) {
            clock_ms += (uint32_t)strtoul(line + 5, NULL, 10);
        } else if (!strncmp(line, "mic_drip ", 9)) {
            mic_drip = atoi(line + 9) ? 1 : 0;
        } else if (!strncmp(line, "broken ", 7)) {
            mic_broken = spk_broken = atoi(line + 7) ? 1 : 0;
        } else if (!strcmp(line, "round")) {                      /* one round that cannot reach the Hub: what a lost link does */
            (void)node_run_cycle(&N);
        } else if (!strcmp(line, "drivers")) {
            jbegin("drivers");
            printf(",\"mic_on\":%d,\"mic_stops\":%d,\"mic_waited\":%u,\"spk_stops\":%d,\"spk_chunks\":%d", mic_on, mic_stops, (unsigned)mic_waited, spk_stops, spk_chunks);
            jend();
        } else if (!strcmp(line, "quit")) {
            break;
        }
    }
    return 0;
}
