/* 小工具快照更新（widget pass）：宣告了 [widget] pass 的 app 安靜地跑一下，只發布快照、不畫整頁（app 從 weave.settings.pass 看得出來）。一輪＝每個這樣的 app 跑一次。
 *
 * 規則只有一條：更新不擋使用者。一個 app 要 0.5 到 1 秒，一輪好幾秒；這段時間 ui task 在跑它，輸入只能排著。所以：
 *   - 一輪只在開著的首頁後面跑（ew_pass_step：一步最多跑一個 app，跑的時候首頁那一塊收在一旁，session.c），跑完有快照變了才告訴首頁。不管首頁是怎麼來的（從別的 app 回來、開機、解鎖、整分鐘、連線翻轉）都一樣：
 *     首頁先開，畫的是上一次的快照（存在 kv 裡，重開機也在），新的幾秒後換上去。沒有「先更新再開首頁」這條路：那是使用者按了鍵在等。
 *   - 使用者一按鍵、一碰螢幕、一鎖定，正在跑的那個馬上停下來讓路（ew_pass_give_way，由投遞輸入的 task 呼叫），輸入先處理；手停下來 EW_PASS_QUIET_MS 之後，從被打斷的那一個接著跑，不跳過。
 *   - 做到一半就離開首頁，很久以後才回來：先前做完的那幾個也舊了，每一個再做一次（ew_pass_ask），仍從被打斷的那一個開始。 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

#define EW_PASS_MIN_MS 20000u            /* 兩輪之間至少隔這麼久（左鍵連按不會每次都重跑） */
#define EW_PASS_QUIET_MS 1000u           /* 最後一次輸入之後隔這麼久才在首頁後面跑：一邊滑一邊起跑、每次都被打斷，是白做工 */

static int pass_due(const ew_system *s)
{
    unsigned i;
    int any = 0;

    for (i = 0; i < ew_app_count(s); ++i) {
        any = any || ew_app_at(s, i)->widget_pass;
    }
    if (!any) {
        return 0;
    }
    /* Wi-Fi／Hub 連線翻轉過：「本機」小格的連線字樣過期了，不管距離上一輪多久都要重跑（只有翻轉才會，不是每次都跑） */
    return !s->pass_ever || s->status_gen != s->pass_gen || (uint32_t)(s->p.now_ms(s->p.ctx) - s->last_pass_ms) >= EW_PASS_MIN_MS;
}

/* 開著的這一輪，已經做完的那幾個又過期了嗎：連線翻轉過，或這一輪是很久以前開始的 */
static int round_stale(const ew_system *s)
{
    return s->status_gen != s->pass_gen || (uint32_t)(s->p.now_ms(s->p.ctx) - s->pass_since) >= EW_PASS_MIN_MS;
}

/* 該更新了就開一輪（還沒跑）；已經開著、做完的又過期了，就每一個都再輪一次 */
void ew_pass_ask(ew_system *s)
{
    if (s->pass_open ? round_stale(s) : pass_due(s)) {
        s->pass_open = 1;
        s->pass_left = ew_app_count(s);
        s->pass_gen = s->status_gen;
        s->pass_since = s->p.now_ms(s->p.ctx);
    }
}

/* app 目錄換了（appcat.c）：編號不再是原來那些 app，開著的那一輪從頭來 */
void ew_pass_apps_changed(ew_system *s)
{
    s->pass_i = 0;
    s->pass_left = ew_app_count(s);
}

/* 這是使用者在等的動作嗎？放開鍵本身不做事（點擊、長按才做）；滑動解鎖那一下接觸剩下的部分系統會吃掉（ew_system.c 的 swallow），也不是。 */
static int from_user(const ew_system *s, const ew_ev *e)
{
    switch (e->type) {
    case EW_EV_KEY:
        return e->code != EW_KEY_UP;
    case EW_EV_TOUCH:
        return !s->swallow || e->kind == 2;
    case EW_EV_LOCK:
    case EW_EV_POWER_CLICK:
    case EW_EV_POWER_WAKE:
        return 1;
    default:
        return 0;
    }
}

/* 進來一個事件：是使用者的輸入，正在跑的快照更新就停下來。投遞事件的 task 呼叫，鎖（ew_lock）已經拿著。 */
void ew_pass_give_way(ew_system *s, const ew_ev *e)
{
    if (!from_user(s, e)) {
        return;
    }
    s->input_ms = s->p.now_ms(s->p.ctx);
    if (s->pass_run) {
        s->pass_yield = 1;
        if (s->rt != NULL) {
            rt_request_abort(s->rt);
        }
    }
}

/* 佇列裡有使用者的輸入在等嗎（鎖已經拿著） */
static int user_waits(const ew_system *s)
{
    unsigned i;

    for (i = s->inbox.head; i != s->inbox.tail; i = (i + 1u) % EW_INBOX) {
        if (from_user(s, &s->inbox.q[i])) {
            return 1;
        }
    }
    return 0;
}

/* 跑一個 app。0＝做完了（出錯也算：只記 log，不打擾畫面）、-1＝讓路了，還沒做完 */
static int run_one(ew_system *s, const ew_app_def *def)
{
    ew_sess *parked = (ew_sess *)ew_alloc(s, sizeof(ew_sess));
    const uint8_t keep_on = s->keep_on;              /* 首頁自己的「保持清醒」：停掉這個 app 會清掉它 */
    uint32_t gen;
    int yielded;

    if (parked == NULL) {
        ew_logf(s, "widget pass: not enough memory for %s", def->id);
        return 0;
    }
    gen = ew_sess_park(s, parked);
    ew_lock(s);
    s->pass_yield = user_waits(s);
    s->pass_run = 1;
    ew_unlock(s);
    if (!s->pass_yield) {
        ew_fg_start_pass(s, def);
    }
    ew_fg_stop(s);
    ew_lock(s);
    s->pass_run = 0;
    yielded = s->pass_yield;
    s->pass_yield = 0;
    s->keep_on = keep_on;
    ew_unlock(s);
    ew_sess_unpark(s, parked, gen);
    ew_free(s, parked);
    if (yielded) {
        ew_logf(s, "widget pass: %s gave way to the user", def->id);
    }
    return yielded ? -1 : 0;
}

/* 接著跑這一輪的下一個 app（沒有要跑的就跳過）。1＝這一輪做完了 */
static int run_next(ew_system *s)
{
    int ran = 0;

    while (s->pass_left > 0u) {
        const ew_app_def *d = ew_app_at(s, s->pass_i);

        if (d->widget_pass) {
            if (ran || run_one(s, d) != 0) {
                return 0;
            }
            ran = 1;
        }
        s->pass_i = (s->pass_i + 1u) % ew_app_count(s);
        --s->pass_left;
    }
    s->pass_open = 0;
    s->last_pass_ms = s->p.now_ms(s->p.ctx);
    s->pass_ever = 1;
    ++s->passes;
    return 1;
}

/* 首頁接下來要讀快照（它要開了）：到現在為止的都算看過 */
void ew_pass_home_reads(ew_system *s)
{
    s->pass_seen = s->widget_gen;
}

/* 首頁自己正在錄音、播放或拍照：更新先等它做完。跑一個 app 的 0.5 到 1 秒裡沒有人去拿錄到的聲音，驅動的緩衝區滿了就丟掉；三者都有自己的時間上限，結束的那一步會叫醒 ui task。 */
static int home_uses_media(const ew_system *s)
{
    (void)s;                                     /* a board without any of the three: the hooks are empty macros */
    return ew_mic_wait_ms(s) >= 0 || ew_speaker_wait_ms(s) >= 0 || ew_camera_wait_ms(s) >= 0;
}

/* 還要等多久才能在首頁後面接著跑：0＝現在、-1＝沒有要跑的 */
int ew_pass_wait_ms(ew_system *s)
{
    uint32_t since;
    int blocked;

    if (!s->pass_open || !ew_fg_home_in_front(s) || s->rt == NULL || home_uses_media(s)) {
        return -1;
    }
    ew_lock(s);
    blocked = s->standby || s->lock_req;
    since = s->p.now_ms(s->p.ctx) - s->input_ms;
    ew_unlock(s);
    if (blocked) {
        return -1;
    }
    return since >= EW_PASS_QUIET_MS ? 0 : (int)(EW_PASS_QUIET_MS - since);
}

/* ew_system_step 的最後一件事：輸入都處理完了、首頁閒著，才跑一個 */
void ew_pass_step(ew_system *s)
{
    if (ew_pass_wait_ms(s) != 0 || ew_system_queued(s) || !run_next(s)) {
        return;
    }
    if (s->widget_gen != s->pass_seen) {
        ew_pass_home_reads(s);
        ew_app_widgets_changed(s);
    }
}
