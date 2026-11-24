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

ew_power_decision ew_power_next(const ew_power_input *in)
{
    ew_power_decision d = {EW_POWER_STAY, 0u};
    uint32_t deep;

    if (in->ota_active || in->keep_awake) {
        return d;                                        /* 規則 1 */
    }
    if (!in->in_standby) {
        if (in->power_click || in->idle_ms >= standby_ms(in->standby_min)) {
            d.action = EW_POWER_ENTER_STANDBY;           /* 規則 2 */
        }
        return d;
    }
    if (in->on_usb) {
        return d;                                        /* 規則 3、4：USB 接著不睡、不深睡 */
    }
    deep = deep_ms(in->deep_sleep_min);
    if (deep != 0u && in->standby_ms >= deep) {
        d.action = EW_POWER_DEEP_SLEEP;                  /* 規則 3：到點就深睡 */
        return d;
    }
    if (in->since_wake_ms < EW_POWER_WAKE_GRACE_MS) {
        return d;
    }
    d.action = EW_POWER_LIGHT_SLEEP;
    d.timer_s = EW_POWER_SLEEP_TIMER_S;
    if (deep != 0u) {                                    /* 最後一次睡眠截短到深睡的時間點（進位，至少 1 秒） */
        const uint32_t left_s = (deep - in->standby_ms + 999u) / 1000u;
        if (left_s < d.timer_s) {
            d.timer_s = left_s < 1u ? 1u : left_s;
        }
    }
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
