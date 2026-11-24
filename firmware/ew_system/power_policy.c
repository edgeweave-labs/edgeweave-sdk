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

static uint32_t deep_ms(uint32_t minutes)
{
    if (minutes == EW_POWER_DEEP_NEVER) {
        return 0u;                                       /* 0＝不深睡 */
    }
    if (minutes == 0u) {
        minutes = EW_POWER_DEEP_MIN_DEFAULT;
    }
    if (minutes > EW_POWER_DEEP_MIN_MAX) {
        minutes = EW_POWER_DEEP_MIN_MAX;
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

int ew_power_sync_due(uint32_t since_sync_ms)
{
    return (uint64_t)since_sync_ms + EW_POWER_SYNC_SLACK_MS >= EW_POWER_SYNC_PERIOD_MS;
}

ew_power_decision ew_power_next(const ew_power_input *in)
{
    ew_power_decision d = {EW_POWER_STAY, 0u};
    uint32_t deep, timer;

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
    if (in->on_usb) {
        return d;                                        /* rules 3 and 4: on USB neither light sleep nor deep sleep */
    }
    if (in->screen_busy) {
        return d;                                        /* the minute, the redraw after a sync window or input is still being handled: the panel is driven from there */
    }
    deep = deep_ms(in->deep_sleep_min);
    if (deep != 0u && in->standby_ms >= deep) {
        d.action = EW_POWER_DEEP_SLEEP;                  /* it is time: no waiting for a reconnect */
        return d;
    }
    if (in->since_wake_ms != EW_POWER_NEVER_SLEPT) {      /* slept before (or booted from deep sleep): is the window after the wake still open */
        if (in->wake != EW_WAKE_TIMER || in->idle_ms < in->since_wake_ms) {
            /* woken by the user (a touch, a boot from deep sleep, or an input after the timer wake): the lock screen waits for the slider. Sleep when the last input is EW_POWER_TOUCH_IDLE_MS old
             * (a tap, a short drag, a touch that lets go is not an unlock); a boot from deep sleep is also kept awake for EW_POWER_BOOT_LOCK_MS (the lock screen must be seen before it can be used). */
            const uint32_t need = in->wake == EW_WAKE_BOOT ? EW_POWER_BOOT_LOCK_MS : EW_POWER_TOUCH_IDLE_MS;
            if (in->idle_ms < EW_POWER_TOUCH_IDLE_MS || in->since_wake_ms < need) {
                return d;                                /* the user is still there: the Hub marker does not count */
            }
        } else if (in->sync_window) {
            if (in->since_wake_ms < EW_POWER_SYNC_CAP_MS && !in->hub_settled) {
                return d;                                /* sync window: wait for the Hub to say nothing more is queued (at most the cap) */
            }
            if (!in->lock_redrawn) {
                d.action = EW_POWER_END_SYNC;            /* the window is over: draw what it brought, then sleep */
                return d;
            }
        }
        /* else: a minute wake with no sync window: the system layer has drawn the minute (screen_busy was 0), sleep again */
    }
    d.action = EW_POWER_LIGHT_SLEEP;
    timer = in->ms_to_minute != EW_POWER_NO_CLOCK ? in->ms_to_minute : EW_POWER_SYNC_PERIOD_MS;
    if (deep != 0u) {                                    /* the last sleep ends exactly at the deep sleep time (at least 1 ms) */
        const uint32_t left = deep - in->standby_ms;
        if (left < timer) {
            timer = left < 1u ? 1u : left;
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
