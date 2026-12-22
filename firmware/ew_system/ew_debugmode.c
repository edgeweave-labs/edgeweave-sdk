/* Debug Mode 的額度與 flash 節流（可攜純函式）：規則見 ew_debugmode.h。 */
#include "ew_debugmode.h"

#include <string.h>

void ew_db_copy(char *dst, size_t cap, const char *src)
{
    size_t i = 0u;

    if (dst == NULL || cap == 0u) {
        return;
    }
    if (src != NULL) {
        while (src[i] != '\0' && i + 1u < cap) {
            dst[i] = src[i];
            ++i;
        }
    }
    dst[i] = '\0';
}

void ew_db_init(ew_db_state *st, const ew_db_state *persisted)
{
    if (st == NULL) {
        return;
    }
    memset(st, 0, sizeof(*st));
    if (persisted != NULL) {
        *st = *persisted;
        st->by[EW_DB_BY_CAP - 1u] = '\0';
        st->from[EW_DB_FROM_CAP - 1u] = '\0';
        st->dirty = 0;                       /* 載入當下不算有變動 */
    }
    if (st->left_s < 0) {
        st->left_s = 0;
    }
    if (!st->enabled) {
        st->usb = 0;
    }
}

/* 關閉的唯一寫入點（人關的、額度用完、電量太低）：USB 控制跟著收回。 */
static void close_(ew_db_state *st)
{
    st->enabled = 0;
    st->usb = 0;
    st->dirty = 1;
}

uint32_t ew_db_left_minutes(const ew_db_state *st)
{
    if (st == NULL || !st->enabled || st->left_s <= 0) {
        return 0u;
    }
    return (uint32_t)(((uint64_t)(uint32_t)st->left_s + 59u) / 60u);
}

uint32_t ew_db_enable(ew_db_state *st, int32_t minutes, const char *by, const char *from, uint32_t now_s)
{
    uint32_t mins;

    if (st == NULL) {
        return 0u;
    }
    if (minutes <= 0) {
        mins = EW_DB_DEFAULT_MINUTES;
    } else if ((uint32_t)minutes > EW_DB_MAX_MINUTES) {
        mins = EW_DB_MAX_MINUTES;
    } else {
        mins = (uint32_t)minutes;
    }
    st->enabled = 1;
    st->left_s = (int32_t)(mins * 60u);
    ew_db_copy(st->by, sizeof(st->by), by);
    ew_db_copy(st->from, sizeof(st->from), from);
    st->opened_at_s = now_s;
    st->have_opener = 1;
    if (strcmp(st->from, EW_DB_FROM_DEVICE) == 0) {
        st->usb = 1;                         /* 人在裝置上開的；別的來源不開、也不收回已經開著的 */
    }
    st->dirty = 1;
    return mins;
}

int ew_db_disable(ew_db_state *st, const char *by, const char *from, uint32_t now_s)
{
    (void)now_s;
    if (st == NULL) {
        return 0;
    }
    (void)by;
    (void)from;                              /* 關的人板子層寫進 log 一行即可；狀態裡留的 by／from 永遠是「誰打開的」 */
    if (st->enabled) {
        close_(st);
    }
    return 1;
}

int ew_db_tick(ew_db_state *st, uint32_t dt_s, int on_vbus, int batt_pct)
{
    int32_t before_min;

    if (st == NULL || !st->enabled) {
        return EW_DB_NONE;
    }
    if (!!on_vbus != !!st->last_on_power) {
        st->dirty = 1;                       /* 電源切換：板子層存一次 */
    }
    st->last_on_power = !!on_vbus;
    if (on_vbus) {
        return EW_DB_OK;                     /* 接電源：暫停、不倒數 */
    }
    if (batt_pct >= 0 && batt_pct < EW_DB_LOW_BATT_PCT) {
        close_(st);
        st->left_s = 0;
        return EW_DB_EXPIRED_LOW_BATTERY;
    }
    before_min = st->left_s <= 0 ? 0 : (st->left_s + 59) / 60;
    if (dt_s >= (uint32_t)(st->left_s > 0 ? st->left_s : 0)) {
        close_(st);
        st->left_s = 0;
        return EW_DB_EXPIRED_BUDGET;
    }
    st->left_s -= (int32_t)dt_s;
    if ((st->left_s + 59) / 60 != before_min) {
        st->dirty = 1;                       /* 走到下一個整分鐘：順手存，掉電最多多給一分鐘（板子層另有 5 分鐘存一次） */
    }
    return EW_DB_OK;
}

static uint32_t bucket_of(uint32_t now_s)
{
    return now_s / 3600u;
}

int ew_db_flash_allow(const ew_db_state *st, uint32_t now_s)
{
    if (st == NULL) {
        return 0;
    }
    if (bucket_of(now_s) != st->hour_bucket) {
        return 1;                            /* 新的一桶：還沒用掉任何額度 */
    }
    return st->sectors_this_hour < EW_DB_FLASH_SECTORS_PER_HOUR;
}

int ew_db_flash_take(ew_db_state *st, uint32_t now_s)
{
    if (st == NULL) {
        return 0;
    }
    if (bucket_of(now_s) != st->hour_bucket) {
        st->hour_bucket = bucket_of(now_s);
        st->sectors_this_hour = 0u;
    }
    if (st->sectors_this_hour >= EW_DB_FLASH_SECTORS_PER_HOUR) {
        return 0;
    }
    ++st->sectors_this_hour;
    st->dirty = 1;
    return 1;
}
