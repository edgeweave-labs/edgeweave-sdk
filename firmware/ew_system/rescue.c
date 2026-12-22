/* The rescue combo: the rescue key of the shell (ew_keys.rescue_pkey) pressed within rescue_window_ms of boot and held for rescue_hold_ms switches to the factory (rescue) image. A shell without a rescue key has no combo.
 *
 * It is the last way out, so nothing may stand in front of it, the lock included: a boot after a deep sleep or a crash is locked, and that is when it is needed most. The judgement is therefore made
 * in exactly one place, here, at the door of the system layer: ew_system_post_key calls ew_rescue_key first, before the lock rule drops the key and before any queue or key route sees it.
 * It is not part of the lock rule and the lock rule has no exception for it. The key is still dropped (or routed) afterwards as any volume key.
 * The press is noted from the input task; the hold is judged in the ui task (ew_rescue_step), which the note wakes. */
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
    if (window_over(s, t)) {
        return;
    }
    if (code == EW_KEY_DOWN && (uint32_t)(t - s->boot_ms) <= keys->rescue_window_ms) {
        s->vold_t = t != 0 ? t : 1u;
        if (s->p.wake != NULL) {
            s->p.wake(s->p.ctx);                     /* the ui task may be asleep with no timeout (locked): it must look at the hold */
        }
    } else if (code == EW_KEY_UP) {
        s->vold_t = 0;
    }
}

static void trigger(ew_system *s)
{
    s->rescue_done = 1;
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

/* `now` is the time the caller has, and the caller is a step of the ui task that took it when it began: the key may have gone down after that (the input task writes when), so the difference is
 * a signed one. Taken as unsigned, a key that went down during a busy step had been held for 49 days at the end of that step, and a tap right after the boot switched the device to its factory image. */
void ew_rescue_step(ew_system *s, uint32_t now)
{
    const uint32_t t = s->vold_t;

    if (s->rescue_done || s->p.shell->keys.rescue_pkey < 0) {
        return;
    }
    if (t != 0 && (int32_t)(now - t) >= 0 && (uint32_t)(now - t) >= s->p.shell->keys.rescue_hold_ms) {
        trigger(s);
    } else if (t == 0) {
        (void)window_over(s, now);
    }
}

int ew_rescue_wait_ms(const ew_system *s, uint32_t now)
{
    const uint32_t t = s->vold_t;
    int32_t d;

    if (t == 0 || s->rescue_done) {
        return -1;
    }
    d = (int32_t)(t + s->p.shell->keys.rescue_hold_ms - now);
    return d < 0 ? 0 : (int)d;
}
