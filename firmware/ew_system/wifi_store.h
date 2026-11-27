/* The list of known Wi-Fi networks, as a value (portable, pure: no radio, no storage, no clock; the caller owns where the bytes live).
 *
 * One owner per thing. A board's platform layer owns the list: it reads one blob from its non-volatile storage, keeps this structure in RAM, and writes the blob back after a change. The rules for changing
 * the list are here, so that every board (and the rescue image of a board) does exactly the same:
 *   - at most EW_WIFI_KNOWN_MAX networks; a name is in the list once (a second join with the same name replaces the password and moves it to the front of the history);
 *   - when the list is full the network that worked longest ago goes (never one that worked more recently than another; unknown times, 0, are the oldest);
 *   - forgetting removes the name and its password;
 *   - the blob carries a version and a checksum: a blob that does not decode is "unreadable" (the caller then falls back to the build-time network, see ew_wifi_list_seed), a blob that decodes to an
 *     empty list is an owner's choice (every network was forgotten) and stays empty.
 * The passwords live in this structure and in the blob, nowhere else: ew_wifi_list_view gives the system layer the names and the times only.
 *
 * The build-time network (the name and password a firmware image was built with) is only a seed: ew_wifi_list_seed puts it in the list once, when the storage has never held a list (no blob yet). The caller then writes
 * the blob, and from that moment the build values are not read any more (the blob exists, even when it holds nothing). A rescue image reads the same blob; it uses the build values only when the blob is unreadable. */
#ifndef EW_WIFI_STORE_H
#define EW_WIFI_STORE_H

#include <stddef.h>
#include <stdint.h>

#include "wifi_select.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char ssid[EW_WIFI_SSID_MAX + 1];
    char password[EW_WIFI_PASSWORD_MAX + 1];     /* "" = an open network */
    int64_t last_ok;                             /* Unix seconds of the last success; 0 = unknown */
    uint8_t hidden;
} ew_wifi_entry;

typedef struct {
    ew_wifi_entry e[EW_WIFI_KNOWN_MAX];
    int n;
} ew_wifi_list;

/* Largest blob ew_wifi_list_encode writes. */
#define EW_WIFI_BLOB_MAX (8 + EW_WIFI_KNOWN_MAX * (2 + EW_WIFI_SSID_MAX + EW_WIFI_PASSWORD_MAX + 10))

void ew_wifi_list_init(ew_wifi_list *l);
/* The index of a name, or -1. */
int ew_wifi_list_find(const ew_wifi_list *l, const char *ssid);
/* Remember a network that worked (or one that is being added). now = Unix seconds (0 = the clock is not set). A known name gets the new password, time and hidden flag; a new name is added, and when the
 * list is full the one that worked longest ago goes. Returns 0, or -1 for a name or password that does not fit (a name of 1 to 32 bytes, a password of 0 to 63 characters). */
int ew_wifi_list_put(ew_wifi_list *l, const char *ssid, const char *password, int hidden, int64_t now);
/* A known network connected again: its time becomes `now`. Returns 0, or -1 when the name is not in the list. */
int ew_wifi_list_touch(ew_wifi_list *l, const char *ssid, int64_t now);
/* Forget a name. Returns 0, or -1 when it was not in the list. */
int ew_wifi_list_remove(ew_wifi_list *l, const char *ssid);
/* The names and times only, most recent success first (the order the system layer shows and the board uses for "no scan"): never the passwords. Returns how many were written (at most max). */
int ew_wifi_list_view(const ew_wifi_list *l, ew_wifi_known *out, int max);
/* The first boot after a firmware that had no list: put the build-time network in. Does nothing when the build values are empty. Call it only when there is no blob yet; returns 0 when something was added. */
int ew_wifi_list_seed(ew_wifi_list *l, const char *ssid, const char *password);

/* The blob: version byte, count, the entries, and a 32-bit checksum of everything before it. Returns the size written, or 0 when cap is too small. */
size_t ew_wifi_list_encode(const ew_wifi_list *l, uint8_t *out, size_t cap);
/* Returns 0 and fills l, or -1 when the blob is not a list this code wrote (wrong version, wrong checksum, cut short): the caller treats the storage as unreadable. l is left empty in that case. */
int ew_wifi_list_decode(ew_wifi_list *l, const uint8_t *blob, size_t n);

/* The access point that worked last: where to knock first (0-3).
 *
 * A window that scans every channel spends about 2.4 s of radio on it before it even starts to join (measured on the device: scan 2.4 s, join to 4.9 s, IP 5.5 to 6.6 s). The platform remembers the access point that
 * gave the last IP (its network name, channel and BSSID) and joins it directly; only when that fails does it scan. The memory is a value of its own, in a storage key of its own: the list's blob is not touched
 * (the factory rescue image reads it and is never updated over the air), and it holds no password (the password is the list's). Rules:
 *   - it is for a network the list still knows (forgetting a network ends the shortcut with it);
 *   - a direct attempt that fails is forgotten at once (ew_wifi_last_clear): the scan that follows finds the network wherever it is now, and the next success is remembered (an access point that was changed or
 *     moved costs one short attempt, once);
 *   - a memory that does not decode is nothing remembered, never an error: the window scans. */
typedef struct {
    char ssid[EW_WIFI_SSID_MAX + 1];             /* "" = nothing remembered */
    uint8_t channel;                              /* 1..14; 0 = nothing remembered */
    uint8_t bssid[6];
} ew_wifi_last;

/* Largest blob ew_wifi_last_encode writes. */
#define EW_WIFI_LAST_BLOB_MAX (3 + 6 + EW_WIFI_SSID_MAX + 4)

void ew_wifi_last_clear(ew_wifi_last *a);
/* Remember an access point that gave an IP. Returns 0, or -1 (and nothing changes) for an empty or too long name, a channel outside 1..14, or an address that is all zero or all ones. */
int ew_wifi_last_set(ew_wifi_last *a, const char *ssid, int channel, const uint8_t *bssid);
/* 1: join this access point directly (something is remembered and its network is still in the list); 0: scan. */
int ew_wifi_last_direct(const ew_wifi_last *a, const ew_wifi_list *l);
/* The blob: version byte, channel, BSSID, name length, name, and a 32-bit checksum of everything before it. Returns the size written; 0 when nothing is remembered (the caller erases the key) or cap is too small. */
size_t ew_wifi_last_encode(const ew_wifi_last *a, uint8_t *out, size_t cap);
/* Returns 0 and fills a, or -1 when the blob is not one this code wrote: a is cleared (nothing remembered). */
int ew_wifi_last_decode(ew_wifi_last *a, const uint8_t *blob, size_t n);

#ifdef __cplusplus
}
#endif
#endif
