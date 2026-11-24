/* The rescue combo: volume down pressed within EW_RESCUE_WINDOW_MS of boot and held for EW_RESCUE_HOLD_MS switches to the factory (rescue) image.
 *
 * It is the last way out, so nothing may stand in front of it, the lock included: a boot after a deep sleep or a crash is locked, and that is when it is needed most. The judgement is therefore made
 * in exactly one place, here, at the door of the system layer: ew_system_post_key calls ew_rescue_key first, before the lock rule drops the key and before any queue or key route sees it.
 * It is not part of the lock rule and the lock rule has no exception for it. The key is still dropped (or routed) afterwards as any volume key.
 * The press is noted from the input task; the hold is judged in the ui task (ew_rescue_step), which the note wakes. */
#include "ew_sys_priv.h"

void ew_rescue_key(ew_system *s, int pkey, int code, uint32_t t)
{
    if (pkey != EW_PKEY_VOL_DOWN || s->rescue_done) {
        return;
    }
    if (code == EW_KEY_DOWN && (uint32_t)(t - s->boot_ms) <= EW_RESCUE_WINDOW_MS) {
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
    ew_logf(s, "rescue combo: volume-down held, switching to the factory image");
    ew_fg_stop(s);
    (void)ew_show_text(s, "進入救援模式…", "正在切換到救援映像，完成後會自動重新開機。");
    if (node_request_rescue(s->node) != 0) {   /* on success the device restarts and does not come back */
        (void)ew_show_text(s, "沒有救援映像", "這台裝置切不到救援映像。按左鍵回到首頁。");
    }
}

void ew_rescue_step(ew_system *s, uint32_t now)
{
    const uint32_t t = s->vold_t;

    if (t != 0 && !s->rescue_done && (uint32_t)(now - t) >= EW_RESCUE_HOLD_MS) {
        trigger(s);
    }
}

int ew_rescue_wait_ms(const ew_system *s, uint32_t now)
{
    const uint32_t t = s->vold_t;
    int32_t d;

    if (t == 0 || s->rescue_done) {
        return -1;
    }
    d = (int32_t)(t + EW_RESCUE_HOLD_MS - now);
    return d < 0 ? 0 : (int)d;
}
