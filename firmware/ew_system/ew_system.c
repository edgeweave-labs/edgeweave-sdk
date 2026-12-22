/* ew_system：系統層的對外介面與每一圈的工作（投遞、輸入分派、計時）。app 的生命週期在 fgapp.c、呼叫路由在 apphost.c。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ew_sys_priv.h"

static const char *const k_btn_name[] = {"", "down", "up", "click", "long"};
static const char *const k_touch_name[] = {"", "tap", "down", "move", "up"};

/* ---- 建立與釋放 */

ew_system *ew_system_new(const ew_sysplat *plat, node *n)
{
    ew_system *s;
    ew_keymap km;

    if (plat == NULL || n == NULL || plat->now_ms == NULL || plat->alloc == NULL || plat->shell == NULL) {
        return NULL;
    }
    s = (ew_system *)plat->alloc(plat->ctx, NULL, sizeof(*s));
    if (s == NULL) {
        return NULL;
    }
    memset(s, 0, sizeof(*s));
    ew_latency_init(&s->latency);
    ew_inbox_init(&s->inbox);
    s->p = *plat;
    s->node = n;
    s->argbuf = (uint8_t *)ew_alloc(s, EW_ARG_MAX + 64u);
    s->outbuf = (uint8_t *)ew_alloc(s, EW_OUT_MAX);
    s->msgbuf = (uint8_t *)ew_alloc(s, EW_MSG_MAX);
    if (s->argbuf == NULL || s->outbuf == NULL || s->msgbuf == NULL) {
        ew_system_free(s);
        return NULL;
    }
    ew_keymap_default(&plat->shell->keys, &km);
    ew_keyroute_init(&s->kr, &plat->shell->keys, &km);
    s->boot_ms = s->p.now_ms(s->p.ctx);
    if (s->p.status != NULL) {             /* Wi-Fi 的起始狀態：之後 ew_system_wifi_changed 才能判斷有沒有翻轉 */
        ew_status st;
        memset(&st, 0, sizeof(st));
        st.battery = -1;
        st.heap_free_kb = -1;
        s->p.status(s->p.ctx, &st);
        s->wifi = st.wifi != 0;
    }
    ew_apphost_build_caps(s);
    ew_settings_load(s);                   /* 系統設定：按鍵對照、殘影清除（待機分鐘由電源迴圈問 ew_system_standby_min） */
    ew_mark_init(s);                       /* Debug Mode 還開著（重開機記得）：第一張畫面就要有標示 */
    ew_update_load(s);                     /* 系統更新的小紀錄：上次看到的版本、這次開機是不是更新來的 */
    return s;
}

void ew_system_free(ew_system *s)
{
    if (s == NULL) {
        return;
    }
    ew_overlay_close(s, "stop");           /* an open overlay first: the running app is the overlay's, the foreground app is parked */
    ew_fg_stop(s);
    ew_blob_free_all(s);
    ew_remote_free(s);
    ew_usb_free(s);
    ew_mark_free(s);
    ew_free(s, s->argbuf);
    ew_free(s, s->outbuf);
    ew_free(s, s->msgbuf);
    ew_free(s, s->lastshow);
    ew_recent_free(s);
    ew_free(s, s->res.tmp);
    ew_free(s, s->stash);
    ew_widgets_free(s);
    ew_appcat_free(s);
    s->p.alloc(s->p.ctx, s, 0);
}

int ew_system_start(ew_system *s)
{
    const char *home = s->p.home_id != NULL ? s->p.home_id : "home";
    ew_res_start(s);                       /* 24 小時電源帳：讀回上次存的 */
    ew_install_recover(s);                 /* 上次安裝、退回、移除中斷留下的資料夾（install.c）：先收拾，掃描才看得到一致的樣子 */
    ew_appcat_scan(s);                     /* 內建的、SD 卡的、內建儲存的 app：同一支解析器、同一張目錄 */
    if (ew_app_find(s, home) == NULL) {
        return -1;
    }
    ew_widgets_init(s);                    /* 宣告了 [widget] 的 app 先佔一格、讀回上次存的快照與順序（首頁一開機就有內容） */
    /* 選第一個前景 app 的地方，也是開機鎖定的唯一規則（ew_boot_locked，power_policy.h）：鎖著就直接進待機頁（回到首頁是解鎖之後的事），不先畫一次首頁。
     * 沒有待機 app 的映像（鎖不起來）照舊進首頁。最後把開機的鎖定狀態存起來（之後軟體重開機的規則要讀它）。 */
    if (ew_boot_locked(s->p.boot, s->p.lock_load != NULL ? s->p.lock_load(s->p.ctx) : -1)) {
        ew_lock_request(s);
        ew_fg_standby(s, 1);
    }
    if (!s->standby) {
        ew_fg_launch(s, ew_update_boot_app(s, home), NULL);      /* 更新完（或失敗）的第一次開機：先給人看結果，再回首頁 */
    }
    if (s->p.lock_store != NULL) {
        s->p.lock_store(s->p.ctx, s->standby);
    }
    return 0;
}

/* ---- 投遞（別的 task 呼叫：只放佇列、設旗子） */

void ew_push_event(ew_system *s, const ew_ev *e)
{
    ew_lock(s);
    ew_pass_give_way(s, e);                /* a widget update that is running makes way for the user */
    (void)ew_inbox_push(&s->inbox, e);     /* a full ring drops the new event (best effort); a move right behind a move replaces it (ew_inbox.h) */
    ew_unlock(s);
    if (s->p.wake != NULL) {
        s->p.wake(s->p.ctx);
    }
}

/* What a locked device accepts. There is one rule and it is here, next to the lock state:
 *   - the slider (touch): judged by handle_event, because a drag has to be followed from its first point to its last (ew_swipe.c);
 *   - the power key: a short press is an event of its own (ew_system_power_click, EW_EV_POWER_CLICK), queued in order with every other input and judged by handle_event; a long press is the shutdown (the power loop);
 *   - the rescue combo (the shell's rescue key held at boot) is not an input of the lock rule: rescue.c reads it at the door, before this rule;
 *   - everything else is dropped before it is queued: the bottom keys, the side key, the volume keys. No event, no redraw, no change of what the app that comes back will see.
 * The lock is "requested" from the moment the power loop asks for it, so a key pressed while the lock screen is still being drawn is dropped too. */
static int locked(ew_system *s)
{
    int on;

    ew_lock(s);
    on = s->standby || s->lock_req;
    ew_unlock(s);
    return on;
}

void ew_system_post_key(ew_system *s, int pkey, int code)
{
    ew_ev e;

    ew_rescue_key(s, pkey, code, s->p.now_ms(s->p.ctx));   /* the rescue combo is judged first, before the lock can drop the key: see rescue.c */
    if (locked(s)) {
        return;
    }
    memset(&e, 0, sizeof(e));
    e.type = EW_EV_KEY;
    e.pkey = (int8_t)pkey;
    e.code = (uint8_t)code;
    e.t = s->p.now_ms(s->p.ctx);
    if (pkey == s->p.shell->keys.home_pkey && code == EW_KEY_CLICK) {
        /* HOME 永遠回得來：不等 ui task 空下來，現在就叫正在跑的那一輪停（app 看不到這顆鍵） */
        ew_lock(s);
        ++s->home_posted;
        s->net_cancel = 1;                  /* 進行中的網路請求盡快放棄 */
        ew_pass_give_way(s, &e);            /* 正在跑的若是小工具的更新：停下來是讓路，不是出錯 */
        if (s->rt != NULL) {
            rt_request_abort(s->rt);
        }
        ew_unlock(s);
    }
    ew_push_event(s, &e);
}

void ew_system_post_touch(ew_system *s, int kind, int x, int y)
{
    ew_ev e;

    memset(&e, 0, sizeof(e));
    e.type = EW_EV_TOUCH;
    e.kind = (uint8_t)kind;
    e.x = (int16_t)x;
    e.y = (int16_t)y;
    e.t = s->p.now_ms(s->p.ctx);
    ew_push_event(s, &e);
}

void ew_lock_request(ew_system *s)
{
    ew_lock(s);
    if (!s->standby && !s->lock_req) {
        s->lock_req = 1;
        s->lock_since = s->p.now_ms(s->p.ctx);
    }
    ew_unlock(s);
}

void ew_system_request_lock(ew_system *s)
{
    ew_ev e;
    int post;

    ew_lock(s);
    post = !s->standby && !s->lock_req;    /* already locked (or requested): not queued again */
    ew_unlock(s);
    if (!post) {
        return;
    }
    ew_lock_request(s);
    memset(&e, 0, sizeof(e));
    e.type = EW_EV_LOCK;
    e.t = s->p.now_ms(s->p.ctx);
    ew_push_event(s, &e);
}

/* The two power key inputs. Neither reads the lock state: what a press means (lock, or unlock back to the previous page) is decided when the event is handled, from the lock state of that moment,
 * after every input that was queued before it. The caller's own view of the lock may be older than the queue; the event is not. */
static void post_power(ew_system *s, int type)
{
    ew_ev e;

    memset(&e, 0, sizeof(e));
    e.type = (uint8_t)type;
    e.t = s->p.now_ms(s->p.ctx);
    ew_push_event(s, &e);
}

void ew_system_power_click(ew_system *s)
{
    post_power(s, EW_EV_POWER_CLICK);
}

void ew_system_power_wake(ew_system *s)
{
    post_power(s, EW_EV_POWER_WAKE);
}

int ew_system_lock_state(ew_system *s, uint32_t *since_ms)
{
    int st;

    ew_lock(s);
    st = s->standby ? EW_LOCK_ON : (s->lock_req ? EW_LOCK_PENDING : EW_LOCK_OFF);
    if (since_ms != NULL) {
        *since_ms = s->lock_since;
    }
    ew_unlock(s);
    return st;
}

/* The power loop woke the CPU for a clock tick or a sync window ended: the ui task runs its step (the minute tick of the lock screen is part of it). No event: the step finds the work itself. */
void ew_system_timer_wake(ew_system *s)
{
    ++s->wake_req;
    if (s->p.wake != NULL) {
        s->p.wake(s->p.ctx);
    }
}

void ew_system_lock_redraw(ew_system *s)
{
    ew_ev e;

    if (s->hub) {
        ew_net_mark_synced(s);               /* the window reached the Hub: that is the sync the lock screen shows the time of */
    }
    ++s->wake_req;
    memset(&e, 0, sizeof(e));
    e.type = EW_EV_LOCK_REDRAW;
    e.t = s->p.now_ms(s->p.ctx);
    ew_push_event(s, &e);
}

/* The clock of the lock screen shows --:-- (paused) or the time. The state is set here, at once, so the power loop's next look already sees it; the drawing is an event of the ui task (ew_lock_clock_redraw). */
void ew_system_lock_pause_clock(ew_system *s, int paused)
{
    ew_ev e;
    int change;

    ew_lock(s);
    change = s->standby && (s->lock_clock_paused != 0) != (paused != 0);
    if (change) {
        s->lock_clock_paused = paused != 0;
    }
    ew_unlock(s);
    if (!change) {
        return;
    }
    memset(&e, 0, sizeof(e));
    e.type = EW_EV_LOCK_CLOCK;
    e.t = s->p.now_ms(s->p.ctx);
    ew_push_event(s, &e);
}

int ew_system_lock_clock_paused(ew_system *s)
{
    int on;

    ew_lock(s);
    on = s->lock_clock_paused;
    ew_unlock(s);
    return on;
}

int ew_system_queued(ew_system *s)
{
    int queued;

    ew_lock(s);
    queued = !ew_inbox_empty(&s->inbox);
    ew_unlock(s);
    return queued;
}

int ew_system_busy(ew_system *s)
{
    return ew_system_queued(s) || s->wake_req != s->wake_done;
}

uint32_t ew_system_input_ms(ew_system *s)
{
    uint32_t t;

    ew_lock(s);
    t = s->input_ms;
    ew_unlock(s);
    return t;
}

unsigned ew_system_lock_ticks(const ew_system *s)
{
    return s->lock_ticks;
}

void ew_system_latency_take(ew_system *s, node_lat_record *out)
{
    ew_lock(s);
    ew_latency_take(&s->latency, out);
    ew_unlock(s);
}

void ew_system_latency_commit(ew_system *s)
{
    ew_lock(s);
    ew_latency_commit(&s->latency);
    ew_unlock(s);
}

void ew_system_keymap_get(ew_system *s, ew_keymap *out)
{
    ew_lock(s);
    *out = s->kr.map;
    ew_unlock(s);
}

/* Wi-Fi 或 Hub 連線翻轉：記下快照過期，並向前景 app 發 net.status 的 changed（{link, online, hub}），狀態列的網路圖示跟著重畫。只在旗標真的變了才呼叫（墨水屏：沒變就不重畫）。 */
static void post_status_changed(ew_system *s)
{
    ++s->status_gen;
    ew_net_post_changed(s);
}

void ew_system_wifi_changed(ew_system *s, int up)
{
    const int was = s->wifi != 0;

    s->wifi = up != 0;
    if (was != (up != 0)) {
        post_status_changed(s);
    }
}

void ew_system_charging_changed(ew_system *s)
{
    ew_ev e;

    memset(&e, 0, sizeof(e));
    e.type = EW_EV_CHARGE;
    e.t = s->p.now_ms(s->p.ctx);
    ew_push_event(s, &e);
}

void ew_system_link_changed(ew_system *s)
{
    post_status_changed(s);
}

void ew_system_hub_changed(ew_system *s, int connected)
{
    ew_ev e;
    const int was = s->hub != 0;

    s->hub = connected != 0;
    if (was != (connected != 0)) {
        post_status_changed(s);
    }
    memset(&e, 0, sizeof(e));
    e.type = EW_EV_HUB;
    e.code = (uint8_t)(connected != 0);
    e.t = s->p.now_ms(s->p.ctx);
    ew_push_event(s, &e);
}

void ew_system_on_publish(void *sv, const char *cap_id, const char *data_name, const uint8_t *cbor, size_t len)
{
    ew_system *s = (ew_system *)sv;
    ew_ev e;

    if (len > sizeof(e.val) || strlen(cap_id) >= sizeof(e.cap) || strlen(data_name) >= sizeof(e.name)) {
        return;
    }
    memset(&e, 0, sizeof(e));
    e.type = EW_EV_DATA;
    memcpy(e.cap, cap_id, strlen(cap_id));
    memcpy(e.name, data_name, strlen(data_name));
    memcpy(e.val, cbor, len);
    e.vlen = (uint8_t)len;
    ew_push_event(s, &e);
}

int ew_system_scene_gate(void *sv, int origin)
{
    ew_system *s = (ew_system *)sv;

    if (origin == NODE_ORIGIN_LOCAL || s->fg_kind == EW_FG_REMOTE) {
        return NODE_GATE_PASS;
    }
    return NODE_GATE_STASH;                /* 本機螢幕歸前景 app：Hub 上的 app 照收照回成功，但不畫（存最後一張） */
}

void ew_system_scene_stash(void *sv, const uint8_t *cbor, size_t len)
{
    ew_system *s = (ew_system *)sv;

    if (len == 0 || len > EW_ARG_MAX) {
        return;
    }
    ew_lock(s);
    if (s->stash == NULL) {
        s->stash = (uint8_t *)ew_alloc(s, EW_ARG_MAX);
    }
    if (s->stash != NULL) {
        memcpy(s->stash, cbor, len);
        s->stash_len = len;
    }
    ew_unlock(s);
}

int ew_system_poll_key(ew_system *s, int *role, int *code)
{
    int got = 0;

    ew_lock(s);
    if (s->rk_head != s->rk_tail) {
        *role = s->rkeys[s->rk_head].role;
        *code = s->rkeys[s->rk_head].code;
        s->rk_head = (s->rk_head + 1u) % EW_REMOTE_Q;
        got = 1;
    }
    ew_unlock(s);
    return got;
}

int ew_system_poll_touch(ew_system *s, int *kind, int *x, int *y)
{
    int got = 0;

    ew_lock(s);
    if (s->rt_head != s->rt_tail) {
        *kind = s->rtouches[s->rt_head].kind;
        *x = s->rtouches[s->rt_head].x;
        *y = s->rtouches[s->rt_head].y;
        s->rt_head = (s->rt_head + 1u) % EW_REMOTE_Q;
        got = 1;
    }
    ew_unlock(s);
    return got;
}

/* ---- ui task */

static int pop_ev(ew_system *s, ew_ev *out)
{
    int got;

    ew_lock(s);
    got = ew_inbox_pop(&s->inbox, out);
    ew_unlock(s);
    return got;
}

void ew_full_refresh(ew_system *s)
{
    ew_present_last(s, "full");
}

static void deliver_key(ew_system *s, int role, int code)
{
    ew_recent_input(s);
    if (s->fg_kind == EW_FG_APP) {
        const ew_cap *cap = ew_apphost_role_cap(s, role);
        if (cap != NULL && code >= EW_KEY_DOWN && code <= EW_KEY_LONG) {
            uint8_t buf[16];
            ncbor_w w;
            ncbor_w_init(&w, buf, sizeof(buf));
            ncbor_w_text(&w, k_btn_name[code]);
            ew_apphost_deliver_data(s, cap, "event", buf, w.len);
            ew_fg_after_turn(s);
        }
    } else if (s->fg_kind == EW_FG_REMOTE && role > EW_ROLE_HOME) {   /* 遠端 app：輸入照舊經 node_core 發給 Hub */
        ew_lock(s);
        {
            const unsigned next = (s->rk_tail + 1u) % EW_REMOTE_Q;
            if (next != s->rk_head) {
                s->rkeys[s->rk_tail].role = (uint8_t)role;
                s->rkeys[s->rk_tail].code = (uint8_t)code;
                s->rk_tail = next;
            }
        }
        ew_unlock(s);
    }
}

/* App 自訂的軟鍵：keyroute 判定這顆鍵被 app 自訂了（EW_KACT_SOFTKEY），把 click／long 當 sys.softkeys 的 press 送給前景 app */
static void deliver_softkey(ew_system *s, int pkey, int code)
{
    unsigned i;
    const ew_cap *cap = NULL;
    uint8_t buf[48];
    ncbor_w w;

    for (i = 0; i < s->nlcaps; ++i) {
        if (strcmp(s->lcaps[i].kind, "sys.softkeys") == 0) {
            cap = &s->lcaps[i];
        }
    }
    if (cap == NULL || s->fg_kind != EW_FG_APP) {
        return;
    }
    ew_recent_input(s);
    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "key");
    ncbor_w_int(&w, ew_softkeys_number(s, pkey));
    ncbor_w_text(&w, "code");
    ncbor_w_text(&w, k_btn_name[code]);
    ew_apphost_deliver_data(s, cap, "press", buf, w.len);
    ew_fg_after_turn(s);
}

/* The key the shell gives to one app (ew_keys.assistant_app): with the overlay capability overlay.c decides (an overlay on a click, the app in front on a long press, the key's own events for that app);
 * a board that does not declare sys.overlay starts the app on a click and ignores the rest. Which app it is, is the shell's data. */
static void assistant_key(ew_system *s, int code)
{
#if EW_CAP_SYS_OVERLAY
    ew_overlay_side_key(s, code);
#else
    const char *app = s->p.shell->keys.assistant_app;

    if (code != EW_KEY_CLICK || app == NULL || app[0] == '\0') {
        return;
    }
    if (ew_app_find(s, app) != NULL) {
        ew_fg_launch(s, app, NULL);
    } else {
        ew_logf(s, "side key: app %s is not installed; nothing to open", app);   /* 沒裝：什麼都不做、不刷畫面 */
    }
#endif
}

static void apply(ew_system *s, const ew_kact *a)
{
    switch (a->act) {
    case EW_KACT_HOME:
        if (s->home_skip > 0) {             /* 這一次在一輪結束時就先處理過了 */
            --s->home_skip;
        } else {
            ++s->home_taken;
            if (ew_overlay_is_open(s)) {     /* HOME closes an overlay and leaves the foreground app where it is */
                ew_overlay_close(s, "home");
                break;
            }
            s->home_panel = 0;
            if (ew_app_home_again(s)) {      /* already home: its first page */
                ew_pass_ask(s);
            } else {                         /* back to home, at the place where it was left */
                ew_fg_go_home(s, NULL);
            }
        }
        break;
    case EW_KACT_NOTIFY:
        ew_overlay_close(s, "home");                            /* the notification panel is the home app's: an overlay goes first */
        s->home_panel = 1;                                      /* 左鍵長按：首頁的通知那一片（首頁開起來時只用一次） */
        ew_fg_go_home(s, NULL);
        break;
    case EW_KACT_ASSISTANT:
        assistant_key(s, a->code);
        break;
    case EW_KACT_APP:
        if (!ew_overlay_is_open(s)) {        /* an open overlay has the paused foreground app below it: it gets no key */
            deliver_key(s, a->role, a->code);
        }
        break;
    case EW_KACT_SOFTKEY:
        if (!ew_overlay_is_open(s)) {
            deliver_softkey(s, a->pkey, a->code);
        }
        break;
    default:
        break;
    }
}

/* What the finger saw when it came down: the newest picture that was finished on the panel then (node_shown_at). A tap belongs to the contact whose end came just before it (the panel and the USB line both post them together). */
#define EW_TAP_AFTER_UP_MS 100u
#define EW_TAP_AFTER_UP_PX 40
static void press_note(ew_system *s, const ew_ev *e)
{
    uint32_t seen;

    if (e->kind == EW_TOUCH_TAP && s->press.up &&
        (e->t - s->press.t_up > EW_TAP_AFTER_UP_MS || abs(e->x - s->press.x) > EW_TAP_AFTER_UP_PX || abs(e->y - s->press.y) > EW_TAP_AFTER_UP_PX)) {
        s->press.on = 0;
    }
    if (e->kind == EW_TOUCH_DOWN || !s->press.on) {
        s->press.t_down = e->t;
        s->press.seen = 0u;
        s->press.on = 1;
        s->press.up = 0;
    }
    if (node_shown_at(s->node, s->press.t_down, &seen) != 0) {
        s->press.known = 0;
    } else {
        s->press.known = 1;
        if (seen != 0u) {                    /* asked at every step: a picture that was drawn meanwhile and changed no pixel is what the finger saw, too. 0 = the list is past it: what was known stays */
            s->press.seen = seen;
        }
    }
    if (e->kind == EW_TOUCH_UP) {
        s->press.up = 1;
        s->press.t_up = e->t;
        s->press.x = e->x;
        s->press.y = e->y;
    } else if (e->kind == EW_TOUCH_TAP) {
        s->press.on = 0;
    }
}

int ew_press_stale(const ew_system *s, const ew_ev *e)
{
    if (e->kind != EW_TOUCH_TAP || !s->press.known || (int32_t)(s->press.seen - s->pic_first) >= 0) {
        return 0;
    }
    ew_logf((ew_system *)s, "tap at %d,%d left out: it was pressed on the screen before this one", e->x, e->y);
    return 1;
}

static void deliver_touch(ew_system *s, const ew_ev *e)
{
    if (s->fg_kind == EW_FG_APP && ew_press_stale(s, e)) {
        return;
    }
    ew_recent_input(s);
    if (s->fg_kind == EW_FG_APP) {
        unsigned i;
        const ew_cap *cap = NULL;
        uint8_t buf[48];
        ncbor_w w;
        for (i = 0; i < s->nlcaps; ++i) {
            if (strcmp(s->lcaps[i].kind, "input.touch") == 0) {
                cap = &s->lcaps[i];
            }
        }
        if (cap == NULL || e->kind < 1 || e->kind > 4) {
            return;
        }
        if (e->kind == EW_TOUCH_MOVE && !ew_apphost_subscribed_data(s, "input.touch", "event")) {
            return;                          /* nobody asked for the touch events of this app: a move is not worth a Lua turn (the system's own gestures were judged before this) */
        }
        ncbor_w_init(&w, buf, sizeof(buf));
        ncbor_w_map(&w, 3);
        ncbor_w_text(&w, "kind");
        ncbor_w_text(&w, k_touch_name[e->kind]);
        ncbor_w_text(&w, "x");
        ncbor_w_int(&w, e->x);
        ncbor_w_text(&w, "y");
        ncbor_w_int(&w, e->y);
        ew_apphost_deliver_touch(s, cap, "event", buf, w.len);
        ew_fg_after_turn(s);
    } else if (s->fg_kind == EW_FG_REMOTE) {
        ew_lock(s);
        {
            const unsigned next = (s->rt_tail + 1u) % EW_REMOTE_Q;
            if (next != s->rt_head) {
                s->rtouches[s->rt_tail].kind = e->kind;
                s->rtouches[s->rt_tail].x = e->x;
                s->rtouches[s->rt_tail].y = e->y;
                s->rt_tail = next;
            }
        }
        ew_unlock(s);
    }
}

/* 前景 app 訂閱了 input.touch 的 swipe：系統判斷滑動（ew_pivot.c），判成了就送 swipe 資料點，這一次接觸的其餘部分不再送給它。回 1＝這個觸控事件到此為止。 */
static int swipe_filter(ew_system *s, const ew_ev *e)
{
    unsigned i;
    int dir;
    const ew_cap *cap = NULL;

    if (s->fg_kind != EW_FG_APP || !ew_apphost_subscribed_data(s, "input.touch", "swipe")) {
        s->pivot_swallow = 0;
        return 0;
    }
    if (s->pivot_swallow && e->kind != 2) {          /* 已經判成滑動的那一次接觸：吃到放開為止 */
        if (e->kind == 1 || e->kind == 4) {
            s->pivot_swallow = 0;
        }
        return 1;
    }
    s->pivot_swallow = 0;
    dir = ew_pivot_feed(&s->pivot, e->kind, e->x, e->y);
    if (dir == EW_PIVOT_NONE) {
        return 0;
    }
    for (i = 0; i < s->nlcaps; ++i) {
        if (strcmp(s->lcaps[i].kind, "input.touch") == 0) {
            cap = &s->lcaps[i];
        }
    }
    if (cap == NULL) {
        return 0;
    }
    s->pivot_swallow = e->kind != 4;                 /* 放開時才判成的（一次大跳躍）：已經沒有後續 */
    {
        uint8_t buf[48];
        ncbor_w w;
        ncbor_w_init(&w, buf, sizeof(buf));
        ncbor_w_map(&w, 3);
        ncbor_w_text(&w, "dir");
        ncbor_w_text(&w, ew_pivot_name(dir));
        ncbor_w_text(&w, "x");
        ncbor_w_int(&w, e->x);
        ncbor_w_text(&w, "y");
        ncbor_w_int(&w, e->y);
        ew_apphost_deliver_data(s, cap, "swipe", buf, w.len);
        ew_fg_after_turn(s);
    }
    return 1;
}

static void handle_event(ew_system *s, const ew_ev *e)
{
    ew_kact acts[4];
    int n, i;

    switch (e->type) {
    case EW_EV_LOCK:
        ew_fg_standby(s, 1);
        break;
    case EW_EV_POWER_CLICK:
        if (s->standby) {
            ew_fg_standby(s, 0);             /* locked, or a lock still being drawn (the request event ahead of this one has run): the press leaves it */
        } else {
            ew_lock_request(s);              /* an explicit press always locks: keep_awake and OTA are the policy's rules for sleeping, not a veto on the user */
            ew_fg_standby(s, 1);
        }
        break;
    case EW_EV_POWER_WAKE:
        if (s->standby) {
            ew_fg_standby(s, 0);             /* the key that woke the CPU from sleep: unlock only, never lock (the device was locked when it slept) */
        }
        break;
    case EW_EV_LOCK_REDRAW:
        ew_fg_standby_refresh(s);
        break;
    case EW_EV_LOCK_CLOCK:
        if (s->standby) {
            ew_lock_clock_redraw(s);
        }
        break;
    case EW_EV_KEY:
        if (ew_overlay_is_open(s) && ew_overlay_key(s, e->pkey, e->code)) {      /* the key the shell names closes an open overlay (and the foreground app does not see it) */
            break;
        }
        ew_keyroute_set_soft(&s->kr, ew_softkeys_mask(s));
        n = ew_keyroute_key(&s->kr, e->pkey, e->code, acts, 4);
        for (i = 0; i < n; ++i) {
            apply(s, &acts[i]);
        }
        break;
    case EW_EV_TOUCH:
        press_note(s, e);
        if (s->standby) {                    /* 待機（鎖定畫面）：只有把待機頁下方的滑桿往右拖到底才解鎖，輕點、短拖、別處的拖都吃掉、什麼都不做（不重畫：墨水屏刷新很貴） */
            if (ew_swipe_feed(&s->p.shell->lock.slider, &s->swipe, e->kind, e->x, e->y)) {
                s->swallow = e->kind == 3;   /* 這一下接觸的其餘部分不送給 app，也不算使用者的新動作：滑動中解鎖就吃到 up（滑動沒有 tap）；在 up 才判斷出來的接觸已經結束 */
                ew_fg_standby(s, 0);         /* 回到原來那一頁（含遠端） */
            }
            break;
        }
        if (s->swallow) {                    /* 滑動解鎖那一下接觸的其餘部分：吃掉，直到放開 */
            if (e->kind == 1 || e->kind == 4) {
                s->swallow = 0;
            }
            break;
        }
        if (ew_overlay_is_open(s)) {         /* an open overlay gets every touch, the status bar too (it is the foreground app's, which is paused) */
            ew_overlay_touch(s, e);
            break;
        }
        if (ew_chrome_touch(s, e->kind, e->x, e->y)) {       /* 狀態列與標題列是系統的：鈴鐺、返回、齒輪由系統處理 */
            break;
        }
        if (swipe_filter(s, e)) {
            break;
        }
        deliver_touch(s, e);
        break;
    case EW_EV_DATA: {
        const ew_cap *cap = ew_apphost_find_cap(s, e->cap);
        if (cap != NULL && s->fg_kind == EW_FG_APP) {
            ew_apphost_deliver_data(s, cap, e->name, e->val, e->vlen);
            ew_fg_after_turn(s);
        }
        break;
    }
    case EW_EV_HUB:
        ew_remote_hub_changed(s, e->code);       /* 斷了：向 Hub 借的能力 lost、排著的呼叫回 offline；回來：重新綁定、found */
        break;
    case EW_EV_REMOTE:
        ew_remote_drain(s);                      /* 向 Hub 借的能力：做完的呼叫的回覆與到的數據點交給前景 app */
        break;
    case EW_EV_NET:
        ew_chrome_resample(s);                  /* 4G、借網路的狀態（和電量同一份快取） */
        if (s->fg_kind == EW_FG_APP && !s->standby) {
            const ew_cap *cap = ew_apphost_find_cap(s, "netstatus");
            uint8_t buf[96];
            ncbor_w w;
            ncbor_w_init(&w, buf, sizeof(buf));
            (void)ew_net_state_put(s, &w);
            if (cap != NULL && !w.overflow) {
                ew_apphost_deliver_data(s, cap, "changed", buf, w.len);
                ew_fg_after_turn(s);
            }
            ew_chrome_refresh(s, 0);          /* 狀態列的網路圖示 */
            if (ew_fg_home_in_front(s)) {
                ew_pass_ask(s);               /* 小工具也寫著連線 */
            }
        }
        break;
    case EW_EV_CHARGE:
        ew_chrome_resample(s);                  /* 外部供電的邊緣：先讀新值（待機中也讀，解鎖時的狀態列才是對的），前景在用才重畫狀態列；內容沒變就不刷 */
        if (s->fg_kind == EW_FG_APP && !s->standby) {
            ew_chrome_refresh(s, 0);
        }
        break;
    case EW_EV_SYNC:
        if (s->fg_kind == EW_FG_APP && !s->standby) {
            const ew_cap *cap = ew_apphost_find_cap(s, "netstatus");
            uint8_t buf[64];
            ncbor_w w;
            int64_t at;
            ew_lock(s);
            at = s->last_sync;
            ew_unlock(s);
            ncbor_w_init(&w, buf, sizeof(buf));
            ncbor_w_map(&w, 3);
            ncbor_w_text(&w, "at");
            ncbor_w_int(&w, at);
            ncbor_w_text(&w, "requests");
            ncbor_w_int(&w, (int)e->x);
            ncbor_w_text(&w, "failed");
            ncbor_w_int(&w, (int)e->y);
            if (cap != NULL && !w.overflow) {
                ew_apphost_deliver_data(s, cap, "synced", buf, w.len);
                ew_fg_after_turn(s);
            }
        }
        break;
    default:
        break;
    }
}

/* 互動延遲：一次輸入（輕點、放開、按鍵點擊或長按、滑動、解鎖）造成面板刷新，就寫一行 log：輸入的時間、畫完的時間、刷新開始與結束的時間（平台的毫秒），
 * 同一組時間點記進累計器（ew_latency.c；電源紀錄發 woke 時取走，Hub 的 `weave device health` 讀它）。log 只給接 USB 時看，不是遙測的來源。 */
static int is_interaction(const ew_ev *e, int was_locked)
{
    if (e->type == EW_EV_KEY) {
        return e->code == EW_KEY_CLICK || e->code == EW_KEY_LONG;
    }
    if (e->type == EW_EV_POWER_CLICK || e->type == EW_EV_POWER_WAKE) {
        return was_locked;               /* 電源鍵解鎖；進待機（電源鍵或閒置）不是使用者在等的互動 */
    }
    return e->type == EW_EV_TOUCH;       /* 輕點、放開、滑動（move 判成滑動）都是；沒有造成刷新的不會被數 */
}

/* 這次互動屬於契約 LatKind 的哪一種：解鎖（鎖著的時候進來、做完不鎖了，或電源鍵解鎖）、按鍵、輕點、滑動（move 與滑動後的放開）。 */
static int interaction_kind(const ew_ev *e, int was_locked, int now_locked)
{
    if (was_locked && !now_locked) {
        return WEAVE_LATKIND_UNLOCK;
    }
    if (e->type == EW_EV_KEY) {
        return WEAVE_LATKIND_KEY;
    }
    return e->kind == 1 ? WEAVE_LATKIND_TAP : WEAVE_LATKIND_SWIPE;
}

/* One interaction that ended in a picture: the log line and the histogram (ew_latency.c). t_in is when the input was queued, t_pop when the UI task took it off the queue. */
static void lat_record(ew_system *s, int kind, uint32_t t_in, uint32_t t_pop, const node_present_stat *after)
{
    static const char *const kind_names[] = WEAVE_LATKIND_NAMES;
    const int why_class = ew_latency_why_class(after->partial, after->why);

    ++s->lat.inputs;
    ++s->lat.painted;
    if (after->partial) {
        ++s->lat.partial;
    } else {
        ++s->lat.full;
        if (why_class == WEAVE_LATWHY_DEBT) {     /* a full refresh that is neither the page's own nor a ride on a big update: a flash in the middle of use */
            ++s->lat.full_in_use;
        }
    }
    ew_lock(s);
    ew_latency_add_interaction(&s->latency, kind, t_in, after->t_draw, after->t_start, after->t_end);
    ew_latency_add_why(&s->latency, kind, why_class);
    ew_unlock(s);
    /* render is 0 when the picture was there before the event was taken: HOME stopped a busy turn and home was opened at its end */
    ew_logf(s, "lat kind=%s in=%u drawn=%u epd_start=%u epd_end=%u total=%u mode=%s why=%s area=%u%% debt=%u pop=%u wait=%u render=%u queue=%u epd=%u", kind_names[kind], (unsigned)t_in,
            (unsigned)after->t_draw, (unsigned)after->t_start, (unsigned)after->t_end, (unsigned)(after->t_end - t_in), after->partial ? "partial" : (after->fast ? "full_fast" : "full"),
            node_refresh_why_name(after->why), after->area_pct, after->ghost, (unsigned)t_pop, (unsigned)(t_pop - t_in), (unsigned)((int32_t)(after->t_draw - t_pop) > 0 ? after->t_draw - t_pop : 0u), (unsigned)(after->t_start - after->t_draw),
            (unsigned)(after->t_end - after->t_start));
}

/* ---- The panel moves while the system goes on (node_present_nowait). A picture is handed over and the ui task takes the next input at once; what it draws meanwhile waits in the framebuffer, the newest one
 * wins, and it is sent when the panel stops (ew_panel_step). While a picture waits the loop looks every EW_PANEL_POLL_MS, and slow work (network, a widget's turn) waits too: it would hold the picture back.
 * The lock screen and everything drawn while locked still waits for the panel: the power loop puts the device to sleep right after it. */
#define EW_PANEL_POLL_MS 8

/* The panel stopped: the picture that was handed over last gets its latency record. */
static void panel_note(ew_system *s)
{
    node_present_stat now_st;

    if (node_panel_moving(s->node) || !s->lat_open.on) {      /* asked also when nobody waits for a latency record: a refresh that failed is noticed */
        return;
    }
    s->lat_open.on = 0;
    node_last_present(s->node, &now_st);
    s->lat_open.st.t_end = now_st.seq == s->lat_open.st.seq ? now_st.t_end : now_st.t_start;      /* another refresh began since: the one before had ended by then */
    lat_record(s, s->lat_open.kind, s->lat_open.t_in, s->lat_open.t_pop, &s->lat_open.st);
}

/* An input became a picture on its way to the panel. */
static void lat_hand(ew_system *s, int kind, uint32_t t_in, uint32_t t_pop, const node_present_stat *st)
{
    if (s->lat_open.on) {                /* the panel stopped and moves again: the earlier picture is over */
        s->lat_open.on = 0;
        s->lat_open.st.t_end = st->t_start;
        lat_record(s, s->lat_open.kind, s->lat_open.t_in, s->lat_open.t_pop, &s->lat_open.st);
    }
    s->lat_open.on = 1;
    s->lat_open.kind = kind;
    s->lat_open.t_in = t_in;
    s->lat_open.t_pop = t_pop;
    s->lat_open.st = *st;
    panel_note(s);                       /* a refresh that was waited for is over already */
}

/* The picture that waited goes out when the panel has stopped. */
void ew_panel_step(ew_system *s)
{
    if (node_present_due(s->node) && !node_panel_moving(s->node)) {
        panel_note(s);
        node_present_due_now(s->node);
    }
}

static void handle_event_measured(ew_system *s, const ew_ev *e)
{
    node_present_stat before, after;
    const int waited = s->lat_pend && node_present_due(s->node);      /* an earlier input's picture is still waiting for the panel: what goes out now is its picture too */
    const int was_locked = s->standby;
    const uint32_t t_pop = s->p.now_ms(s->p.ctx);     /* the UI task takes the event off the queue: e->t .. t_pop is the time it waited, t_pop .. after.t_draw the time to turn it into a picture */

    if (!is_interaction(e, was_locked)) {
        handle_event(s, e);
        return;
    }
    node_last_present(s->node, &before);
    handle_event(s, e);
    node_last_present(s->node, &after);
    if (after.seq == before.seq) {
        /* No picture came out of this input yet. An app may keep its redraw for the end of the step (weave.defer: a burst of inputs becomes one picture): the oldest such input then
         * owns the picture that follows (ew_system_step, lat_settle). An input that no picture follows (a tap on empty paper) is dropped there. */
        if (!s->lat_pend) {
            s->lat_pend = 1;
            s->lat_pend_t = e->t;
            s->lat_pend_pop = t_pop;
            s->lat_pend_kind = interaction_kind(e, was_locked, s->standby);
            s->lat_pend_seq = before.seq;
        } else if (e->type == EW_EV_TOUCH && e->kind == 1) {
            s->lat_pend_kind = WEAVE_LATKIND_TAP;        /* a tap is down, up and tap: the group is a tap, whichever event came first */
        }
        return;
    }
    s->lat_pend = 0;                     /* a picture came out of this input: it carries every input that came before it, too */
    if (waited) {
        lat_hand(s, s->lat_pend_kind, s->lat_pend_t, s->lat_pend_pop, &after);
    } else {
        lat_hand(s, interaction_kind(e, was_locked, s->standby), e->t, t_pop, &after);
    }
}

/* The end of a step: an input whose picture was drawn after the event loop (a deferred redraw) is counted now; otherwise it is forgotten. */
static void lat_settle(ew_system *s)
{
    node_present_stat after;

    if (!s->lat_pend) {
        return;
    }
    node_last_present(s->node, &after);
    if (after.seq == s->lat_pend_seq && node_present_due(s->node)) {
        return;                          /* its picture is drawn and waits for the panel: counted when it goes out */
    }
    s->lat_pend = 0;
    if (after.seq != s->lat_pend_seq) {
        lat_hand(s, s->lat_pend_kind, s->lat_pend_t, s->lat_pend_pop, &after);
    }
}

/* app 被移除：資料跟著 app 走（weave.store、App 設定、權限、小工具快照、發過的通知）。移除是 ui task 在做（install.c），回首頁之前就要清好：首頁畫的是沒有它的樣子。 */
void ew_app_data_drop(ew_system *s, const char *app_id)
{
    ew_store_drop(s, app_id);
    ew_settings_drop_app(s, app_id);
    ew_perm_drop(s, app_id);
    ew_widget_drop(s, app_id);
    ew_recent_drop(s, app_id);
    ew_notify_drop_app(s, app_id);
}

/* 它正在前景就先停掉（停的時候它的 weave.store 先存好，清資料才不會被它再寫回來）、清資料、再回首頁。 */
void ew_system_app_removed(ew_system *s, const char *app_id)
{
    ew_overlay_close(s, "apps");
    const int in_front = s->fg_def != NULL && strcmp(s->fg_def->id, app_id) == 0;

    if (in_front) {
        ew_fg_stop(s);
    }
    ew_app_data_drop(s, app_id);
    if (in_front) {
        ew_fg_go_home(s, NULL);
    }
}

void ew_system_launch(ew_system *s, const char *id)
{
    ew_fg_launch(s, id, NULL);
}

void ew_system_step(ew_system *s)
{
    uint32_t now = s->p.now_ms(s->p.ctx);
    const uint32_t woken = s->wake_req;      /* the wakes this step answers (one that comes in during the step is for the next) */
    ew_ev e;
    int guard;

    node_present_nowait(s->node, !s->standby);
    panel_note(s);
    ew_install_step(s);                     /* Hub 排好的安裝、移除、退回在這裡動手（只有 ui task 動 app 目錄）；做完自己重掃 */
    if (s->apps_dirty) {                    /* SD 卡插拔：重掃 app（只有這裡動目錄） */
        ew_appcat_rescan(s);
    }
    for (guard = 0; guard < 64 && pop_ev(s, &e); ++guard) {
        handle_event_measured(s, &e);
    }
    ew_rescue_step(s);
    ew_camera_step(s);                      /* a camera shot: ask the driver how it goes and tell the app when it ended (only a board with a camera) */
    ew_mic_step(s);                         /* a recording: take the samples that came and tell the app (only a board with a microphone) */
    ew_speaker_step(s);                     /* a playback: when it ended, tell the app and let its bytes go (only a board with a speaker) */
    if (s->rt != NULL && rt_timeout_ms(s->rt) == 0) {
        rt_tick(s->rt);
        ew_fg_after_turn(s);
    }
    ew_panel_step(s);                       /* everything that was queued is drawn: the newest picture goes to the panel, if it stands still */
    lat_settle(s);                          /* 這一輪的輸入若是留到最後才畫（weave.defer），這時才算互動延遲 */
    if (node_present_due(s->node)) {        /* a picture waits for the panel: the slow work below comes after it */
        ew_usb_step(s);
        s->wake_done = woken;
        return;
    }
    ew_net_run(s);                          /* 同步窗口：排著的網路請求在這裡送 */
    ew_wifi_run(s);                         /* net.wifi：排著的掃描或加入在這裡做（阻塞到平台回來） */
    ew_app_minute_tick(s);                  /* 整分鐘：minute 事件與狀態列 */
    ew_settings_note_boot(s, now);
    ew_store_flush(s, 0);                   /* weave.store 上次沒存成的：到了再試的時間就在這裡試（沒有事件也會試） */
    ew_update_step(s);                      /* 更新的進度記下來、結果還沒給人看就帶出來 */
    ew_res_step(s, now);                    /* 電源取樣（至多每 5 分鐘）與背景量測（有人要資料、而且沒鎖定時，一輪一項） */
    if (s->fg_kind == EW_FG_APP && ew_apphost_subscribed(s, "sense.battery") &&
        (s->sample_req || (uint32_t)(now - s->last_sample) >= EW_SAMPLE_MS)) {
        s->sample_req = 0;
        s->last_sample = now;
        (void)node_local_sample(s->node);    /* 經 on_publish 回到投遞佇列 */
        for (guard = 0; guard < 8 && pop_ev(s, &e); ++guard) {
            handle_event(s, &e);
        }
    }
    ew_res_power_note(s, s->p.now_ms(s->p.ctx));    /* 耗電：這一輪之前那一段的電荷記給當時的前景（讀電流；至多每秒一次，前景或鎖定狀態變了就馬上讀） */
    ew_mark_step(s);                        /* Debug Mode 開了、關了或多了 USB 控制：畫面上的標示現在就跟著變 */
    ew_usb_step(s);                         /* USB 線上的電腦要的事放最後：它看到的是前面的輸入都處理完的樣子 */
    ew_pass_step(s);                        /* 都做完了、首頁閒著：在它後面更新一個小工具，一有輸入就讓路 */
    s->wake_done = woken;
}

static int min_wait(int a, int b)
{
    if (a < 0) {
        return b;
    }
    if (b < 0) {
        return a;
    }
    return a < b ? a : b;
}

int ew_system_wait_ms(ew_system *s)
{
    uint32_t now = s->p.now_ms(s->p.ctx);
    int w = -1;

    ew_lock(s);
    if (!ew_inbox_empty(&s->inbox)) {
        w = 0;
    }
    ew_unlock(s);
    if (node_present_due(s->node)) {
        return w == 0 ? 0 : EW_PANEL_POLL_MS;
    }
    if (s->node->panel_open) {
        w = min_wait(w, EW_PANEL_POLL_MS);
    }
    if (s->rt != NULL) {
        w = min_wait(w, rt_timeout_ms(s->rt));
    }
    w = min_wait(w, ew_settings_boot_wait_ms(s, now));
    w = min_wait(w, ew_store_wait_ms(s, now));
    w = min_wait(w, ew_res_wait_ms(s));
    w = min_wait(w, ew_res_power_wait_ms(s));
    w = min_wait(w, ew_app_minute_wait_ms(s));
    if (s->nhttpq > 0 || s->wifiop.op != EW_WOP_NONE || s->inst.state == INST_QUEUED || s->apps_dirty) {
        w = 0;
    }
    w = min_wait(w, ew_rescue_wait_ms(s, now));
    w = min_wait(w, ew_mic_wait_ms(s));
    w = min_wait(w, ew_speaker_wait_ms(s));
    w = min_wait(w, ew_camera_wait_ms(s));
    w = min_wait(w, ew_usb_wait_ms(s));
    w = min_wait(w, ew_pass_wait_ms(s));
    if (s->fg_kind == EW_FG_APP && ew_apphost_subscribed(s, "sense.battery")) {
        const int32_t d = (int32_t)(s->last_sample + EW_SAMPLE_MS - now);
        w = min_wait(w, d < 0 ? 0 : (int)d);
    }
    return w;
}

/* ---- 觀察 */

void ew_system_blob_stats(ew_system *s, unsigned *count, uint32_t *bytes)
{
    ew_lock(s);
    ew_blob_stats(s, count, bytes);
    ew_unlock(s);
}

void ew_system_info_get(const ew_system *s, ew_system_info *out)
{
    memset(out, 0, sizeof(*out));
    out->fg_kind = s->fg_kind;
    out->fg_id = s->fg_kind == EW_FG_REMOTE ? "~remote" : (s->fg_def != NULL ? s->fg_def->id : "");
    out->overlay_id = "";
#if EW_CAP_SYS_OVERLAY
    if (s->ovl.open) {                       /* the foreground app is the parked one; the running app is the overlay */
        out->overlay_id = s->fg_def != NULL ? s->fg_def->id : "";
        out->fg_kind = s->ovl.parked->fg_kind;
        out->fg_id = s->ovl.parked->fg_def != NULL ? s->ovl.parked->fg_def->id : "";
    }
#endif
    snprintf(out->notice, sizeof(out->notice), "%s", s->notice);
    out->launches = s->launches;
    out->failures = s->failures;
    out->rt_limit_hits = s->limit_hits;
    out->stash = s->stash_len > 0;
    out->full_refreshes = s->full_refreshes;
    out->rescues = s->rescues;
    out->hub = s->hub;
    out->standby = s->standby;
    out->widget_passes = s->passes;
    out->last_sync = s->last_sync;
    out->lock_clock_paused = s->lock_clock_paused;
    out->lat_inputs = s->lat.painted;
    out->lat_partial = s->lat.partial;
    out->lat_full = s->lat.full;
    out->lat_full_in_use = s->lat.full_in_use;
    {
        unsigned i, u = 0;
        for (i = 0; i < s->nnotices; ++i) {
            u += s->notices[i].unread ? 1u : 0u;
        }
        out->notify_unread = u;
    }
    if (s->rt != NULL) {
        rt_stats st;
        rt_stats_get(s->rt, &st);
        out->rt_limit_hits += st.limit_hits;
    }
}

void ew_system_rt_stats(const ew_system *s, rt_stats *out)
{
    memset(out, 0, sizeof(*out));
    if (s->rt != NULL) {
        rt_stats_get(s->rt, out);
    }
}
