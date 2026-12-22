#include "power_policy.h"

static uint32_t standby_ms(const ew_power_profile *p, uint32_t minutes)
{
    if (minutes == 0u) {
        minutes = p->standby_min_default;
    }
    if (minutes > p->standby_min_max) {
        minutes = p->standby_min_max;
    }
    return minutes * 60000u;
}

/* No sleep is shorter than the margin of the minute timer: a timer of a millisecond or two ends before the chip is asleep. */
static uint32_t at_least(const ew_power_profile *p, uint32_t timer_ms)
{
    return timer_ms < p->tick_margin_ms ? p->tick_margin_ms : timer_ms;
}

uint32_t ew_power_elapsed_ms(uint32_t now, uint32_t then)
{
    const uint32_t d = now - then;
    return d < 0xFFF00000u ? d : 0u;                     /* the last 2^20 ms of the circle (17 minutes) are "then is newer" */
}

uint32_t ew_power_ms_to_minute(const ew_power_profile *p, int64_t epoch_ms)
{
    int64_t r = epoch_ms % 60000;

    if (r < 0) {
        r += 60000;
    }
    return (uint32_t)(r == 0 ? 0 : 60000 - r) + p->tick_margin_ms;
}

uint32_t ew_power_sync_period_ms(const ew_power_profile *p, int mode)
{
    if (mode < 0 || mode >= EW_SYNC_MODES) {
        mode = EW_SYNC_DEFAULT;                          /* an unknown mode is the default, not "never" and not "always" */
    }
    return p->sync_period_ms[mode];
}

int ew_power_sync_due(const ew_power_profile *p, int mode, uint32_t since_sync_ms)
{
    const uint32_t period = ew_power_sync_period_ms(p, mode);

    return period != 0u && (uint64_t)since_sync_ms + p->sync_slack_ms >= period;
}

uint32_t ew_power_ms_to_sync(const ew_power_profile *p, int mode, uint32_t since_sync_ms)
{
    const uint32_t period = ew_power_sync_period_ms(p, mode);

    if (period == 0u) {
        return 0u;                                       /* LIVE: no windows to sleep until */
    }
    return at_least(p, since_sync_ms < period ? period - since_sync_ms : 0u);   /* already due: the shortest sleep, and the wake opens the window */
}

int ew_power_deep_due(const ew_power_profile *p, int battery_pct, int on_usb, uint32_t standby_ms)
{
    if (on_usb) {
        return 0;
    }
    return (battery_pct >= 0 && battery_pct < (int)p->deep_batt_pct) || standby_ms >= p->deep_idle_ms;
}

int ew_power_ota_allowed(const ew_power_profile *p, int battery_pct, int on_usb)
{
    return on_usb || battery_pct > (int)p->ota_min_batt_pct;     /* unknown (-1) is not above anything */
}

int ew_power_persist_due(const ew_power_profile *p, int pending, int when, uint32_t idle_ms, int locked)
{
    if (!pending) {
        return 0;
    }
    switch (when) {
    case EW_PERSIST_RAM_LOST:
        return 1;
    case EW_PERSIST_LIGHT_SLEEP:
        return !locked;
    case EW_PERSIST_IDLE:
        return !locked && idle_ms >= p->persist_idle_ms;
    default:
        return 0;
    }
}

ew_power_decision ew_power_next(const ew_power_input *in)
{
    const ew_power_profile *p = in->profile;
    ew_power_decision d = {EW_POWER_STAY, 0u};
    uint32_t period, timer;
    int due, deep;

    if (in->ota_active || in->keep_awake || in->debug_active) {
        return d;                                        /* rule 1（debug_active＝Debug Mode：不另開睡眠路徑，是電源政策的一個輸入） */
    }
    if (!in->in_standby) {
        if (in->idle_ms >= standby_ms(p, in->standby_min)) {
            d.action = EW_POWER_ENTER_STANDBY;           /* rule 2: the idle timeout only; a press of the power key is an input of the system layer (ew_system_power_click), not a policy input */
        }
        return d;
    }
    if (!in->lock_ready) {
        return d;                                        /* rule 3a: the lock screen is not drawn yet; asleep, it would stay half drawn */
    }
    due = ew_power_deep_due(p, in->battery_pct, in->on_usb, in->standby_ms);
    deep = due && !in->trial;                            /* a deep sleep ends with a restart, and a restart sends an image on trial back */
    if (in->clock_paused && !due) {
        d.action = EW_POWER_RESUME_CLOCK;                /* the reason for the pause is gone (a charger came): the clock ticks again */
        return d;
    }
    if (in->on_usb) {
        return d;                                        /* rules 3 and 4: on USB neither light sleep nor deep sleep */
    }
    if (in->screen_busy) {
        return d;                                        /* the minute, the redraw after a sync window or input is still being handled: the panel is driven from there */
    }
    if (in->since_wake_ms != EW_POWER_NEVER_SLEPT && (in->wake != EW_WAKE_TIMER || in->idle_ms < in->since_wake_ms)) {
        /* woken by the user (a touch, a boot from deep sleep, or an input after the timer wake): the lock screen waits for the slider. Sleep when the last input is the profile's touch_idle_ms old
         * (a tap, a short drag, a touch that lets go is not an unlock); a boot from deep sleep is also kept awake for the profile's boot_lock_ms (the lock screen must be seen before it can be used).
         * This comes before the deep sleep: a person who just touched the screen is never put into deep sleep under the finger. */
        const uint32_t need = in->wake == EW_WAKE_BOOT ? p->boot_lock_ms : p->touch_idle_ms;
        if (in->idle_ms < p->touch_idle_ms || in->since_wake_ms < need) {
            return d;                                    /* the user is still there: the Hub marker does not count */
        }
    }
    if (!deep && in->since_wake_ms != EW_POWER_NEVER_SLEPT && in->sync_window) {      /* also after a touch: the user who came and went does not end the window */
        if (in->since_wake_ms < p->sync_cap_ms && !in->hub_settled) {
            return d;                                    /* sync window: wait for the Hub to say nothing more is queued (at most the cap) */
        }
        if (!in->lock_redrawn) {
            d.action = EW_POWER_END_SYNC;                /* the window is over: draw what it brought, then sleep */
            return d;
        }
    }
    if (due && !in->clock_paused) {
        d.action = EW_POWER_PAUSE_CLOCK;                 /* the screen says the clock is paused first (the next look finds the system busy, then the sleep) */
        return d;
    }
    if (deep) {
        d.action = EW_POWER_DEEP_SLEEP;
        return d;
    }
    if (ew_power_sync_period_ms(p, in->sync_mode) == 0u) {
        d.action = EW_POWER_MODEM_SLEEP;                 /* LIVE: the link stays, the CPU sleeps by itself, the ui task's own timer draws the minute */
        return d;
    }
    /* else: a minute wake with no sync window: the system layer has drawn the minute (screen_busy was 0), sleep again */
    d.action = EW_POWER_LIGHT_SLEEP;
    period = ew_power_sync_period_ms(p, in->sync_mode);
    /* 省電鎖定畫面：沒有時鐘要每分鐘畫，睡眠計時直接到下一個同步窗口（醒來時 ew_power_sync_due 成立、開窗口）；時鐘模式照舊睡到下一個整分鐘。 */
    timer = in->lock_static || in->clock_paused ? ew_power_ms_to_sync(p, in->sync_mode, in->since_sync_ms)
                            : (in->ms_to_minute != EW_POWER_NO_CLOCK ? in->ms_to_minute : period);
    if (!in->trial) {                                    /* the last sleep ends exactly at the long idle deep sleep time */
        const uint32_t left = in->standby_ms >= p->deep_idle_ms ? 0u : p->deep_idle_ms - in->standby_ms;
        if (left < timer) {
            timer = left;
        }
    }
    d.timer_ms = at_least(p, timer);
    return d;
}

ew_power_decision ew_power_next_nap(const ew_power_input *in, uint32_t left_ms)
{
    ew_power_input nap = *in;
    ew_power_decision d;

    if (left_ms <= in->profile->tick_margin_ms) {
        return ew_power_next(in);                        /* over, or what is left is too short for a sleep */
    }
    nap.debug_active = 0;
    nap.on_usb = 0;
    nap.battery_pct = -1;                                /* no deep sleep for a low battery, */
    nap.standby_ms = 0u;                                 /* nor for the hours it was locked before */
    d = ew_power_next(&nap);
    if (d.action == EW_POWER_LIGHT_SLEEP && d.timer_ms > left_ms) {
        d.timer_ms = left_ms;
    }
    return d;
}

int ew_power_low_battery(const ew_power_profile *p, uint32_t vbat_mv, int current_known, int current_ma)
{
    if (vbat_mv < p->batt_valid_min_mv || vbat_mv >= p->batt_shutdown_mv) {
        return 0;
    }
    if (current_known && current_ma > p->batt_charging_ma) {
        return 0;                                        /* 在充電 */
    }
    return 1;
}

int ew_power_tier(int in_standby, int wake_user, int ota_active, int sync_window)
{
    if (ota_active) {
        return EW_TIER_T3;
    }
    if (!in_standby || wake_user) {
        return EW_TIER_T2;
    }
    return sync_window ? EW_TIER_T1 : EW_TIER_T0;
}

int ew_power_cpu_mhz(const ew_power_profile *p, int tier, int idle_mhz)
{
    if (tier == EW_TIER_T0) {
        return (idle_mhz == 80 || idle_mhz == 160 || idle_mhz == 240) ? idle_mhz : p->cpu_mhz_idle_default;
    }
    return p->cpu_mhz_full;
}

int ew_boot_locked(int boot, int saved_lock)
{
    if (boot == EW_BOOT_POWER_ON) {
        return 0;                                        /* 關機後第一次開機：使用者在場 */
    }
    if (boot == EW_BOOT_SOFTWARE && saved_lock == 0) {
        return 0;                                        /* 更新重開機：之前就沒鎖 */
    }
    return 1;                                            /* 其餘一律鎖：深睡醒來、當機、不明、鎖著時重開機、鎖定狀態不可信 */
}
