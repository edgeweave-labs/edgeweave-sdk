/* The rescue combo: the rescue key of the shell (ew_keys.rescue_pkey) pressed within rescue_window_ms of boot and held for rescue_hold_ms switches to the factory (rescue) image. A shell without a rescue key has no combo.
 *
 * It is the last way out, so nothing may stand in front of it, the lock included: a boot after a deep sleep or a crash is locked, and that is when it is needed most. The judgement is therefore made
 * in exactly one place, here, at the door of the system layer: ew_system_post_key calls ew_rescue_key first, before the lock rule drops the key and before any queue or key route sees it.
 * It is not part of the lock rule and the lock rule has no exception for it. The key is still dropped (or routed) afterwards as any volume key.
 * The input task notes the press, and at the end of it whether it was long enough (rescue_held); the ui task (ew_rescue_step), which the notes wake, acts on that and judges a key that is still down.
 * So a hold counts however busy the ui task was while it lasted. */
#include <stdio.h>

#include "ew_sys_priv.h"

/* The first seconds after the boot are over, with no hold going on: then they are over for this boot. Said once and kept (rescue_done), because now_ms comes round after 49.7 days and shows a time
 * inside them again. */
static int window_over(ew_system *s, uint32_t now)
{
    if (s->vold_t == 0u && (uint32_t)(now - s->boot_ms) > s->p.shell->keys.rescue_window_ms) {
        s->rescue_done = 1;
        return 1;
    }
    return 0;
}

void ew_rescue_key(ew_system *s, int pkey, int code, uint32_t t)
{
    const ew_keys *keys = &s->p.shell->keys;

    if (keys->rescue_pkey < 0 || pkey != keys->rescue_pkey || s->rescue_done) {
        return;
    }
    if (s->rescue_held || window_over(s, t)) {       /* a hold that was long enough stands, whatever the key does until the ui task comes to it */
        return;
    }
    if (code == EW_KEY_DOWN && (uint32_t)(t - s->boot_ms) <= keys->rescue_window_ms) {
        s->vold_t = t != 0 ? t : 1u;
        if (s->p.wake != NULL) {
            s->p.wake(s->p.ctx);                     /* the ui task may be asleep with no timeout (locked): it must look at the hold */
        }
    } else if (code == EW_KEY_UP) {
        if (s->vold_t != 0u && (uint32_t)(t - s->vold_t) >= keys->rescue_hold_ms) {
            s->rescue_held = 1;                      /* before vold_t goes: the ui task never sees neither of them */
            if (s->p.wake != NULL) {
                s->p.wake(s->p.ctx);
            }
        }
        s->vold_t = 0;
    }
}

static void trigger(ew_system *s)
{
    s->rescue_done = 1;
    s->rescue_held = 0;
    s->vold_t = 0;
    ++s->rescues;
    ew_logf(s, "rescue combo: the rescue key is held, switching to the factory image");
    ew_fg_stop(s);
    (void)ew_show_text(s, "進入救援模式…", "正在切換到救援映像，完成後會自動重新開機。");
    if (node_request_rescue(s->node) != 0) {   /* on success the device restarts and does not come back */
        char line[96];

        snprintf(line, sizeof(line), "這台裝置切不到救援映像。按%s回到首頁。", s->p.shell->keys.home_name != NULL ? s->p.shell->keys.home_name : "");
        (void)ew_show_text(s, "沒有救援映像", line);
    }
}

/* The clock is read here and after the time of the press. The step this is a part of has a time of its own, from when it began, and that one is wrong in both directions: a key that went down since then
 * lies in its future (as an unsigned difference that was a hold of 49 days, and a tap right after the boot switched the device), and a hold that went on since then looks too short. The difference is
 * still a signed one, for a press at 0, which is written down as 1. */
void ew_rescue_step(ew_system *s)
{
    const uint32_t t = s->vold_t;
    const int held = s->rescue_held;                 /* after vold_t: the end of a long enough hold writes this one first */
    const uint32_t now = s->p.now_ms(s->p.ctx);

    if (s->rescue_done || s->p.shell->keys.rescue_pkey < 0) {
        return;
    }
    if (held || (t != 0u && (int32_t)(now - t) >= (int32_t)s->p.shell->keys.rescue_hold_ms)) {
        trigger(s);
    } else if (t == 0u) {
        (void)window_over(s, now);
    }
}

int ew_rescue_wait_ms(const ew_system *s, uint32_t now)
{
    const uint32_t t = s->vold_t;
    int32_t d;

    if (s->rescue_done) {
        return -1;
    }
    if (s->rescue_held) {
        return 0;
    }
    if (t == 0u) {
        return -1;
    }
    d = (int32_t)(t + s->p.shell->keys.rescue_hold_ms - now);
    return d < 0 ? 0 : (int)d;
}
