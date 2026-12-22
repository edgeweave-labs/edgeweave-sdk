/*
 * rt-scheduler-test: what an app has given the scheduler of weave.lua stays there, whatever happens to the scheduler itself. The real rt_core.c and weave.lua with a small app of timers, a sleeping main program and calls.
 *   full   the memory of the app is full while the scheduler works: from one allocation on that is made outside the code of the app (each of them once, one after the other) until the turn is over. An error from the
 *          middle of the scheduler would be the end of what it held. Afterwards every timer, the main program and every call that waits have to go on.
 *   wrap   the 32 bit clock of milliseconds that a device has starts again at zero after 49.7 days.
 * The code of the app is never refused anything here: that is an error of the app, and tests/test_rt_limits.py has it. Prints one JSON line.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt_core.c"             /* the whole core in this translation unit: the memory of its Lua state is what is full */
#include "node_cbor.h"

static const char APP[] =
    "local weave = require 'weave'\n"
    "local d = weave.need('d')\n"
    "weave.every(1, function() weave.log('a') end)\n"
    "weave.every(1, function() weave.sleep(0.25) weave.log('b') end)\n"
    "weave.every(1, function() d:show('x') weave.log('c') end)\n"
    "weave.every(1, function() weave.log('e') error({}) end)\n"
    "weave.every(1, function() weave.defer(function() weave.log('f') end) end)\n"
    "d:on('go', function() weave.log('g') d:show('z') end)\n"
    "while true do weave.sleep(1) weave.log('m') d:show('y') weave.log('n') end\n";
#define LOGS "abcefgmn"

int __real_lua_resume(lua_State *L, lua_State *from, int narg, int *nres);
int __wrap_lua_resume(lua_State *L, lua_State *from, int narg, int *nres);

#define MEM (1u << 20)
static int in_app;                                  /* a coroutine runs: the code of the app */
static long target = -1, seen;                      /* the allocation of the scheduler that is refused; how many there were */
static int full;
static uint32_t clock_ms;
static long long calls[64];                         /* the ids of the calls nobody has answered yet */
static unsigned ncalls, logs[256], errors;

int __wrap_lua_resume(lua_State *L, lua_State *from, int narg, int *nres)
{
    rt *r = rt_of(L);
    const size_t limit = r->lim.mem_limit;
    int st;

    ++in_app;
    r->lim.mem_limit = MEM;
    st = __real_lua_resume(L, from, narg, nres);
    r->lim.mem_limit = limit;
    --in_app;
    return st;
}

static void *t_alloc(void *ud, void *ptr, size_t osize, size_t nsize)
{
    rt *r = (rt *)ud;

    if (nsize > (ptr != NULL ? osize : 0u) && in_app == 0 && target >= 0 && seen++ == target) {
        full = 1;
        r->lim.mem_limit = r->mem_used;             /* nothing more for the app */
    }
    return limited_alloc(ud, ptr, osize, nsize);
}

static uint32_t p_now_ms(void *c) { (void)c; return clock_ms; }
static void *p_raw(void *c, void *p, size_t n) { (void)c; if (n == 0u) { free(p); return NULL; } return realloc(p, n); }
static int p_load(void *c, const char *path, const char **buf, size_t *len, const char **why) { (void)c; (void)path; (void)why; *buf = APP; *len = sizeof(APP) - 1u; return RT_LOAD_OK; }
static void p_unload(void *c, const char *buf) { (void)c; (void)buf; }

static int p_out(void *c, const uint8_t *m, size_t n)
{
    const uint8_t *at;                               /* a key is a text (0x60 and the length), a value of an app a byte string (0x40) */

    (void)c;
    if (memmem(m, n, "\x44" "call", 5) != NULL) {
        at = memmem(m, n, "\x62" "id", 3);
        if (at == NULL || ncalls >= 64u) { exit(4); }
        at += 3;
        calls[ncalls++] = at[0] < 24u ? at[0] : at[0] == 0x18u ? at[1] : (at[1] << 8) | at[2];
    } else if (memmem(m, n, "\x43" "log", 4) != NULL) {
        at = memmem(m, n, "\x63" "msg", 4);
        if (at == NULL || at[4] != 0x41u) { exit(4); }
        ++logs[at[5]];
    } else if (memmem(m, n, "\x45" "error", 6) != NULL) {
        ++errors;
    }
    return 0;
}

static void turn_over(rt *r)
{
    full = 0;
    r->lim.mem_limit = MEM;
}

static void deliver(rt *r, const ncbor_w *w)
{
    (void)rt_deliver(r, w->buf, w->len);
    turn_over(r);
}

static void reply(rt *r, long long id)
{
    static uint8_t b[256];
    ncbor_w w;

    ncbor_w_init(&w, b, sizeof(b)); ncbor_w_map(&w, 4);
    ncbor_w_text(&w, "op"); ncbor_w_text(&w, "reply"); ncbor_w_text(&w, "id"); ncbor_w_uint(&w, (uint64_t)id); ncbor_w_text(&w, "ok"); ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "result"); ncbor_w_map(&w, 1); ncbor_w_text(&w, "shown"); ncbor_w_text(&w, "a longer text that has to be somewhere");
    deliver(r, &w);
}

static rt *start(void)
{
    static uint8_t b[512];
    rt_platform p;
    rt_limits lim;
    ncbor_w w;
    rt *r;

    memset(&p, 0, sizeof(p)); memset(&lim, 0, sizeof(lim));
    p.now_ms = p_now_ms; p.send = p_out; p.load = p_load; p.unload = p_unload; p.raw_alloc = p_raw;
    lim.mem_limit = MEM;
    ncalls = 0u;
    r = rt_new(&p, &lim, 0);
    if (r == NULL || rt_init_error(r) != NULL) { exit(4); }
    lua_setallocf(r->L, t_alloc, r);
    ncbor_w_init(&w, b, sizeof(b)); ncbor_w_map(&w, 3);
    ncbor_w_text(&w, "op"); ncbor_w_text(&w, "init"); ncbor_w_text(&w, "app"); ncbor_w_text(&w, "t"); ncbor_w_text(&w, "needs"); ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "d"); ncbor_w_map(&w, 2); ncbor_w_text(&w, "count"); ncbor_w_text(&w, "one"); ncbor_w_text(&w, "caps"); ncbor_w_array(&w, 1);
    ncbor_w_map(&w, 5); ncbor_w_text(&w, "handle"); ncbor_w_uint(&w, 1); ncbor_w_text(&w, "kind"); ncbor_w_text(&w, "screen"); ncbor_w_text(&w, "node"); ncbor_w_text(&w, "n");
    ncbor_w_text(&w, "data"); ncbor_w_array(&w, 1); ncbor_w_text(&w, "go");
    ncbor_w_text(&w, "methods"); ncbor_w_map(&w, 1); ncbor_w_text(&w, "show"); ncbor_w_array(&w, 1); ncbor_w_text(&w, "scene");
    deliver(r, &w);
    return r;
}

/* What the host does in one second: time goes on in steps, whatever is due runs, every call is answered, and there is one event. */
static void second(rt *r)
{
    static uint8_t b[64];
    ncbor_w w;
    int i;

    ncbor_w_init(&w, b, sizeof(b)); ncbor_w_map(&w, 4);
    ncbor_w_text(&w, "op"); ncbor_w_text(&w, "data"); ncbor_w_text(&w, "handle"); ncbor_w_uint(&w, 1); ncbor_w_text(&w, "name"); ncbor_w_text(&w, "go"); ncbor_w_text(&w, "value"); ncbor_w_uint(&w, 1);
    for (i = 0; i < 10; ++i) {
        clock_ms += 100u;
        if (i == 4) { deliver(r, &w); }
        while (rt_timeout_ms(r) == 0) {
            turn_over(r);
            lua_gc(r->L, LUA_GCCOLLECT);            /* nothing is still there that nobody holds: the scheduler has to ask for all it needs */
            rt_tick(r);
            turn_over(r);
        }
        turn_over(r);
        while (ncalls > 0u) {
            const long long id = calls[0];

            memmove(calls, calls + 1, --ncalls * sizeof(calls[0]));
            lua_gc(r->L, LUA_GCCOLLECT);
            reply(r, id);
        }
    }
}

/* Which of the logs came fewer than `want` times; b sleeps in its round, so its period is longer */
static void lost(char *out, unsigned want)
{
    const char *c;

    for (c = LOGS; *c != '\0'; ++c) {
        if (logs[(unsigned char)*c] < (*c == 'b' ? want * 2u / 3u : want)) { *out++ = *c; }
    }
    *out = '\0';
}

int main(int argc, char **argv)
{
    char gone[16];
    int i;

    if (argc == 2 && strcmp(argv[1], "full") == 0) {
        rt *keep[12];                                /* each lives at another address: another seed for the hashes, another order in the tables */
        unsigned places = 0u, bad = 0u;
        long first = -1;
        char which[16] = "";
        int s;

        for (s = 0; s < 12; ++s) {
            long k;

            for (k = 0;; ++k) {
                rt *r;

                clock_ms = 1000u;
                r = start();
                second(r);
                second(r);
                seen = 0; target = k;
                second(r);
                target = -1;
                memset(logs, 0, sizeof(logs));
                second(r);
                second(r);
                second(r);
                second(r);
                lost(gone, 3u);
                if (gone[0] != '\0') {
                    ++bad;
                    if (first < 0) { first = k; snprintf(which, sizeof(which), "%s", gone); }
                }
                if (seen <= k) { keep[s] = r; break; }       /* the second had no more allocations than that */
                ++places;
                rt_free(r);
            }
        }
        for (s = 0; s < 12; ++s) { rt_free(keep[s]); }
        printf("{\"places\":%u,\"bad\":%u,\"first\":%ld,\"lost\":\"%s\",\"errors\":%u}\n", places, bad, first, which, errors);
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "wrap") == 0) {
        rt *r;
        double before;

        clock_ms = UINT32_MAX - 3000u;
        r = start();
        before = now_s(r);
        for (i = 0; i < 10; ++i) { second(r); }
        lost(gone, 9u);
        printf("{\"lost\":\"%s\",\"passed\":%.1f}\n", gone, now_s(r) - before);
        rt_free(r);
        return 0;
    }
    fprintf(stderr, "usage: %s full|wrap\n", argv[0]);
    return 2;
}
