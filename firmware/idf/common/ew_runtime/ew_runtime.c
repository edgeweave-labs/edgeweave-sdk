/* ew_runtime：裝置端 Lua runtime 的 ESP-IDF 平台。見 include/ew_runtime.h。 */
#include "ew_runtime.h"

#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_timer.h"

static double idf_now(void *ctx)
{
    (void)ctx;
    return (double)esp_timer_get_time() / 1e6;
}

/* Lua heap 與 rt 結構都配在 PSRAM（大東西不佔內部 RAM）；沒有 PSRAM 的建置只有內部 RAM */
#if defined(CONFIG_SPIRAM)
#define HEAP_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define SELFTEST_HEAP (512u * 1024u)
#define SELFTEST_BOMB (256u * 1024u)
#else
#define HEAP_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#define SELFTEST_HEAP (48u * 1024u)
#define SELFTEST_BOMB (48u * 1024u)
#endif
static void *idf_alloc(void *ctx, void *ptr, size_t n)
{
    (void)ctx;
    if (n == 0) {
        heap_caps_free(ptr);
        return NULL;
    }
    return heap_caps_realloc(ptr, n, HEAP_CAPS);
}

/* rt_platform 的 ctx 是 ew_rt_app_source：轉給呼叫端 */
static int idf_load(void *ctx, const char *relpath, const char **buf, size_t *len, const char **why)
{
    const ew_rt_app_source *s = (const ew_rt_app_source *)ctx;
    return s->load(s->ctx, relpath, buf, len, why);
}

static void idf_unload(void *ctx, const char *buf)
{
    const ew_rt_app_source *s = (const ew_rt_app_source *)ctx;
    if (s->unload != NULL) {
        s->unload(s->ctx, buf);
    }
}

static int idf_send(void *ctx, const uint8_t *cbor, size_t n)
{
    const ew_rt_app_source *s = (const ew_rt_app_source *)ctx;
    return s->send(s->ctx, cbor, n);
}

rt *ew_runtime_new(const ew_rt_app_source *src, size_t heap_limit, uint64_t instr_limit)
{
    rt_platform p;
    rt_limits lim;
    rt *r;
    if (src == NULL || src->load == NULL || src->send == NULL) {
        return NULL;
    }
    if (heap_limit == 0) {
        heap_limit = EW_RT_DEFAULT_HEAP_LIMIT;
    }
    if (heap_limit > EW_RT_MAX_HEAP_LIMIT) {
        heap_limit = EW_RT_MAX_HEAP_LIMIT;
    }
    memset(&p, 0, sizeof(p));                /* what this platform does not have is NULL, also what rt_core.h gets later */
    memset(&lim, 0, sizeof(lim));
    p.ctx = (void *)src;
    p.now = idf_now;
    p.send = idf_send;
    p.load = idf_load;
    p.unload = idf_unload;
    p.raw_alloc = idf_alloc;
    lim.mem_limit = heap_limit;
    lim.instr_limit = instr_limit;
                                      /* no time_limit_s:  裝置用指令數上限，不用時間 */
    r = rt_new(&p, &lim, 0);
    if (r != NULL && rt_init_error(r) != NULL) {
        printf("ew_runtime: %s\n", rt_init_error(r));
        rt_free(r);
        return NULL;
    }
    return r;
}

/* ---- 自我測試 -------------------------------------------------------------------- */

/* 最小的 init 訊息（CBOR）：{"op":"init","app":"selftest","needs":{}}；metrics、settings 缺席時 weave.lua 用空表 */
static const uint8_t k_init[] = {0xa3, 0x62, 'o', 'p', 0x64, 'i', 'n', 'i', 't', 0x63, 'a', 'p', 'p', 0x68, 's', 'e', 'l', 'f', 't', 'e', 's', 't',
                                 0x65, 'n', 'e', 'e', 'd', 's', 0xa0};
/* {"op":"data","handle":1,"name":"go","value":2}：對沒人訂閱的 handle 送資料＝什麼都不做；拿來確認 runtime 還活著 */
static const uint8_t k_ping[] = {0xa4, 0x62, 'o', 'p', 0x64, 'd', 'a', 't', 'a', 0x66, 'h', 'a', 'n', 'd', 'l', 'e', 0x01,
                                 0x64, 'n', 'a', 'm', 'e', 0x62, 'g', 'o', 0x65, 'v', 'a', 'l', 'u', 'e', 0x02};

typedef struct {
    ew_rt_app_source src;       /* rt_platform.ctx 指到這裡，要和 rt 一樣久 */
    const char *main_lua;
    const char *marker;
    int errors;
    int saw_instr;
    int saw_mem;
    int saw_marker;
} st_ctx;

static int memfind(const uint8_t *h, size_t n, const char *needle)
{
    size_t m = strlen(needle), i;
    if (m == 0 || n < m) {
        return 0;
    }
    for (i = 0; i + m <= n; ++i) {
        if (memcmp(h + i, needle, m) == 0) {
            return 1;
        }
    }
    return 0;
}

static int st_load(void *ctx, const char *relpath, const char **buf, size_t *len, const char **why)
{
    st_ctx *c = (st_ctx *)ctx;
    (void)why;
    if (strcmp(relpath, "main.lua") != 0) {
        return RT_LOAD_NOT_FOUND;
    }
    *buf = c->main_lua;
    *len = strlen(c->main_lua);
    return RT_LOAD_OK;
}

static void st_unload(void *ctx, const char *buf)
{
    (void)ctx;
    (void)buf;
}

static int st_send(void *ctx, const uint8_t *cbor, size_t n)
{
    st_ctx *c = (st_ctx *)ctx;
    if (memfind(cbor, n, "error")) {
        ++c->errors;
        if (memfind(cbor, n, "指令")) {
            c->saw_instr = 1;
        }
        if (memfind(cbor, n, "記憶體")) {
            c->saw_mem = 1;
        }
    }
    if (c->marker != NULL && memfind(cbor, n, c->marker)) {
        c->saw_marker = 1;
    }
    return 0;
}

/* 開一個 runtime（還沒送 init）；c 要一直活到 rt_free */
static rt *st_new(st_ctx *c, const char *main_lua, const char *marker, size_t heap, uint64_t instr)
{
    memset(c, 0, sizeof *c);
    c->main_lua = main_lua;
    c->marker = marker;
    c->src.ctx = c;
    c->src.load = st_load;
    c->src.unload = st_unload;
    c->src.send = st_send;
    return ew_runtime_new(&c->src, heap, instr);
}

static const char k_script_basic[] =
    "local weave = require 'weave'\n"
    "local co = coroutine.wrap(function(a) local b = coroutine.yield(a + 1) return b * 2 end)\n"
    "local x = co(1)\n"
    "local y = co(10)\n"
    "weave.sleep(0)\n"
    "weave.log('selftest-ok', x, y, 7 // 2, 1.5 * 2, string.format('%.14g', 0.1), #string.rep('ab', 50))\n";
static const char k_script_arith[] =
    "local weave = require 'weave'\n"
    "local n = 0\n"
    "for i = 1, 1000000 do n = n + i end\n"
    "weave.log('sum', n)\n";
static const char k_script_loop[] =
    "local weave = require 'weave'\n"
    "weave.log('before-loop')\n"
    "while true do end\n";
static const char k_script_bomb[] =
    "local weave = require 'weave'\n"
    "local keep = {}\n"
    "for i = 1, 1e9 do keep[#keep + 1] = string.rep('x', 1000) .. i end\n";

int ew_runtime_selftest(ew_rt_selftest_report *out)
{
    ew_rt_selftest_report rep;
    st_ctx c;
    rt *r;
    rt_stats st;
    int64_t t0, t1;
    memset(&rep, 0, sizeof rep);

    if (ew_runtime_new(NULL, 0, 0) != NULL) {            /* 壞參數不當機、不建立 */
        rep.failed = "null source accepted";
        goto done;
    }

    /* 1. 協程＋weave.sleep(0)＋算術與格式化。sleep 要靠 rt_tick 叫醒 */
    r = st_new(&c, k_script_basic, "selftest-ok 2 20 3 3.0 0.1 100", SELFTEST_HEAP, 5000000ull);
    if (r == NULL) {
        rep.failed = "basic: rt_new";
        goto done;
    }
    rt_deliver(r, k_init, sizeof k_init);
    rt_tick(r);
    if (!c.saw_marker || c.errors != 0) {
        rep.failed = "basic: coroutine/sleep/arith";
        rt_free(r);
        goto done;
    }
    rt_free(r);

    /* 2. 純算術迴圈：量每秒指令數（只量送 init 的那一輪，main 在裡面跑完） */
    r = st_new(&c, k_script_arith, "sum 500000500000", SELFTEST_HEAP, 0);
    if (r == NULL) {
        rep.failed = "arith: rt_new";
        goto done;
    }
    t0 = esp_timer_get_time();
    rt_deliver(r, k_init, sizeof k_init);
    t1 = esp_timer_get_time();
    rt_stats_get(r, &st);
    if (!c.saw_marker || t1 <= t0 || st.instr_last_turn == 0) {
        rep.failed = "arith: result";
        rt_free(r);
        goto done;
    }
    rep.instr_per_s = (uint64_t)((double)st.instr_last_turn * 1e6 / (double)(t1 - t0));
    rt_free(r);

    /* 3. 無窮迴圈：1,000,000 條指令後被中止，之後這個 runtime 還能處理訊息 */
    r = st_new(&c, k_script_loop, NULL, SELFTEST_HEAP, 1000000ull);
    if (r == NULL) {
        rep.failed = "loop: rt_new";
        goto done;
    }
    rt_deliver(r, k_init, sizeof k_init);
    rt_stats_get(r, &st);
    rep.loop_stopped = c.saw_instr && st.limit_hits >= 1;
    rt_deliver(r, k_ping, sizeof k_ping);
    rt_tick(r);
    rep.loop_stopped = rep.loop_stopped && !rt_quit_requested(r);
    rt_free(r);
    if (!rep.loop_stopped) {
        rep.failed = "loop: not stopped";
        goto done;
    }

    /* 4. 記憶體炸彈：上限 SELFTEST_BOMB；錯誤要說是記憶體，runtime 之後還活著 */
    r = st_new(&c, k_script_bomb, NULL, SELFTEST_BOMB, 0);
    if (r == NULL) {
        rep.failed = "bomb: rt_new";
        goto done;
    }
    rt_deliver(r, k_init, sizeof k_init);
    rt_stats_get(r, &st);
    rep.heap_peak = st.mem_peak;
    rep.bomb_stopped = c.saw_mem && st.limit_hits >= 1;
    c.errors = 0;
    rt_deliver(r, k_ping, sizeof k_ping);
    rt_tick(r);
    rep.bomb_stopped = rep.bomb_stopped && c.errors == 0 && !rt_quit_requested(r);
    rt_free(r);
    if (!rep.bomb_stopped) {
        rep.failed = "bomb: not stopped";
        goto done;
    }
done:
    if (out != NULL) {
        *out = rep;
    }
    return rep.failed == NULL ? 0 : -1;
}
