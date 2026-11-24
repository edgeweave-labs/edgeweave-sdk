/* The 24-hour power ledger (portable, pure: no clock, no storage, no locks; the caller passes the time and the bytes).
 *
 * One owner per thing. The power record (node_power_record, what `woke.power` carries) is the owner of the cumulative counters since boot: the board's power loop writes them, the Hub differences them.
 * This ledger owns exactly one more thing, which the Hub-side difference cannot give a device that is offline: the same record, differenced per hour on the device and kept for 24 hours, so an app on the
 * device can draw the last day without the Hub. It never counts anything itself; every number is a difference of two readings of the record (and of the node core's panel refresh counter).
 *
 * A slot is one UTC hour (epoch / 3600), kept at index hour % 24. A sample is taken at most every 5 minutes by resources.c and lands in the hour of the interval that just ended. Cumulative counters
 * restart at 0 at every boot, so a counter that went down means "rebooted": the whole new value is the delta (the ledger starts without a baseline after a load for the same reason).
 *
 * Persistence: ew_plog_save/ew_plog_load are a fixed little-endian layout with a version and a checksum, at most 1 KB (EW_KV_MAX); resources.c writes it once an hour, at the hour change. A power loss loses
 * at most the hour being filled; a damaged or foreign record is ignored (the ledger starts empty). */
#ifndef EW_POWERLOG_H
#define EW_POWERLOG_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EW_PLOG_HOURS 24u
#define EW_PLOG_SAMPLE_S 300u       /* a sample at most every 5 minutes */
#define EW_PLOG_BLOB_MAX 1000u      /* ew_plog_save never writes more than this (the platform's value limit is 1024) */

/* The cumulative readings of one sample (all since boot). */
typedef struct {
    uint32_t awake_ms[4];           /* T0 clock, T1 sync, T2 user, T3 maintenance */
    uint32_t asleep_ms;
    uint32_t wakes;
    uint32_t wifi_ms;
    uint32_t refreshes;             /* panel refreshes (the node core's counter) */
} ew_plog_counters;

typedef struct {
    uint32_t hour;                  /* epoch / 3600; 0 = empty */
    uint32_t awake_ms[4];
    uint32_t asleep_ms;
    uint32_t wifi_ms;
    uint16_t wakes;
    uint16_t refreshes;
    int8_t pct;                     /* the last reading in this hour; -1 unknown */
    uint8_t vbus;                   /* on external power at any reading in this hour */
} ew_plog_slot;

typedef struct {
    ew_plog_slot slot[EW_PLOG_HOURS];
    ew_plog_counters prev;          /* the readings at the last sample of this boot */
    uint8_t have_prev;
} ew_plog;

/* What the capability reports (sys.status.power). */
typedef struct {
    int battery;                    /* the live percentage that was passed in (-1 unknown) */
    int vbus;                       /* the live external power flag that was passed in (-1 unknown) */
    int drain_x10;                  /* -1 when there are fewer than 2 usable hour pairs */
    int remain_h;                   /* -1 when it cannot be told */
    int asleep_pct;                 /* -1 when there is no record */
    unsigned hours;                 /* slots with a record in the last 24 hours */
    int curve[EW_PLOG_HOURS];       /* oldest first, the last is the current hour; -1 no data */
    uint32_t awake_s[4];
    uint32_t asleep_s;
    uint32_t wakes;
    uint32_t refreshes;
    uint32_t wifi_s;
} ew_plog_view;

void ew_plog_init(ew_plog *l);
/* One sample: epoch_s is a time inside the interval that just ended (the caller passes the second before the bucket it is in); returns 1 when this sample is the first one of an hour the ledger had no record of
 * (the caller saves). pct -1 unknown; vbus -1 unknown. */
int ew_plog_sample(ew_plog *l, int64_t epoch_s, const ew_plog_counters *c, int pct, int vbus);
/* The view for the 24 hours that end with the hour of now_epoch_s. battery/vbus are the live readings. */
void ew_plog_view_get(const ew_plog *l, int64_t now_epoch_s, int battery, int vbus, ew_plog_view *out);
/* Persistence: save returns the byte count (0 when cap is too small); load returns 0 and replaces the ledger, or -1 (damaged, wrong version) and leaves it empty. */
size_t ew_plog_save(const ew_plog *l, uint8_t *buf, size_t cap);
int ew_plog_load(ew_plog *l, const uint8_t *buf, size_t n);

#ifdef __cplusplus
}
#endif
#endif
