/* 前景 app 的生命週期：同時只有一個 Lua state；開新 app 前把舊的 rt_free；錯誤或超限就關掉、回首頁、畫面最上面一行說明。 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

static const char *home_id(const ew_system *s)
{
    return s->p.home_id != NULL ? s->p.home_id : "home";
}

const ew_app_def *ew_fg_find(const char *id)
{
    unsigned i;
    for (i = 0; i < ew_sysapps_count; ++i) {
        if (strcmp(ew_sysapps[i].id, id) == 0) {
            return &ew_sysapps[i];
        }
    }
    return NULL;
}

/* ---- rt_platform（核心要的東西，全由系統層轉給平台） */

static double rt_now(void *ctx)
{
    ew_system *s = (ew_system *)ctx;
    return (double)s->p.now_ms(s->p.ctx) / 1000.0;
}

static int rt_load(void *ctx, const char *relpath, const char **buf, size_t *len, const char **why)
{
    ew_system *s = (ew_system *)ctx;
    unsigned i;

    (void)why;
    if (s->fg_def == NULL) {
        return RT_LOAD_NOT_FOUND;
    }
    for (i = 0; i < s->fg_def->nfiles; ++i) {
        if (strcmp(s->fg_def->files[i].path, relpath) == 0) {
            *buf = (const char *)s->fg_def->files[i].data;
            *len = s->fg_def->files[i].len;
            return RT_LOAD_OK;
        }
    }
    return RT_LOAD_NOT_FOUND;
}

static void rt_unload(void *ctx, const char *buf)
{
    (void)ctx;
    (void)buf;
}

static void *rt_alloc(void *ctx, void *ptr, size_t n)
{
    ew_system *s = (ew_system *)ctx;
    return s->p.alloc(s->p.ctx, ptr, n);
}

/* ---- 停掉前景 */

void ew_fg_stop(ew_system *s)
{
    rt *old;

    ew_lock(s);
    old = s->rt;
    s->rt = NULL;                           /* 先在鎖裡拿掉指標：投遞 HOME 的 task 不會再碰到快被釋放的 rt */
    ew_unlock(s);
    if (old != NULL) {
        rt_stats st;
        rt_stats_get(old, &st);
        s->limit_hits += st.limit_hits;
        rt_free(old);
    }
    ew_apphost_reset_app(s);
    s->fg_def = NULL;
    s->fg_kind = EW_FG_NONE;
}

/* 第一行、最多 max 個位元組、不切斷 UTF-8 */
static void first_line(const char *in, char *out, size_t max)
{
    size_t n = 0;
    while (in[n] != '\0' && in[n] != '\n' && n < max - 1u) {
        ++n;
    }
    if (in[n] != '\0' && in[n] != '\n') {       /* 被截斷：退回字元邊界 */
        while (n > 0 && ((unsigned char)in[n] & 0xC0u) == 0x80u) {
            --n;
        }
    }
    memcpy(out, in, n);
    out[n] = '\0';
}

/* app 停下來了（或根本沒能啟動）：記 log、關掉、回首頁並在最上面一行說明。首頁自己壞了就畫備援畫面（C 畫的，不靠任何 app）。 */
static void fail_app(ew_system *s, const ew_app_def *def, const char *reason)
{
    char line[120];
    char notice[sizeof(s->notice)];
    const int was_home = def != NULL && strcmp(def->id, home_id(s)) == 0;

    first_line(reason, line, sizeof(line));
    snprintf(notice, sizeof(notice), "『%s』停下來了：%s", def != NULL ? def->name : "App", line);
    ++s->failures;
    ew_logf(s, "app %s stopped: %s", def != NULL ? def->id : "?", line);
    ew_fg_stop(s);
    snprintf(s->notice, sizeof(s->notice), "%s", notice);
    if (was_home) {
        if (ew_show_text(s, "主畫面停下來了", line) != 0) {
            ew_logf(s, "cannot even draw the fallback screen");
        }
        return;                              /* 按左鍵再試一次 */
    }
    ew_fg_go_home(s, notice);
}

void ew_fg_go_home(ew_system *s, const char *notice)
{
    ew_fg_launch(s, home_id(s), notice);
}

void ew_fg_launch(ew_system *s, const char *id, const char *notice)
{
    const ew_app_def *def;
    char why[160], nbuf[sizeof(s->notice)];
    rt_platform pl;
    rt_limits lim;
    rt *r;
    size_t heap, len;

    if (strcmp(id, "~remote") == 0) {
        ew_fg_open_remote(s);
        return;
    }
    def = ew_fg_find(id);
    ew_fg_stop(s);
    if (def == NULL) {
        snprintf(why, sizeof(why), "找不到 app：%.40s", id);
        if (strcmp(id, home_id(s)) == 0) {
            fail_app(s, NULL, why);
        } else {
            ew_fg_go_home(s, why);
        }
        return;
    }
    ++s->launches;
    snprintf(nbuf, sizeof(nbuf), "%s", notice != NULL ? notice : "");
    snprintf(s->notice, sizeof(s->notice), "%s", nbuf);
    notice = nbuf[0] != '\0' ? nbuf : NULL;
    if (ew_apphost_bind(s, def, why, sizeof(why)) != 0) {
        fail_app(s, def, why);
        return;
    }
    heap = def->heap_limit != 0 ? def->heap_limit : (s->p.heap_limit != 0 ? s->p.heap_limit : EW_SYS_DEFAULT_HEAP_LIMIT);
    if (heap > EW_SYS_MAX_HEAP_LIMIT) {
        heap = EW_SYS_MAX_HEAP_LIMIT;
    }
    pl.ctx = s;
    pl.now = rt_now;
    pl.send = ew_apphost_send;
    pl.load = rt_load;
    pl.unload = rt_unload;
    pl.raw_alloc = rt_alloc;
    lim.mem_limit = heap;
    lim.instr_limit = s->p.instr_limit != 0 ? s->p.instr_limit : EW_SYS_DEFAULT_INSTR_LIMIT;
    lim.time_limit_s = 0.0;                 /* 裝置沒有可靠的每 task CPU 時間，用指令數 */
    s->fg_def = def;                        /* rt_new 載入內建 Lua 檔不會用到它，但 app 的 main.lua 載入時（init 之後）會 */
    r = rt_new(&pl, &lim, 0);
    if (r == NULL || rt_init_error(r) != NULL) {
        snprintf(why, sizeof(why), "%s", r != NULL ? rt_init_error(r) : "記憶體不足");
        if (r != NULL) {
            rt_free(r);
        }
        fail_app(s, def, why);
        return;
    }
    ew_lock(s);
    s->rt = r;
    ew_unlock(s);
    s->fg_kind = EW_FG_APP;
    s->launched_ms = s->p.now_ms(s->p.ctx);
    len = ew_apphost_init_msg(s, def, notice);
    if (len == 0) {
        fail_app(s, def, "啟動訊息太大");
        return;
    }
    (void)rt_deliver(r, s->msgbuf, len);
    ew_apphost_announce_offline(s);
    ew_fg_after_turn(s);
}

/* 一輪事件處理完：先把排著的呼叫一一回覆；再看有沒有錯、HOME、quit、要換的前景。 */
void ew_fg_after_turn(ew_system *s)
{
    char id[sizeof(s->pending_launch)];

    for (;;) {
        if (s->rt == NULL) {
            return;
        }
        (void)ew_apphost_pump(s);
        if (s->home_posted != s->home_taken) {       /* 左鍵點過了（可能正在中止一個忙的 app）：回首頁，不算 app 的錯 */
            ++s->home_taken;
            ++s->home_skip;
            ew_fg_go_home(s, NULL);
            return;
        }
        if (s->fail[0] != '\0') {
            char reason[sizeof(s->fail)];
            const ew_app_def *def = s->fg_def;
            snprintf(reason, sizeof(reason), "%s", s->fail);
            fail_app(s, def, reason);
            return;
        }
        if (s->rt != NULL && rt_quit_requested(s->rt)) {
            ew_fg_go_home(s, NULL);
            return;
        }
        if (s->pending_launch[0] != '\0') {
            snprintf(id, sizeof(id), "%s", s->pending_launch);
            s->pending_launch[0] = '\0';
            ew_fg_launch(s, id, NULL);
            return;
        }
        if (s->npend == 0) {
            return;
        }
    }
}

/* 把 Hub 上的 app 借這塊螢幕送來的最後一張畫面變成前景 */
void ew_fg_open_remote(ew_system *s)
{
    size_t alen = 0, rlen = 0;
    ncbor_w w;

    ew_lock(s);
    if (s->stash_len == 0 || s->stash == NULL) {
        ew_unlock(s);
        ew_fg_go_home(s, NULL);
        return;
    }
    ncbor_w_init(&w, s->argbuf, EW_ARG_MAX);
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "scene");
    ncbor_w_raw(&w, s->stash, s->stash_len);
    ew_unlock(s);
    ew_fg_stop(s);
    alen = w.len;
    s->fg_kind = EW_FG_REMOTE;
    s->rk_head = s->rk_tail = 0;
    s->rt_head = s->rt_tail = 0;
    ++s->launches;
    if (w.overflow || node_local_call(s->node, "screen", "show", s->argbuf, alen, s->outbuf, EW_OUT_MAX, &rlen) != 0) {
        ew_logf(s, "cannot show the remote screen");
    }
}
