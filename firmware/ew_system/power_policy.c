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
    if (!in->lock_ready) {
        return d;                                        /* 規則 3a：鎖定畫面還沒畫好（請求中）：不睡，睡著會把畫面卡在一半 */
    }
    if (in->on_usb) {
        return d;                                        /* 規則 3、4：USB 接著不睡、不深睡 */
    }
    deep = deep_ms(in->deep_sleep_min);
    if (deep != 0u && in->standby_ms >= deep) {
        d.action = EW_POWER_DEEP_SLEEP;                  /* 規則 3：到點就深睡 */
        return d;
    }
    if (in->since_wake_ms != EW_POWER_NEVER_SLEPT) {      /* 睡過（或從深睡開機）：還在醒來之後的窗口裡嗎 */
        if (in->wake != EW_WAKE_TIMER || in->idle_ms < in->since_wake_ms) {
            /* 使用者叫醒的（碰螢幕、深睡開機；或計時器醒來之後有人碰了）：鎖定畫面等他拖滑桿。最後一次輸入之後閒置 EW_POWER_TOUCH_IDLE_MS 才睡
             * （輕點、短拖、碰一下就放：不是解鎖，很快回去睡）；深睡醒來的開機另外保證醒著 EW_POWER_BOOT_LOCK_MS（畫面要先畫出來使用者才看得到滑桿）。 */
            const uint32_t need = in->wake == EW_WAKE_BOOT ? EW_POWER_BOOT_LOCK_MS : EW_POWER_TOUCH_IDLE_MS;
            if (in->idle_ms < EW_POWER_TOUCH_IDLE_MS || in->since_wake_ms < need) {
                return d;                                /* 使用者還在：不睡，Hub 的標記不算 */
            }
        } else if (in->since_wake_ms < EW_POWER_SYNC_CAP_MS && !(in->hub_settled && in->since_wake_ms >= EW_POWER_REDRAW_MS)) {
            return d;                                    /* 同步窗口：等 Hub 說沒有更多了（最多到上限） */
        }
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

int ew_power_tier(int in_standby, int wake_user, int ota_active)
{
    if (ota_active) {
        return EW_TIER_T3;
    }
    if (!in_standby || wake_user) {
        return EW_TIER_T2;
    }
    return EW_TIER_T1;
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
