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

ew_power_decision ew_power_next(const ew_power_input *in)
{
    ew_power_decision d = {EW_POWER_STAY, 0u};

    if (in->ota_active || in->keep_awake) {
        return d;                                        /* 規則 1 */
    }
    if (!in->in_standby) {
        if (in->power_click || in->idle_ms >= standby_ms(in->standby_min)) {
            d.action = EW_POWER_ENTER_STANDBY;           /* 規則 2 */
        }
        return d;
    }
    if (in->on_usb || in->since_wake_ms < EW_POWER_WAKE_GRACE_MS) {
        return d;                                        /* 規則 3 */
    }
    d.action = EW_POWER_LIGHT_SLEEP;
    d.timer_s = EW_POWER_SLEEP_TIMER_S;
    return d;
}
