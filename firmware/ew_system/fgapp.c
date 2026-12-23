/* 前景 app 的生命週期：同時只有一個 Lua state；開新 app 前把舊的 rt_free；錯誤或超限就關掉、回首頁、畫面最上面一行說明。 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

static const char *home_id(const ew_system *s)
{
    return s->p.home_id != NULL ? s->p.home_id : "home";
}

int ew_fg_is_home(const ew_system *s, const char *id)
{
    return strcmp(id, home_id(s)) == 0;
}

/* ---- rt_platform（核心要的東西，全由系統層轉給平台） */

static uint32_t rt_now_ms(void *ctx)
{
    ew_system *s = (ew_system *)ctx;
    return s->p.now_ms(s->p.ctx);
}

static int rt_load(void *ctx, const char *relpath, const char **buf, size_t *len, const char **why)
{
    ew_system *s = (ew_system *)ctx;
    unsigned i;

    if (why != NULL) {
        *why = "讀取失敗";
    }
    if (s->fg_def == NULL) {
        return RT_LOAD_NOT_FOUND;
    }
    if (s->fg_def->src != EW_SRC_BUILTIN) {          /* SD 卡或內建儲存上的 app：檔案在它的資料夾裡，用的時候才讀（讀完 rt_unload 釋放） */
        const ew_fs *fs = s->p.fs[s->fg_def->src - 1];
        char path[EW_APP_ID_MAX + 96];
        size_t n = 0;
        int is_dir = 0;
        uint8_t *mem;
        unsigned slot;
        if (fs == NULL || ew_app_file_path(s->fg_def, relpath, path, sizeof(path)) != 0 || fs->stat(fs->ctx, path, &is_dir, &n) != 0 || is_dir) {
            return RT_LOAD_NOT_FOUND;
        }
        for (slot = 0; slot < 2 && s->loaded[slot] != NULL; ++slot) {
        }
        if (slot == 2 || n > 262144u) {
            return RT_LOAD_TOO_LONG;
        }
        mem = (uint8_t *)ew_alloc(s, n + 1u);
        if (mem == NULL || fs->read(fs->ctx, path, 0, mem, n, &n) != 0) {
            ew_free(s, mem);
            return RT_LOAD_FAIL;
        }
        s->loaded[slot] = mem;
        *buf = (const char *)mem;
        *len = n;
        return RT_LOAD_OK;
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
    ew_system *s = (ew_system *)ctx;
    unsigned slot;

    for (slot = 0; slot < 2; ++slot) {
        if (s->loaded[slot] != NULL && (const char *)s->loaded[slot] == buf) {
            ew_free(s, s->loaded[slot]);
            s->loaded[slot] = NULL;
        }
    }
}

static void *rt_alloc(void *ctx, void *ptr, size_t n)
{
    ew_system *s = (ew_system *)ctx;
    return s->p.alloc(s->p.ctx, ptr, n);
}

/* 這個 app 的 Lua heap 上限：app.toml 的 heap_kb，沒有就用平台的預設，不超過系統的最大值（啟動與 sys.app.get 共用這一個算法） */
uint32_t ew_fg_heap_limit(const ew_system *s, const ew_app_def *def)
{
    uint32_t heap = def->heap_limit != 0 ? def->heap_limit : (s->p.heap_limit != 0 ? (uint32_t)s->p.heap_limit : EW_SYS_DEFAULT_HEAP_LIMIT);

    heap = heap > EW_SYS_MAX_HEAP_LIMIT ? EW_SYS_MAX_HEAP_LIMIT : heap;
#if EW_CAP_SYS_OVERLAY
    if (s->ovl.open) {                      /* the overlay lives next to the paused foreground app: the shell gives it a smaller heap */
        const uint32_t cap = s->p.shell->overlay.heap_limit != 0 ? s->p.shell->overlay.heap_limit : EW_OVERLAY_DEFAULT_HEAP;
        heap = heap > cap ? cap : heap;
    }
#endif
    return heap;
}

/* ---- 停掉前景 */

void ew_fg_stop(ew_system *s)
{
    rt *old;

    ew_store_flush(s, 1);                   /* 這個 app 的 weave.store 改過還沒存的先存好 */
    ew_blob_session_end(s);                 /* its blobs and its recording go with it (the generation is still its own) */
    ew_lock(s);
    old = s->rt;
    s->rt = NULL;                           /* 先在鎖裡拿掉指標：投遞 HOME 的 task 不會再碰到快被釋放的 rt */
    ew_unlock(s);
    if (old != NULL) {
        rt_stats st;
        rt_stats_get(old, &st);
        s->limit_hits += st.limit_hits;
        ew_res_app_stopped(s, s->fg_def, st.mem_peak);
        rt_free(old);
    }
    ew_apphost_reset_app(s);
    s->fg_def = NULL;
    s->fg_kind = EW_FG_NONE;
    s->lock_ui = 0;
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
    if (s->pass_run) {                       /* 小工具的快照更新出錯：只記 log，不打擾畫面（widget_pass.c 停掉它、接著下一個） */
        return;
    }
    if (ew_overlay_is_open(s)) {             /* the running app is the overlay: close it and the foreground app goes on (no notice, no home) */
        ew_overlay_close(s, "error");
        return;
    }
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

static void launch_ex(ew_system *s, const char *id, const char *notice);
static void start_app(ew_system *s, const ew_app_def *def, const char *notice, int pass);

int ew_fg_home_in_front(const ew_system *s)
{
    return s->fg_kind == EW_FG_APP && s->fg_def != NULL && !ew_overlay_is_open(s) && ew_fg_is_home(s, s->fg_def->id);
}

/* 停掉前景：先給它一輪存狀態；記下它是誰（sys.app.get 的 from） */
static void leave_front(ew_system *s, const char *to)
{
    if (s->fg_kind != EW_FG_NONE) {
        snprintf(s->leaving, sizeof(s->leaving), "%s", s->fg_kind == EW_FG_REMOTE ? "~remote" : (s->fg_def != NULL ? s->fg_def->id : ""));
    }
    ew_recent_input(s);
    ew_app_background(s, ew_fg_is_home(s, to) ? "home" : (strcmp(to, EW_LOCK_APP_ID) == 0 ? "lock" : "switch"));   /* 舊的 app 馬上被停掉：先給它一輪存狀態 */
    ew_fg_stop(s);
}

/* 回首頁：馬上開，畫的是現有的快照；該更新的小工具在它後面跑（widget_pass.c） */
void ew_fg_go_home(ew_system *s, const char *notice)
{
    if (ew_fg_home_in_front(s)) {
        ew_recent_drop(s, s->fg_def->id);       /* home again from home: its beginning, not the place it is at */
    }
    ew_pass_ask(s);
    ew_pass_home_reads(s);
    launch_ex(s, home_id(s), notice);
}

void ew_fg_launch(ew_system *s, const char *id, const char *notice)
{
    if (strcmp(id, home_id(s)) == 0 && strcmp(id, "~remote") != 0) {
        ew_fg_go_home(s, notice);               /* 回首頁一律經 go_home：小工具的快照更新 */
        return;
    }
    launch_ex(s, id, notice);
}

/* 鎖定狀態唯一的寫入點（待機頁在畫面上＝鎖著）：和 ew_system_lock_state 讀的是同一份，變了就存起來（開機鎖定規則要讀它，ew_boot_locked）。
 * 請求（lock_req）在這裡結束：待機頁畫好了、或鎖不起來，請求都算處理完。 */
static void lock_set(ew_system *s, int on)
{
    int changed;

    ew_lock(s);
    changed = s->standby != on;
    s->standby = on;
    s->lock_req = 0;
    if (changed) {
        s->lock_clock_paused = 0;                  /* the clock of a new lock, or of the screen that comes back, is never paused */
        s->lock_day = -1;                          /* 省電鎖屏的日期行還沒為這次鎖定畫過（lockscreen.c 畫時記下） */
    }
    ew_unlock(s);
    if (changed) {
        s->ambient_once = !on;                     /* the updates of the unlock itself are ambient too (ew_fg_standby clears it when the app that comes back has had its first turn) */
        ew_logf(s, on ? "standby: locked" : "standby: unlocked");
        if (s->p.lock_store != NULL) {
            s->p.lock_store(s->p.ctx, on);
        }
    }
}

/* 待機：進待機頁（記下進去之前的前景）／回到進待機之前的前景（on＝0 只在鎖著時呼叫：呼叫者是滑桿與電源鍵事件，都先看過 s->standby） */
void ew_fg_standby(ew_system *s, int on)
{
    if (on) {
        ew_overlay_close(s, "lock");               /* the lock screen replaces the foreground app; an overlay over it goes first */
        if (s->standby || ew_app_find(s, EW_LOCK_APP_ID) == NULL) {
            lock_set(s, s->standby);
            return;
        }
        if (s->hub) {
            ew_net_mark_synced(s);                 /* the device was online until now: the lock screen shows this moment as its last sync (before the lock screen is drawn) */
        }
        s->standby_prev_kind = s->fg_kind;
        snprintf(s->standby_from, sizeof(s->standby_from), "%s", s->fg_from);
        ew_swipe_init(&s->swipe);                  /* 新的鎖定畫面：滑桿手勢重新起算 */
        snprintf(s->standby_prev, sizeof(s->standby_prev), "%s", s->fg_kind == EW_FG_REMOTE ? "~remote" : (s->fg_def != NULL ? s->fg_def->id : home_id(s)));
        node_present_nowait(s->node, 0);           /* the power loop may put the device to sleep as soon as it reads "locked": the lock screen has to be on the panel by then */
        launch_ex(s, EW_LOCK_APP_ID, NULL);
        lock_set(s, s->fg_kind == EW_FG_APP && s->fg_def != NULL && strcmp(s->fg_def->id, EW_LOCK_APP_ID) == 0);
        node_present_nowait(s->node, !s->standby);
        return;
    }
    lock_set(s, 0);
    node_present_nowait(s->node, 1);
    if (strcmp(s->standby_prev, "~remote") == 0 || s->standby_prev_kind == EW_FG_REMOTE) {
        ew_fg_open_remote(s);
    } else {
        s->fg_reason = "unlock";
        snprintf(s->from_next, sizeof(s->from_next), "%s", s->standby_from);
        s->from_next_set = 1;
        ew_fg_launch(s, s->standby_prev[0] != '\0' ? s->standby_prev : home_id(s), NULL);
        s->from_next_set = 0;
    }
    s->ambient_once = 0;                           /* what the app draws after this is the user's own doing */
}

/* The lock screen app again (the power loop calls it when a sync window ended): its widgets and battery are drawn from the new data; the node refreshes only what changed.
 * The clock block is not the app's: it is added to every scene of the lock screen (lockscreen.c) and the minute tick redraws it without this. */
void ew_fg_standby_refresh(ew_system *s)
{
    if (s->standby) {
        launch_ex(s, EW_LOCK_APP_ID, NULL);
        lock_set(s, s->fg_kind == EW_FG_APP && s->fg_def != NULL && strcmp(s->fg_def->id, EW_LOCK_APP_ID) == 0);
    }
}

static void launch_ex(ew_system *s, const char *id, const char *notice)
{
    const ew_app_def *def;
    char why[160], nbuf[sizeof(s->notice)];

    ew_overlay_close(s, "switch");           /* another app is going to the front: an overlay over the old one goes first */
    if (strcmp(id, "~remote") == 0) {
        lock_set(s, 0);
        ew_fg_open_remote(s);
        return;
    }
    if (strcmp(id, EW_LOCK_APP_ID) != 0) {
        lock_set(s, 0);
    }
    def = ew_app_find(s, id);
    leave_front(s, id);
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
    if (s->from_next_set) {                 /* the unlock gives the app back the place it came from */
        snprintf(s->fg_from, sizeof(s->fg_from), "%s", s->from_next);
        s->from_next_set = 0;
    } else if (strcmp(s->leaving, id) != 0) {     /* an app that starts itself again (the update page does, to show its result) came from where it came from */
        snprintf(s->fg_from, sizeof(s->fg_from), "%s", s->leaving);
    }
    s->leaving[0] = '\0';
    snprintf(nbuf, sizeof(nbuf), "%s", notice != NULL ? notice : "");
    snprintf(s->notice, sizeof(s->notice), "%s", nbuf);
    notice = nbuf[0] != '\0' ? nbuf : NULL;
    /* The picture first: the app starts behind it. Not when this start leads somewhere else than the app's usual first page (a deep link, a question, the panel a key asked for, launch arguments, a notice). */
    if (notice == NULL && s->next_launch_len == 0 && !(s->open_arg[0] != '\0' && strcmp(id, "settings") == 0) && !(s->ask_app[0] != '\0' && strcmp(id, "ask") == 0) &&
        !(s->home_panel != 0 && ew_fg_is_home(s, id))) {
        ew_recent_show(s, def);
    }
    if (ew_apphost_bind(s, def, ew_fg_is_home(s, id) ? EW_BIND_LATER : EW_BIND_WAIT, why, sizeof(why)) != 0) {
        fail_app(s, def, why);
        return;
    }
    start_app(s, def, notice, 0);
}

/* The common tail of a start: chrome, permissions, store, the Lua state, the init message, the first turn. The foreground app (or the overlay, ew_fg_start_overlay) is `def`; the old one is gone. */
static void start_app(ew_system *s, const ew_app_def *def, const char *notice, int pass)
{
    char why[160];
    rt_platform pl;
    rt_limits lim;
    rt *r;
    size_t heap, len;

    ew_panel_step(s);
    if (!pass && s->next_launch_len > 0) {            /* the launch arguments the one who started this app gave (sys.app.get: launch) */
        memcpy(s->launch, s->next_launch, s->next_launch_len);
        s->launch_len = s->next_launch_len;
        s->next_launch_len = 0;
    }
    if (!pass) {                            /* what is pressed on an older picture is not for this app */
        s->pic_no = s->pic_first = s->launch_mark != 0u ? s->launch_mark : ++s->marks;
        s->launch_mark = 0u;
    }
    ew_chrome_reset(s, def);                /* 外框回到 app.toml 的預設；權限、weave.store 讀進來；整分鐘從現在算起 */
    ew_perm_load(s, def);
    s->fg_def = def;
    ew_store_load(s, def);
    ew_app_minute_arm(s);
    heap = ew_fg_heap_limit(s, def);
    memset(&pl, 0, sizeof(pl));
    memset(&lim, 0, sizeof(lim));
    pl.ctx = s;
    pl.now_ms = rt_now_ms;
    pl.send = ew_apphost_send;
    pl.load = rt_load;
    pl.unload = rt_unload;
    pl.raw_alloc = rt_alloc;
    lim.mem_limit = heap;
    lim.instr_limit = s->p.instr_limit != 0 ? s->p.instr_limit : EW_SYS_DEFAULT_INSTR_LIMIT;
                                            /* no time_limit_s：裝置沒有可靠的每 task CPU 時間，用單位數 */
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
    ew_panel_step(s);
    ew_lock(s);
    s->rt = r;
    ew_unlock(s);
    s->fg_kind = EW_FG_APP;
    s->lock_ui = strcmp(def->id, EW_LOCK_APP_ID) == 0;   /* the clock block and the ambient hint go with the lock screen app */
    s->launch_pass = pass;
    len = ew_apphost_init_msg(s, def, notice);
    if (len == 0) {
        fail_app(s, def, "啟動訊息太大");
        return;
    }
    (void)rt_deliver(r, s->msgbuf, len);
    ew_apphost_announce_offline(s);
    ew_fg_after_turn(s);
    if (!pass && s->rt == r) {
        ew_app_foreground(s);               /* 啟動完成（它的 main 跑完、訂閱都登記了）：告訴它到前景了 */
        s->fg_reason = "launch";
    }
}

/* 快照更新：啟動這一輪（含它發出的呼叫）處理完，它的事就做完了——請它結束（和 Hub 叫 app 結束同一種 quit 訊息）。停掉它是呼叫者的事（widget_pass.c）。 */
void ew_fg_start_pass(ew_system *s, const ew_app_def *def)
{
    char why[160];
    ncbor_w w;

    ++s->launches;
    if (ew_apphost_bind(s, def, EW_BIND_NEVER, why, sizeof(why)) != 0) {
        fail_app(s, def, why);
        return;
    }
    start_app(s, def, NULL, 1);
    if (s->rt == NULL || s->pass_yield || s->fail[0] != '\0' || rt_quit_requested(s->rt)) {
        return;
    }
    ncbor_w_init(&w, s->msgbuf, EW_MSG_MAX);
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "op");
    ncbor_w_text(&w, "quit");
    (void)rt_deliver(s->rt, s->msgbuf, w.len);
    ew_fg_after_turn(s);
    if (!s->pass_yield && s->fail[0] == '\0' && !rt_quit_requested(s->rt)) {
        ew_logf(s, "app %s did not quit after its widget pass; stopping it", def->id);
    }
}

/* 快照更新的一輪事件處理完：沒有前景可換，錯誤、結束、讓路都由 widget_pass.c 收尾 */
static void after_pass_turn(ew_system *s)
{
    while (!s->pass_yield && s->rt != NULL) {
        (void)ew_apphost_pump(s);
        if (s->pass_yield) {
            return;
        }
        if (s->fail[0] != '\0') {
            char reason[sizeof(s->fail)];
            snprintf(reason, sizeof(reason), "%s", s->fail);
            fail_app(s, s->fg_def, reason);
            return;
        }
        s->pending_launch[0] = '\0';
        if (rt_quit_requested(s->rt) || s->npend == 0) {
            return;
        }
    }
}

/* 一輪事件處理完：先把排著的呼叫一一回覆；再看有沒有錯、HOME、quit、要換的前景。 */
static void after_turn_inner(ew_system *s)
{
    char id[sizeof(s->pending_launch)];

    for (;;) {
        if (s->rt == NULL) {
            return;
        }
        (void)ew_apphost_pump(s);
        if (s->settings_event && s->rt != NULL) {      /* 這個 app 的設定剛被改了（回覆已經送出）：通知它；它可能又發出新的呼叫，下面照常處理 */
            s->settings_event = 0;
            ew_settings_deliver(s);
            (void)ew_apphost_pump(s);
        }
        if (s->home_posted != s->home_taken) {       /* 左鍵點過了（可能正在中止一個忙的 app）：回首頁，不算 app 的錯 */
            ++s->home_taken;
            ++s->home_skip;
            if (ew_overlay_is_open(s)) {             /* HOME closes an overlay and leaves the foreground app where it is */
                ew_overlay_close(s, "home");
            } else {
                ew_fg_go_home(s, NULL);
            }
            return;
        }
        if (ew_overlay_turn_end(s)) {                /* an app asked for an overlay, the overlay asked to close or quit, or it asked for another app */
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
            if (!ew_overlay_after_ask(s, id)) {          /* the answer of a question an overlay raised: back to the overlay, not to the app in the foreground */
                ew_fg_launch(s, id, NULL);
            }
            return;
        }
        if (s->npend == 0) {
            if (s->chrome_dirty) {
                s->chrome_dirty = 0;
                ew_chrome_refresh(s, 0);
            }
            if (s->full_req) {                          /* 設定頁的「清除殘影」：app 該畫的都畫完了，整頁刷新一次 */
                s->full_req = 0;
                ew_full_refresh(s);
            }
            return;
        }
    }
}

void ew_fg_after_turn(ew_system *s)
{
    if (s->pass_run) {
        after_pass_turn(s);
    } else {
        after_turn_inner(s);
    }
    ew_store_flush(s, 0);                   /* 這一輪裡 weave.store.set 改的，一輪結束才寫進持久的 kv（同一輪改十個鍵只寫一次） */
}

/* 把 Hub 上的 app 借這塊螢幕送來的最後一張畫面變成前景 */
void ew_fg_open_remote(ew_system *s)
{
    size_t alen = 0, rlen = 0;
    ncbor_w w;

    ew_overlay_close(s, "switch");
    ew_lock(s);
    if (s->stash_len == 0 || s->stash == NULL) {
        ew_unlock(s);
        ew_fg_go_home(s, NULL);
        return;
    }
    ew_unlock(s);
    ew_recent_input(s);
    ew_app_background(s, "switch");
    ew_fg_stop(s);
    ew_lock(s);                                         /* only now: stopping an app that borrowed from the Hub writes its release into argbuf */
    ncbor_w_init(&w, s->argbuf, EW_ARG_MAX);
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "scene");
    ncbor_w_raw(&w, s->stash, s->stash_len);
    ew_unlock(s);
    alen = w.len;
    s->fg_kind = EW_FG_REMOTE;
    s->rk_head = s->rk_tail = 0;
    s->rt_head = s->rt_tail = 0;
    ++s->launches;
    if (!w.overflow) {                                  /* the only addition to a remote scene is the refresh hint (an unlock puts it back) */
        const size_t clen = ew_scene_compose(s, s->argbuf, alen, NULL, s->msgbuf, EW_MSG_MAX);
        if (clen > 0 && clen <= EW_ARG_MAX) {
            memcpy(s->argbuf, s->msgbuf, clen);
            alen = clen;
        }
    }
    node_show_mark(s->node, ++s->marks);
    if (w.overflow || node_local_call(s->node, "screen", "show", s->argbuf, alen, s->outbuf, EW_OUT_MAX, &rlen) != 0) {
        ew_logf(s, "cannot show the remote screen");
    }
}

/* Start `id` in the foreground with launch arguments (a CBOR map; NULL or 0 = none): the side key's long press, an app that was asked for a mode. */
void ew_fg_launch_with(ew_system *s, const char *id, const uint8_t *launch, size_t launch_len)
{
    s->next_launch_len = 0;
    if (launch != NULL && launch_len > 0 && launch_len <= sizeof(s->next_launch)) {
        memcpy(s->next_launch, launch, launch_len);
        s->next_launch_len = launch_len;
    }
    ew_fg_launch(s, id, NULL);
    s->next_launch_len = 0;                  /* a start that did not happen (no such app) does not leave arguments for the next one */
}

#if EW_CAP_SYS_OVERLAY
/* The overlay app, in the running-app fields that overlay.c emptied (the foreground app is parked). A failure ends the overlay again (fail_app). */
void ew_fg_start_overlay(ew_system *s, const ew_app_def *def)
{
    char why[160];

    ++s->launches;
    if (ew_apphost_bind(s, def, EW_BIND_WAIT, why, sizeof(why)) != 0) {
        s->fg_def = def;
        fail_app(s, def, why);
        return;
    }
    start_app(s, def, NULL, 0);
}
#endif
