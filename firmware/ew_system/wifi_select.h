/* Which Wi-Fi network to join (portable, pure: no radio, no clock, no state of its own).
 *
 * One owner per thing. The platform layer of a board owns the list of known networks (names, passwords, when each last worked) and the radio; this file owns the two rules that turn a scan into a
 * decision, so that the board layer (which connects at boot and after a drop) and the system layer (which shows the list to the owner) never disagree:
 *   - ew_wifi_scan_merge: a scan lists one entry per access point; the owner sees one line per name, the strongest one, strongest first.
 *   - ew_wifi_order: which known networks to try, and in which order. By signal, strongest first; but among the networks within EW_WIFI_CLOSE_DB of the strongest one that is left, the one that worked
 *     most recently goes first (two equally good signals: take the one that is known to work, not the one that happens to be louder by 3 dB). Known networks that are hidden cannot be seen in a scan:
 *     they are tried last, most recent first. Without a scan result at all (the scan failed) every known network is tried, most recent first. The caller tries them in this order and, when all fail,
 *     backs off at its own pace (the existing reconnect rhythm); nothing here waits.
 * The passwords never come into this file: it only sees names, signal strengths and times. */
#ifndef EW_WIFI_SELECT_H
#define EW_WIFI_SELECT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EW_WIFI_SSID_MAX 32          /* bytes of a network name (IEEE 802.11) */
#define EW_WIFI_PASSWORD_MAX 63      /* characters of a WPA passphrase */
#define EW_WIFI_KNOWN_MAX 8          /* known networks the platform keeps */
#define EW_WIFI_CLOSE_DB 10          /* signals within this many dB of the strongest one count as equally good */
#define EW_WIFI_SCAN_MAX 32          /* raw scan entries kept from one scan (the same name can be there several times: one per access point; the merged list has one entry per name) */

/* One scan entry (a platform may report the same name several times, once per access point). */
typedef struct {
    char ssid[EW_WIFI_SSID_MAX + 1];
    int rssi;                        /* dBm, negative; closer to 0 is stronger */
    int secure;                      /* needs a password */
} ew_wifi_ap;

/* One known network (no password: that never leaves the platform). */
typedef struct {
    char ssid[EW_WIFI_SSID_MAX + 1];
    int64_t last_ok;                 /* Unix seconds of the last successful connection; 0 = unknown (the clock was not set) */
    int hidden;                      /* joined as a hidden network: it does not appear in a scan */
} ew_wifi_known;

/* The merged list of a raw scan: entries without a name are dropped, the same name is one entry (the strongest, with its `secure`), sorted strongest first (equal strength: by name, so the order is stable).
 * Returns the number written to out (at most max). */
int ew_wifi_scan_merge(const ew_wifi_ap *raw, int n, ew_wifi_ap *out, int max);

/* The order in which to try the known networks: indices into known[] written to out (at most max, never more than nknown). scan is the merged list of a scan (nscan >= 0), or nscan < 0 when there
 * is no scan result. Returns the number of indices written. */
int ew_wifi_order(const ew_wifi_ap *scan, int nscan, const ew_wifi_known *known, int nknown, int *out, int max);

#ifdef __cplusplus
}
#endif
#endif
