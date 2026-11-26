#include <stddef.h>
#include <string.h>

#include "wifi_select.h"

static int same(const char *a, const char *b)
{
    return strncmp(a, b, EW_WIFI_SSID_MAX) == 0;
}

int ew_wifi_scan_merge(const ew_wifi_ap *raw, int n, ew_wifi_ap *out, int max)
{
    int i, j, k, count = 0;

    for (i = 0; raw != NULL && out != NULL && i < n; ++i) {
        int found = -1;
        if (raw[i].ssid[0] == '\0') {
            continue;
        }
        for (j = 0; j < count; ++j) {
            if (same(out[j].ssid, raw[i].ssid)) {
                found = j;
                break;
            }
        }
        if (found >= 0) {
            if (raw[i].rssi > out[found].rssi) {
                out[found] = raw[i];
            }
        } else if (count < max) {
            out[count++] = raw[i];
        } else {
            int weakest = 0;                                   /* full: a stronger one replaces the weakest, so the list is the strongest `max` names */
            for (j = 1; j < count; ++j) {
                if (out[j].rssi < out[weakest].rssi) {
                    weakest = j;
                }
            }
            if (raw[i].rssi > out[weakest].rssi) {
                out[weakest] = raw[i];
            }
        }
    }
    for (j = 1; j < count; ++j) {                              /* insertion sort: strongest first, then by name */
        const ew_wifi_ap x = out[j];
        for (k = j - 1; k >= 0 && (out[k].rssi < x.rssi || (out[k].rssi == x.rssi && strncmp(out[k].ssid, x.ssid, EW_WIFI_SSID_MAX) > 0)); --k) {
            out[k + 1] = out[k];
        }
        out[k + 1] = x;
    }
    return count;
}

/* The strongest signal of a name in the scan; 1 (not a dBm: dBm are negative) when it is not there. */
static int seen_rssi(const ew_wifi_ap *scan, int nscan, const char *ssid)
{
    int i, best = 1;
    for (i = 0; i < nscan; ++i) {
        if (same(scan[i].ssid, ssid) && (best == 1 || scan[i].rssi > best)) {
            best = scan[i].rssi;
        }
    }
    return best;
}

int ew_wifi_order(const ew_wifi_ap *scan, int nscan, const ew_wifi_known *known, int nknown, int *out, int max)
{
    int rssi[EW_WIFI_KNOWN_MAX];
    int used[EW_WIFI_KNOWN_MAX] = {0};
    int count = 0, i;

    if (known == NULL || out == NULL || nknown <= 0) {
        return 0;
    }
    if (nknown > EW_WIFI_KNOWN_MAX) {
        nknown = EW_WIFI_KNOWN_MAX;
    }
    for (i = 0; i < nknown; ++i) {
        rssi[i] = nscan >= 0 ? seen_rssi(scan, nscan, known[i].ssid) : 1;
    }
    for (;;) {                                                 /* the seen ones: the strongest left, then the most recent one within the close window */
        int top = 1, pick = -1;
        for (i = 0; i < nknown; ++i) {
            if (!used[i] && rssi[i] != 1 && (top == 1 || rssi[i] > top)) {
                top = rssi[i];
            }
        }
        if (top == 1 || count >= max) {
            break;
        }
        for (i = 0; i < nknown; ++i) {
            if (used[i] || rssi[i] == 1 || rssi[i] < top - EW_WIFI_CLOSE_DB) {
                continue;
            }
            if (pick < 0 || known[i].last_ok > known[pick].last_ok || (known[i].last_ok == known[pick].last_ok && rssi[i] > rssi[pick])) {
                pick = i;
            }
        }
        used[pick] = 1;
        out[count++] = pick;
    }
    for (;;) {                                                 /* then the ones we cannot see: all of them when there is no scan, only the hidden ones otherwise; most recent first */
        int pick = -1;
        for (i = 0; i < nknown; ++i) {
            if (used[i] || (nscan >= 0 && !known[i].hidden)) {
                continue;
            }
            if (pick < 0 || known[i].last_ok > known[pick].last_ok) {
                pick = i;
            }
        }
        if (pick < 0 || count >= max) {
            break;
        }
        used[pick] = 1;
        out[count++] = pick;
    }
    return count;
}
