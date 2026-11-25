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
 * at most the hour being filled; a damaged or foreign record is ignored (the ledger starts empty).
 *
 * Charge per owner (APP-POWER). The same ledger, the same hour slots, keeps one more thing: the charge the battery gave out in each hour, split by who was in front when it was drawn
 * (an app id, or "the system": the lock screen clock, sync windows, sleep, the system's own screens). The caller (resources.c) integrates the platform's discharge current over time and
 * books each interval with ew_plog_charge; the ledger only adds and keeps. A slot that is reused for a new hour clears its charge columns with the rest of the slot, so the 24-hour share of an owner is the
 * sum of its column over the slots that belong to the last 24 hours. Charge is counted in microcoulombs (mA x ms). An interval while external power hides the discharge current is booked with an estimate
 * (the ledger's own moving average of the discharge current it did measure, one per class: awake or locked) and marked, so a share can say it is an estimate.
 * Persistence of the charge is a second record of the same ledger (ew_plog_owners_save/load, version, checksum, at most 1000 bytes): the owners are 12 apps and the system, an hour of an owner is
 * 15 bits of 65536 uC (1.07e9 uC an hour is 300 mA on average) and one bit for "mostly estimated"; it is written together with the hour record. Shares are only ever percentages: the capacity of the
 * battery is not a number this file knows. */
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
#define EW_PLOG_APPS 12u            /* distinct apps that can hold charge in the 24 hours (the system is one more entry; the least used one is folded into the system when a 13th shows up) */
#define EW_PLOG_ID_MAX 28u          /* the length of an app id with its terminator (EW_APP_ID_MAX of the system layer) */
#define EW_PLOG_CLASSES 2u          /* the two states the estimate is kept for: 0 awake and unlocked, 1 locked (sleeping most of the time) */
#define EW_PLOG_TAU_MS 600000u      /* the moving average of the measured discharge current: time constant 10 minutes */
#define EW_PLOG_QUANT_UC 65536u     /* the saved charge of an owner-hour is a multiple of this */
#define EW_PLOG_SHARES_MAX 64u      /* ew_plog_shares lists at most this many apps */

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

/* One owner's charge, per hour slot (the same index as ew_plog.slot). id "" is the unused entry of the apps; the system's entry has no id. */
typedef struct {
    char id[EW_PLOG_ID_MAX];
    uint32_t uc[EW_PLOG_HOURS];     /* the charge drawn while this owner was in front, microcoulombs */
    uint32_t est[EW_PLOG_HOURS];    /* the part of it that was estimated (external power hid the current) */
} ew_plog_owner;

typedef struct {
    ew_plog_slot slot[EW_PLOG_HOURS];
    ew_plog_counters prev;          /* the readings at the last sample of this boot */
    uint8_t have_prev;
    ew_plog_owner sys;              /* the system: lock screen, sleep, sync windows, the system's own screens */
    ew_plog_owner app[EW_PLOG_APPS];
    uint16_t ema16[EW_PLOG_CLASSES];    /* the measured discharge current per class, in 1/16 mA (for the estimate under external power); 0 with have_ema clear = never measured */
    uint8_t have_ema;               /* bit per class */
} ew_plog;

/* The share of one owner in the last 24 hours. pct is 0..100 (-1 = nothing recorded), est = more than half of that owner's charge was estimated. */
typedef struct {
    int pct;
    int est;
} ew_plog_share;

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

/* ---- charge per owner */
/* Book `uc` microcoulombs to the owner `id` (NULL or "" = the system) in the hour of epoch_s; est != 0 when the amount was estimated. Returns 1 when this call started an hour the ledger had no record of
 * (the caller saves, like ew_plog_sample). An id that does not fit an entry counts for the system. */
int ew_plog_charge(ew_plog *l, int64_t epoch_s, const char *id, uint32_t uc, int est);
/* A measured discharge current (mA >= 0) that lasted dt_ms, for the class: it moves the average the estimate uses. */
void ew_plog_ema_note(ew_plog *l, unsigned cls, int ma, uint32_t dt_ms);
/* The average discharge current of the class in 1/16 mA; 0 = never measured (no estimate can be made). */
unsigned ew_plog_ema_get16(const ew_plog *l, unsigned cls);
/* The shares of the last 24 hours (the hour of now_epoch_s is the last): ids[0..n) are the apps the caller lists; out[i] is the share of ids[i], *sys everything else (the system, apps that are not listed any
 * more, the entries that were folded). The percentages are whole numbers that add up to exactly 100 (largest remainder). Returns the total charge in microcoulombs, 0 when nothing is recorded (every pct -1). */
uint64_t ew_plog_shares(const ew_plog *l, int64_t now_epoch_s, const char *const *ids, unsigned n, ew_plog_share *out, ew_plog_share *sys);
/* The second record of the ledger: the owners' charge and the averages. Same contract as save/load (0 = loaded, -1 = damaged or foreign and the charge is left empty). */
size_t ew_plog_owners_save(const ew_plog *l, uint8_t *buf, size_t cap);
int ew_plog_owners_load(ew_plog *l, const uint8_t *buf, size_t n);

#ifdef __cplusplus
}
#endif
#endif
