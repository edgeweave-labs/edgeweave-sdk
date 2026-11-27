#include <stddef.h>
#include <string.h>

#include "wifi_store.h"

#define BLOB_VERSION 1u

/* strnlen is not in C11 */
static size_t len_max(const char *s, size_t max)
{
    size_t n = 0;
    while (n < max && s[n] != '\0') {
        ++n;
    }
    return n;
}

void ew_wifi_list_init(ew_wifi_list *l)
{
    memset(l, 0, sizeof(*l));
}

int ew_wifi_list_find(const ew_wifi_list *l, const char *ssid)
{
    int i;
    for (i = 0; i < l->n; ++i) {
        if (strncmp(l->e[i].ssid, ssid, EW_WIFI_SSID_MAX) == 0) {
            return i;
        }
    }
    return -1;
}

int ew_wifi_list_put(ew_wifi_list *l, const char *ssid, const char *password, int hidden, int64_t now)
{
    const size_t sl = ssid != NULL ? len_max(ssid, EW_WIFI_SSID_MAX + 1) : 0;
    const size_t pl = password != NULL ? len_max(password, EW_WIFI_PASSWORD_MAX + 1) : 0;
    int at, i;
    ew_wifi_entry *e;

    if (sl == 0 || sl > EW_WIFI_SSID_MAX || pl > EW_WIFI_PASSWORD_MAX) {
        return -1;
    }
    at = ew_wifi_list_find(l, ssid);
    if (at < 0) {
        if (l->n < EW_WIFI_KNOWN_MAX) {
            at = l->n++;
        } else {
            at = 0;                                          /* full: the one that worked longest ago goes */
            for (i = 1; i < l->n; ++i) {
                if (l->e[i].last_ok < l->e[at].last_ok) {
                    at = i;
                }
            }
        }
    }
    e = &l->e[at];
    memset(e, 0, sizeof(*e));
    memcpy(e->ssid, ssid, sl);
    if (pl > 0) {
        memcpy(e->password, password, pl);
    }
    e->hidden = hidden != 0;
    e->last_ok = now;
    return 0;
}

int ew_wifi_list_touch(ew_wifi_list *l, const char *ssid, int64_t now)
{
    const int at = ew_wifi_list_find(l, ssid);
    if (at < 0) {
        return -1;
    }
    l->e[at].last_ok = now;
    return 0;
}

int ew_wifi_list_remove(ew_wifi_list *l, const char *ssid)
{
    const int at = ew_wifi_list_find(l, ssid);
    if (at < 0) {
        return -1;
    }
    memmove(&l->e[at], &l->e[at + 1], (size_t)(l->n - at - 1) * sizeof(l->e[0]));
    --l->n;
    memset(&l->e[l->n], 0, sizeof(l->e[0]));                 /* the password of the forgotten network does not stay in the array */
    return 0;
}

int ew_wifi_list_view(const ew_wifi_list *l, ew_wifi_known *out, int max)
{
    int idx[EW_WIFI_KNOWN_MAX], i, j, n = 0;

    for (i = 0; i < l->n && i < EW_WIFI_KNOWN_MAX; ++i) {    /* most recent first: insertion sort of the indices (stable: equal times keep the list order) */
        for (j = n; j > 0 && l->e[idx[j - 1]].last_ok < l->e[i].last_ok; --j) {
            idx[j] = idx[j - 1];
        }
        idx[j] = i;
        ++n;
    }
    for (i = 0; i < n && i < max; ++i) {
        memset(&out[i], 0, sizeof(out[i]));
        memcpy(out[i].ssid, l->e[idx[i]].ssid, sizeof(out[i].ssid));
        out[i].last_ok = l->e[idx[i]].last_ok;
        out[i].hidden = l->e[idx[i]].hidden;
    }
    return i;
}

int ew_wifi_list_seed(ew_wifi_list *l, const char *ssid, const char *password)
{
    if (ssid == NULL || ssid[0] == '\0') {
        return -1;
    }
    return ew_wifi_list_put(l, ssid, password, 0, 0);
}

/* CRC-32 (IEEE, reflected): small and table-free; the blob is a few hundred bytes. */
static uint32_t crc32(const uint8_t *p, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    size_t i;
    int k;
    for (i = 0; i < n; ++i) {
        c ^= p[i];
        for (k = 0; k < 8; ++k) {
            c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1u)));
        }
    }
    return ~c;
}

size_t ew_wifi_list_encode(const ew_wifi_list *l, uint8_t *out, size_t cap)
{
    size_t at = 0;
    int i, k;
    uint32_t c;

    if (cap < EW_WIFI_BLOB_MAX) {
        return 0;
    }
    out[at++] = BLOB_VERSION;
    out[at++] = (uint8_t)l->n;
    for (i = 0; i < l->n; ++i) {
        const ew_wifi_entry *e = &l->e[i];
        const size_t sl = len_max(e->ssid, EW_WIFI_SSID_MAX), pl = len_max(e->password, EW_WIFI_PASSWORD_MAX);
        out[at++] = (uint8_t)sl;
        out[at++] = (uint8_t)pl;
        out[at++] = e->hidden;
        memcpy(out + at, e->ssid, sl);
        at += sl;
        memcpy(out + at, e->password, pl);
        at += pl;
        for (k = 0; k < 8; ++k) {
            out[at++] = (uint8_t)((uint64_t)e->last_ok >> (8 * k));
        }
    }
    c = crc32(out, at);
    for (k = 0; k < 4; ++k) {
        out[at++] = (uint8_t)(c >> (8 * k));
    }
    return at;
}

int ew_wifi_list_decode(ew_wifi_list *l, const uint8_t *blob, size_t n)
{
    size_t at = 2;
    int i, k, count;
    uint32_t want = 0;

    ew_wifi_list_init(l);
    if (blob == NULL || n < 6 || blob[0] != BLOB_VERSION || blob[1] > EW_WIFI_KNOWN_MAX) {
        return -1;
    }
    for (k = 0; k < 4; ++k) {
        want |= (uint32_t)blob[n - 4 + (size_t)k] << (8 * k);
    }
    if (crc32(blob, n - 4) != want) {
        return -1;
    }
    count = blob[1];
    for (i = 0; i < count; ++i) {
        ew_wifi_entry *e = &l->e[i];
        size_t sl, pl;
        uint64_t t = 0;
        if (at + 3 > n - 4) {
            ew_wifi_list_init(l);
            return -1;
        }
        sl = blob[at];
        pl = blob[at + 1];
        e->hidden = blob[at + 2] != 0;
        at += 3;
        if (sl == 0 || sl > EW_WIFI_SSID_MAX || pl > EW_WIFI_PASSWORD_MAX || at + sl + pl + 8 > n - 4) {
            ew_wifi_list_init(l);
            return -1;
        }
        memcpy(e->ssid, blob + at, sl);
        at += sl;
        memcpy(e->password, blob + at, pl);
        at += pl;
        for (k = 0; k < 8; ++k) {
            t |= (uint64_t)blob[at + (size_t)k] << (8 * k);
        }
        at += 8;
        e->last_ok = (int64_t)t;
    }
    if (at != n - 4) {
        ew_wifi_list_init(l);
        return -1;
    }
    l->n = count;
    return 0;
}

/* ---- The access point that worked last (wifi_store.h) */

#define LAST_VERSION 1u

void ew_wifi_last_clear(ew_wifi_last *a)
{
    memset(a, 0, sizeof(*a));
}

static int bssid_ok(const uint8_t *b)
{
    int zero = 1, ones = 1, i;
    for (i = 0; i < 6; ++i) {
        zero = zero && b[i] == 0x00;
        ones = ones && b[i] == 0xff;
    }
    return !zero && !ones;
}

int ew_wifi_last_set(ew_wifi_last *a, const char *ssid, int channel, const uint8_t *bssid)
{
    const size_t sl = ssid != NULL ? len_max(ssid, EW_WIFI_SSID_MAX + 1) : 0;

    if (sl == 0 || sl > EW_WIFI_SSID_MAX || channel < 1 || channel > 14 || bssid == NULL || !bssid_ok(bssid)) {
        return -1;
    }
    memset(a->ssid, 0, sizeof(a->ssid));
    memcpy(a->ssid, ssid, sl);
    a->channel = (uint8_t)channel;
    memcpy(a->bssid, bssid, 6);
    return 0;
}

int ew_wifi_last_direct(const ew_wifi_last *a, const ew_wifi_list *l)
{
    return a->channel != 0 && a->ssid[0] != '\0' && ew_wifi_list_find(l, a->ssid) >= 0;
}

size_t ew_wifi_last_encode(const ew_wifi_last *a, uint8_t *out, size_t cap)
{
    const size_t sl = len_max(a->ssid, EW_WIFI_SSID_MAX);
    size_t at = 0;
    uint32_t c;
    int k;

    if (a->channel == 0 || sl == 0 || cap < EW_WIFI_LAST_BLOB_MAX) {
        return 0;
    }
    out[at++] = LAST_VERSION;
    out[at++] = a->channel;
    memcpy(out + at, a->bssid, 6);
    at += 6;
    out[at++] = (uint8_t)sl;
    memcpy(out + at, a->ssid, sl);
    at += sl;
    c = crc32(out, at);
    for (k = 0; k < 4; ++k) {
        out[at++] = (uint8_t)(c >> (8 * k));
    }
    return at;
}

int ew_wifi_last_decode(ew_wifi_last *a, const uint8_t *blob, size_t n)
{
    uint32_t want = 0;
    size_t sl;
    int k;

    ew_wifi_last_clear(a);
    if (blob == NULL || n < 3 + 6 + 1 + 4 || blob[0] != LAST_VERSION) {
        return -1;
    }
    sl = blob[8];
    if (sl == 0 || sl > EW_WIFI_SSID_MAX || n != 3 + 6 + sl + 4 || blob[1] < 1 || blob[1] > 14 || !bssid_ok(blob + 2)) {
        return -1;
    }
    for (k = 0; k < 4; ++k) {
        want |= (uint32_t)blob[n - 4 + (size_t)k] << (8 * k);
    }
    if (crc32(blob, n - 4) != want) {
        return -1;
    }
    a->channel = blob[1];
    memcpy(a->bssid, blob + 2, 6);
    memcpy(a->ssid, blob + 9, sl);
    return 0;
}
