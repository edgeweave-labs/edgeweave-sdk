#include <string.h>

#include "powerlog.h"

#define VERSION 1u
#define SLOT_BYTES 34u

static uint32_t hour_of(int64_t epoch_s)
{
    return epoch_s > 0 ? (uint32_t)(epoch_s / 3600) : 0u;
}

void ew_plog_init(ew_plog *l)
{
    memset(l, 0, sizeof(*l));
}

/* Cumulative counter difference; a counter that went down means the device rebooted, and the new value is all there is. */
static uint32_t delta(uint32_t now, uint32_t prev, int rebooted)
{
    return rebooted || now < prev ? now : now - prev;
}

static uint16_t add16(uint16_t a, uint32_t b)
{
    return b >= 65535u - a ? 65535u : (uint16_t)(a + b);
}

static int went_down(const ew_plog_counters *c, const ew_plog_counters *p)
{
    unsigned i;

    for (i = 0; i < 4; ++i) {
        if (c->awake_ms[i] < p->awake_ms[i]) {
            return 1;
        }
    }
    return c->asleep_ms < p->asleep_ms || c->wakes < p->wakes || c->wifi_ms < p->wifi_ms || c->refreshes < p->refreshes;
}

int ew_plog_sample(ew_plog *l, int64_t epoch_s, const ew_plog_counters *c, int pct, int vbus)
{
    const uint32_t h = hour_of(epoch_s);
    ew_plog_slot *sl;
    ew_plog_counters zero;
    const ew_plog_counters *p;
    int reboot, fresh = 0;
    unsigned i;

    if (h == 0u) {
        return 0;
    }
    sl = &l->slot[h % EW_PLOG_HOURS];
    if (sl->hour != h) {                    /* an older hour (or nothing) sits here: this hour starts clean */
        memset(sl, 0, sizeof(*sl));
        sl->hour = h;
        sl->pct = -1;
        fresh = 1;
    }
    memset(&zero, 0, sizeof(zero));
    p = l->have_prev ? &l->prev : &zero;
    reboot = !l->have_prev || went_down(c, p);
    for (i = 0; i < 4; ++i) {
        sl->awake_ms[i] += delta(c->awake_ms[i], p->awake_ms[i], reboot);
    }
    sl->asleep_ms += delta(c->asleep_ms, p->asleep_ms, reboot);
    sl->wifi_ms += delta(c->wifi_ms, p->wifi_ms, reboot);
    sl->wakes = add16(sl->wakes, delta(c->wakes, p->wakes, reboot));
    sl->refreshes = add16(sl->refreshes, delta(c->refreshes, p->refreshes, reboot));
    if (pct >= 0) {
        sl->pct = (int8_t)(pct > 100 ? 100 : pct);
    }
    if (vbus > 0) {
        sl->vbus = 1;
    }
    l->prev = *c;
    l->have_prev = 1;
    return fresh;
}

void ew_plog_view_get(const ew_plog *l, int64_t now_epoch_s, int battery, int vbus, ew_plog_view *out)
{
    const uint32_t now_h = hour_of(now_epoch_s);
    unsigned k, pairs = 0;
    int drain_sum = 0;
    uint64_t awake = 0, asleep_ms = 0, wifi = 0, awake_ms[4] = {0, 0, 0, 0};
    uint32_t wakes = 0, refreshes = 0;
    int prev_pct = -1, prev_vbus = 0, have_prev = 0;

    memset(out, 0, sizeof(*out));
    out->battery = battery;
    out->vbus = vbus;
    out->drain_x10 = -1;
    out->remain_h = -1;
    out->asleep_pct = -1;
    for (k = 0; k < EW_PLOG_HOURS; ++k) {
        const uint32_t h = now_h >= EW_PLOG_HOURS - 1u - k ? now_h - (EW_PLOG_HOURS - 1u - k) : 0u;     /* k = 0 is the oldest hour of the window */
        const ew_plog_slot *sl = h != 0u ? &l->slot[h % EW_PLOG_HOURS] : NULL;
        int pct = -1, on_usb = 0;

        if (sl != NULL && sl->hour == h) {
            unsigned i;
            ++out->hours;
            for (i = 0; i < 4; ++i) {
                awake_ms[i] += sl->awake_ms[i];
            }
            asleep_ms += sl->asleep_ms;
            wifi += sl->wifi_ms;
            wakes += sl->wakes;
            refreshes += sl->refreshes;
            pct = sl->pct;
            on_usb = sl->vbus;
        }
        if (k == EW_PLOG_HOURS - 1u) {              /* the current hour: the live reading wins (the last sample may be minutes old) */
            if (battery >= 0) {
                pct = battery;
            }
            on_usb = on_usb || vbus > 0;
        }
        out->curve[k] = pct;
        if (pct >= 0 && have_prev && prev_pct >= 0 && !prev_vbus && !on_usb) {
            drain_sum += prev_pct - pct;
            ++pairs;
        }
        have_prev = pct >= 0;
        prev_pct = pct;
        prev_vbus = on_usb;
    }
    for (k = 0; k < 4; ++k) {
        out->awake_s[k] = (uint32_t)(awake_ms[k] / 1000u);
        awake += awake_ms[k];
    }
    out->asleep_s = (uint32_t)(asleep_ms / 1000u);
    out->wifi_s = (uint32_t)(wifi / 1000u);
    out->wakes = wakes;
    out->refreshes = refreshes;
    if (awake + asleep_ms > 0u) {
        out->asleep_pct = (int)((asleep_ms * 100u + (awake + asleep_ms) / 2u) / (awake + asleep_ms));
    }
    if (pairs >= 2u) {
        int avg = (drain_sum * 10 + (drain_sum >= 0 ? (int)pairs / 2 : -(int)pairs / 2)) / (int)pairs;
        out->drain_x10 = avg > 0 ? avg : 0;
        if (out->drain_x10 > 0 && battery >= 0 && vbus <= 0) {
            out->remain_h = battery * 10 / out->drain_x10;
        }
    }
}

/* ---- persistence: version, slot count, 24 slots of SLOT_BYTES little-endian, a 16-bit sum of everything before it */
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t sum16(const uint8_t *p, size_t n)
{
    uint32_t s = 0x5a5au;
    size_t i;

    for (i = 0; i < n; ++i) {
        s = (s * 31u + p[i]) & 0xffffu;
    }
    return (uint16_t)s;
}

size_t ew_plog_save(const ew_plog *l, uint8_t *buf, size_t cap)
{
    const size_t total = 2u + EW_PLOG_HOURS * SLOT_BYTES + 2u;
    size_t pos = 2u;
    unsigned k, i;
    uint16_t sum;

    if (cap < total || total > EW_PLOG_BLOB_MAX) {
        return 0;
    }
    buf[0] = VERSION;
    buf[1] = EW_PLOG_HOURS;
    for (k = 0; k < EW_PLOG_HOURS; ++k) {
        const ew_plog_slot *sl = &l->slot[k];

        put32(buf + pos, sl->hour);
        for (i = 0; i < 4; ++i) {
            put32(buf + pos + 4u + 4u * i, sl->awake_ms[i]);
        }
        put32(buf + pos + 20u, sl->asleep_ms);
        put32(buf + pos + 24u, sl->wifi_ms);
        buf[pos + 28u] = (uint8_t)sl->wakes;
        buf[pos + 29u] = (uint8_t)(sl->wakes >> 8);
        buf[pos + 30u] = (uint8_t)sl->refreshes;
        buf[pos + 31u] = (uint8_t)(sl->refreshes >> 8);
        buf[pos + 32u] = (uint8_t)sl->pct;
        buf[pos + 33u] = sl->vbus;
        pos += SLOT_BYTES;
    }
    sum = sum16(buf, pos);
    buf[pos] = (uint8_t)sum;
    buf[pos + 1u] = (uint8_t)(sum >> 8);
    return pos + 2u;
}

int ew_plog_load(ew_plog *l, const uint8_t *buf, size_t n)
{
    const size_t total = 2u + EW_PLOG_HOURS * SLOT_BYTES + 2u;
    size_t pos = 2u;
    unsigned k, i;

    ew_plog_init(l);
    if (n != total || buf[0] != VERSION || buf[1] != EW_PLOG_HOURS ||
        sum16(buf, total - 2u) != (uint16_t)(buf[total - 2u] | ((unsigned)buf[total - 1u] << 8))) {
        return -1;
    }
    for (k = 0; k < EW_PLOG_HOURS; ++k) {
        ew_plog_slot *sl = &l->slot[k];

        sl->hour = get32(buf + pos);
        for (i = 0; i < 4; ++i) {
            sl->awake_ms[i] = get32(buf + pos + 4u + 4u * i);
        }
        sl->asleep_ms = get32(buf + pos + 20u);
        sl->wifi_ms = get32(buf + pos + 24u);
        sl->wakes = (uint16_t)(buf[pos + 28u] | ((unsigned)buf[pos + 29u] << 8));
        sl->refreshes = (uint16_t)(buf[pos + 30u] | ((unsigned)buf[pos + 31u] << 8));
        sl->pct = (int8_t)buf[pos + 32u];
        sl->vbus = buf[pos + 33u] != 0u;
        if (sl->hour != 0u && sl->hour % EW_PLOG_HOURS != k) {      /* a slot in the wrong place: not ours */
            ew_plog_init(l);
            return -1;
        }
        pos += SLOT_BYTES;
    }
    return 0;
}
