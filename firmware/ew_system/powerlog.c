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

/* The owners whose whole column is empty leave the table, so that apps used a day ago make room. */
static void owners_trim(ew_plog *l)
{
    unsigned a, k;

    for (a = 0; a < EW_PLOG_APPS; ++a) {
        int used = 0;

        for (k = 0; k < EW_PLOG_HOURS; ++k) {
            used |= l->app[a].uc[k] != 0u;
        }
        if (!used) {
            memset(&l->app[a], 0, sizeof(l->app[a]));
        }
    }
}

/* The slot of hour h; a slot that holds an older hour (or nothing) starts clean, its owner columns with it. *fresh = 1 when it was started now. */
static ew_plog_slot *slot_for(ew_plog *l, uint32_t h, int *fresh)
{
    ew_plog_slot *sl = &l->slot[h % EW_PLOG_HOURS];

    *fresh = 0;
    if (sl->hour != h) {
        const unsigned k = h % EW_PLOG_HOURS;
        unsigned a;

        memset(sl, 0, sizeof(*sl));
        sl->hour = h;
        sl->pct = -1;
        l->sys.uc[k] = l->sys.est[k] = 0;
        for (a = 0; a < EW_PLOG_APPS; ++a) {
            l->app[a].uc[k] = l->app[a].est[k] = 0;
        }
        owners_trim(l);
        *fresh = 1;
    }
    return sl;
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
    sl = slot_for(l, h, &fresh);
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

/* ---- charge per owner */

static uint64_t owner_total(const ew_plog_owner *o)
{
    uint64_t t = 0;
    unsigned k;

    for (k = 0; k < EW_PLOG_HOURS; ++k) {
        t += o->uc[k];
    }
    return t;
}

static uint32_t add32(uint32_t a, uint32_t b)
{
    return b >= 0xffffffffu - a ? 0xffffffffu : a + b;
}

/* The entry of an app id. A new id takes a free entry; when none is free the entry with the least charge is folded into the system and reused. */
static ew_plog_owner *owner_for(ew_plog *l, const char *id)
{
    unsigned a, k, least = 0;
    uint64_t least_total = 0;

    if (id == NULL || id[0] == '\0' || strlen(id) >= EW_PLOG_ID_MAX) {
        return &l->sys;
    }
    for (a = 0; a < EW_PLOG_APPS; ++a) {
        if (strcmp(l->app[a].id, id) == 0) {
            return &l->app[a];
        }
    }
    for (a = 0; a < EW_PLOG_APPS; ++a) {
        if (l->app[a].id[0] == '\0') {
            goto take;
        }
        {
            const uint64_t t = owner_total(&l->app[a]);

            if (a == 0u || t < least_total) {
                least = a;
                least_total = t;
            }
        }
    }
    a = least;
    for (k = 0; k < EW_PLOG_HOURS; ++k) {                   /* the folded charge stays in the 24 hours: it is the system's now */
        l->sys.uc[k] = add32(l->sys.uc[k], l->app[a].uc[k]);
        l->sys.est[k] = add32(l->sys.est[k], l->app[a].est[k]);
    }
take:
    memset(&l->app[a], 0, sizeof(l->app[a]));
    memcpy(l->app[a].id, id, strlen(id) + 1u);
    return &l->app[a];
}

int ew_plog_charge(ew_plog *l, int64_t epoch_s, const char *id, uint32_t uc, int est)
{
    const uint32_t h = hour_of(epoch_s);
    ew_plog_owner *o;
    int fresh = 0;

    if (h == 0u) {
        return 0;
    }
    (void)slot_for(l, h, &fresh);
    o = owner_for(l, id);
    o->uc[h % EW_PLOG_HOURS] = add32(o->uc[h % EW_PLOG_HOURS], uc);
    if (est) {
        o->est[h % EW_PLOG_HOURS] = add32(o->est[h % EW_PLOG_HOURS], uc);
    }
    return fresh;
}

void ew_plog_ema_note(ew_plog *l, unsigned cls, int ma, uint32_t dt_ms)
{
    int64_t now16;

    if (cls >= EW_PLOG_CLASSES || ma < 0 || dt_ms == 0u) {
        return;
    }
    now16 = (int64_t)ma * 16;
    if (!(l->have_ema & (1u << cls))) {
        l->ema16[cls] = (uint16_t)(now16 > 65535 ? 65535 : now16);
        l->have_ema |= (uint8_t)(1u << cls);
        return;
    }
    {
        const int64_t cur = l->ema16[cls];
        const int64_t next = cur + (now16 - cur) * (int64_t)dt_ms / ((int64_t)dt_ms + EW_PLOG_TAU_MS);

        l->ema16[cls] = (uint16_t)(next < 0 ? 0 : (next > 65535 ? 65535 : next));
    }
}

unsigned ew_plog_ema_get16(const ew_plog *l, unsigned cls)
{
    return cls < EW_PLOG_CLASSES && (l->have_ema & (1u << cls)) ? l->ema16[cls] : 0u;
}

/* The charge of an owner in the slots that belong to the 24 hours that end with hour now_h. */
static void owner_window(const ew_plog *l, const ew_plog_owner *o, uint32_t now_h, uint64_t *uc, uint64_t *est)
{
    unsigned k;

    *uc = *est = 0;
    for (k = 0; k < EW_PLOG_HOURS; ++k) {
        const uint32_t h = now_h >= EW_PLOG_HOURS - 1u - k ? now_h - (EW_PLOG_HOURS - 1u - k) : 0u;
        const unsigned idx = h % EW_PLOG_HOURS;

        if (h != 0u && l->slot[idx].hour == h) {
            *uc += o->uc[idx];
            *est += o->est[idx];
        }
    }
}

uint64_t ew_plog_shares(const ew_plog *l, int64_t now_epoch_s, const char *const *ids, unsigned n, ew_plog_share *out, ew_plog_share *sys)
{
    const uint32_t now_h = hour_of(now_epoch_s);
    uint64_t c[EW_PLOG_SHARES_MAX + 1u], e[EW_PLOG_SHARES_MAX + 1u], total = 0, a_uc, a_est;
    unsigned i, a, floor_sum = 0, left;
    uint64_t rem[EW_PLOG_SHARES_MAX + 1u];

    if (n > EW_PLOG_SHARES_MAX) {
        n = EW_PLOG_SHARES_MAX;
    }
    for (i = 0; i < n; ++i) {
        c[i] = e[i] = 0;
        for (a = 0; a < EW_PLOG_APPS; ++a) {
            if (l->app[a].id[0] != '\0' && strcmp(l->app[a].id, ids[i]) == 0) {
                owner_window(l, &l->app[a], now_h, &a_uc, &a_est);
                c[i] = a_uc;
                e[i] = a_est;
                break;
            }
        }
        total += c[i];
    }
    owner_window(l, &l->sys, now_h, &a_uc, &a_est);        /* the system, and every app the caller does not list */
    c[n] = a_uc;
    e[n] = a_est;
    for (a = 0; a < EW_PLOG_APPS; ++a) {
        int listed = 0;

        if (l->app[a].id[0] == '\0') {
            continue;
        }
        for (i = 0; i < n && !listed; ++i) {
            listed = strcmp(l->app[a].id, ids[i]) == 0;
        }
        if (!listed) {
            owner_window(l, &l->app[a], now_h, &a_uc, &a_est);
            c[n] += a_uc;
            e[n] += a_est;
        }
    }
    total += c[n];
    if (total == 0u) {
        for (i = 0; i < n; ++i) {
            out[i].pct = -1;
            out[i].est = 0;
        }
        sys->pct = -1;
        sys->est = 0;
        return 0;
    }
    for (i = 0; i <= n; ++i) {                              /* largest remainder: whole percentages that add up to exactly 100 */
        const unsigned f = (unsigned)(c[i] * 100u / total);

        rem[i] = c[i] * 100u % total;
        floor_sum += f;
        if (i < n) {
            out[i].pct = (int)f;
            out[i].est = e[i] * 2u > c[i];
        } else {
            sys->pct = (int)f;
            sys->est = e[i] * 2u > c[i];
        }
    }
    for (left = 100u - floor_sum; left > 0u; --left) {
        unsigned best = 0;
        uint64_t best_rem = 0;
        int found = 0;

        for (i = 0; i <= n; ++i) {
            if (rem[i] > best_rem || (!found && rem[i] > 0u)) {
                best = i;
                best_rem = rem[i];
                found = 1;
            }
        }
        if (!found) {
            break;
        }
        rem[best] = 0;
        if (best < n) {
            ++out[best].pct;
        } else {
            ++sys->pct;
        }
    }
    return total;
}

/* ---- persistence of the charge: version, entries (the system first, then the apps that have charge), the two averages; an owner-hour is 15 bits of EW_PLOG_QUANT_UC and the "mostly estimated" bit. */
#define OWNERS_VERSION 1u

static uint16_t quant(uint32_t uc, uint32_t est)
{
    uint32_t q = uc / EW_PLOG_QUANT_UC;

    if (q > 0x7fffu) {
        q = 0x7fffu;
    }
    return (uint16_t)(q | ((uint64_t)est * 2u > uc ? 0x8000u : 0u));
}

size_t ew_plog_owners_save(const ew_plog *l, uint8_t *buf, size_t cap)
{
    size_t pos = 0;
    unsigned a, k, count = 0;

    if (cap < EW_PLOG_BLOB_MAX) {
        return 0;
    }
    for (a = 0; a < EW_PLOG_APPS; ++a) {
        count += l->app[a].id[0] != '\0';
    }
    buf[pos++] = OWNERS_VERSION;
    buf[pos++] = (uint8_t)count;
    buf[pos++] = l->have_ema;
    for (k = 0; k < EW_PLOG_CLASSES; ++k) {
        buf[pos++] = (uint8_t)l->ema16[k];
        buf[pos++] = (uint8_t)(l->ema16[k] >> 8);
    }
    for (a = 0; a <= EW_PLOG_APPS; ++a) {
        const ew_plog_owner *o = a == 0u ? &l->sys : &l->app[a - 1u];
        const size_t idn = a == 0u ? 0u : strlen(o->id);

        if (a > 0u && idn == 0u) {
            continue;
        }
        buf[pos++] = (uint8_t)idn;
        memcpy(buf + pos, o->id, idn);
        pos += idn;
        for (k = 0; k < EW_PLOG_HOURS; ++k) {
            const uint16_t q = quant(o->uc[k], o->est[k]);

            buf[pos++] = (uint8_t)q;
            buf[pos++] = (uint8_t)(q >> 8);
        }
    }
    {
        const uint16_t sum = sum16(buf, pos);

        buf[pos++] = (uint8_t)sum;
        buf[pos++] = (uint8_t)(sum >> 8);
    }
    return pos;
}

static void owners_clear(ew_plog *l)
{
    memset(&l->sys, 0, sizeof(l->sys));
    memset(l->app, 0, sizeof(l->app));
    memset(l->ema16, 0, sizeof(l->ema16));
    l->have_ema = 0;
}

int ew_plog_owners_load(ew_plog *l, const uint8_t *buf, size_t n)
{
    size_t pos = 3u + 2u * EW_PLOG_CLASSES;
    unsigned a, k, count, have;

    owners_clear(l);
    if (n < pos + 2u || buf[0] != OWNERS_VERSION || sum16(buf, n - 2u) != (uint16_t)(buf[n - 2u] | ((unsigned)buf[n - 1u] << 8))) {
        return -1;
    }
    count = buf[1];
    have = buf[2];
    if (count > EW_PLOG_APPS) {
        return -1;
    }
    for (a = 0; a <= count; ++a) {
        ew_plog_owner *o = a == 0u ? &l->sys : &l->app[a - 1u];
        size_t idn;

        if (pos + 1u > n - 2u) {
            owners_clear(l);
            return -1;
        }
        idn = buf[pos++];
        if ((a == 0u && idn != 0u) || (a > 0u && (idn == 0u || idn >= EW_PLOG_ID_MAX)) || pos + idn + 2u * EW_PLOG_HOURS > n - 2u) {
            owners_clear(l);
            return -1;
        }
        memcpy(o->id, buf + pos, idn);
        o->id[idn] = '\0';
        pos += idn;
        for (k = 0; k < EW_PLOG_HOURS; ++k) {
            const uint16_t q = (uint16_t)(buf[pos] | ((unsigned)buf[pos + 1u] << 8));

            o->uc[k] = (uint32_t)(q & 0x7fffu) * EW_PLOG_QUANT_UC;
            o->est[k] = (q & 0x8000u) != 0u ? o->uc[k] : 0u;
            pos += 2u;
        }
    }
    if (pos != n - 2u) {
        owners_clear(l);
        return -1;
    }
    for (k = 0; k < EW_PLOG_CLASSES; ++k) {
        l->ema16[k] = (uint16_t)(buf[3u + 2u * k] | ((unsigned)buf[4u + 2u * k] << 8));
    }
    l->have_ema = (uint8_t)(have & ((1u << EW_PLOG_CLASSES) - 1u));
    return 0;
}
