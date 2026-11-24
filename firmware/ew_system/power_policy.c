#include "power_policy.h"

static uint32_t standby_ms(uint32_t minutes)
{
    if (minutes == 0u) {
        minutes = EW_POWER_STANDBY_MIN_DEFAULT;
    }
    if (minutes > EW_POWER_STANDBY_MIN_MAX) {
        minutes = EW_POWER_STANDBY_MIN_MAX;
    }
    return minutes * 60000u;
}

uint32_t ew_power_elapsed_ms(uint32_t now, uint32_t then)
{
    const uint32_t d = now - then;
    return (int32_t)d > 0 ? d : 0u;
}

uint32_t ew_power_ms_to_minute(int64_t epoch_ms)
{
    int64_t r = epoch_ms % 60000;

    if (r < 0) {
        r += 60000;
    }
    return (uint32_t)(r == 0 ? 0 : 60000 - r) + EW_POWER_TICK_MARGIN_MS;
}

uint32_t ew_power_sync_period_ms(int mode)
{
    switch (mode) {
    case EW_SYNC_LIVE:
        return 0u;
    case EW_SYNC_HOURLY:
        return EW_POWER_SYNC_HOURLY_MS;
    case EW_SYNC_15MIN:
    default:
        return EW_POWER_SYNC_15MIN_MS;                   /* an unknown mode is the default, not "never" and not "always" */
    }
}

int ew_power_sync_due(int mode, uint32_t since_sync_ms)
{
    const uint32_t period = ew_power_sync_period_ms(mode);

    return period != 0u && (uint64_t)since_sync_ms + EW_POWER_SYNC_SLACK_MS >= period;
}

int ew_power_deep_due(int battery_pct, int on_usb, uint32_t standby_ms)
{
    if (on_usb) {
        return 0;
    }
    return (battery_pct >= 0 && battery_pct < (int)EW_POWER_DEEP_BATT_PCT) || standby_ms >= EW_POWER_DEEP_IDLE_MS;
}

int ew_power_ota_allowed(int battery_pct, int on_usb)
{
    return on_usb || battery_pct > (int)EW_OTA_MIN_BATT_PCT;     /* unknown (-1) is not above anything */
}

ew_power_decision ew_power_next(const ew_power_input *in)
{
    ew_power_decision d = {EW_POWER_STAY, 0u};
    uint32_t period, timer;
    int deep;

    if (in->ota_active || in->keep_awake) {
        return d;                                        /* rule 1 */
    }
    if (!in->in_standby) {
        if (in->idle_ms >= standby_ms(in->standby_min)) {
            d.action = EW_POWER_ENTER_STANDBY;           /* rule 2: the idle timeout only; a press of the power key is an input of the system layer (ew_system_power_click), not a policy input */
        }
        return d;
    }
    if (!in->lock_ready) {
        return d;                                        /* rule 3a: the lock screen is not drawn yet; asleep, it would stay half drawn */
    }
    deep = ew_power_deep_due(in->battery_pct, in->on_usb, in->standby_ms);
    if (in->clock_paused && !deep) {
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
        /* woken by the user (a touch, a boot from deep sleep, or an input after the timer wake): the lock screen waits for the slider. Sleep when the last input is EW_POWER_TOUCH_IDLE_MS old
         * (a tap, a short drag, a touch that lets go is not an unlock); a boot from deep sleep is also kept awake for EW_POWER_BOOT_LOCK_MS (the lock screen must be seen before it can be used).
         * This comes before the deep sleep: a person who just touched the screen is never put into deep sleep under the finger. */
        const uint32_t need = in->wake == EW_WAKE_BOOT ? EW_POWER_BOOT_LOCK_MS : EW_POWER_TOUCH_IDLE_MS;
        if (in->idle_ms < EW_POWER_TOUCH_IDLE_MS || in->since_wake_ms < need) {
            return d;                                    /* the user is still there: the Hub marker does not count */
        }
    } else if (!deep && in->since_wake_ms != EW_POWER_NEVER_SLEPT && in->sync_window) {
        if (in->since_wake_ms < EW_POWER_SYNC_CAP_MS && !in->hub_settled) {
            return d;                                    /* sync window: wait for the Hub to say nothing more is queued (at most the cap) */
        }
        if (!in->lock_redrawn) {
            d.action = EW_POWER_END_SYNC;                /* the window is over: draw what it brought, then sleep */
            return d;
        }
    }
    if (deep) {
        d.action = in->clock_paused ? EW_POWER_DEEP_SLEEP : EW_POWER_PAUSE_CLOCK;   /* the screen says the clock is paused first (the next look finds the system busy, then the sleep) */
        return d;
    }
    if (ew_power_sync_period_ms(in->sync_mode) == 0u) {
        d.action = EW_POWER_MODEM_SLEEP;                 /* LIVE: the link stays, the CPU sleeps by itself, the ui task's own timer draws the minute */
        return d;
    }
    /* else: a minute wake with no sync window: the system layer has drawn the minute (screen_busy was 0), sleep again */
    d.action = EW_POWER_LIGHT_SLEEP;
    period = ew_power_sync_period_ms(in->sync_mode);
    timer = in->ms_to_minute != EW_POWER_NO_CLOCK ? in->ms_to_minute : period;
    {                                                    /* the last sleep ends exactly at the long idle deep sleep time (at least 1 ms) */
        const uint32_t left = in->standby_ms >= EW_POWER_DEEP_IDLE_MS ? 1u : EW_POWER_DEEP_IDLE_MS - in->standby_ms;
        if (left < timer) {
            timer = left;
        }
    }
    d.timer_ms = timer;
    return d;
}

int ew_power_low_battery(uint32_t vbat_mv, int current_known, int current_ma)
{
    if (vbat_mv < EW_BATT_VALID_MIN_MV || vbat_mv >= EW_BATT_SHUTDOWN_MV) {
        return 0;
    }
    if (current_known && current_ma > EW_BATT_CHARGING_MA) {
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

int ew_power_cpu_mhz(int tier, int idle_mhz)
{
    if (tier == EW_TIER_T0) {
        return (idle_mhz == 80 || idle_mhz == 160 || idle_mhz == 240) ? idle_mhz : EW_CPU_MHZ_IDLE_DEFAULT;
    }
    return EW_CPU_MHZ_FULL;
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
