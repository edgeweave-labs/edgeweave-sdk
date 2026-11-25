/* System resources for apps, read only (the resource manager is an ordinary app; docs/reference/app-api.md, "Resources").
 *
 * One owner per thing. Nothing here is a second copy of a number that someone else owns:
 *   - the power record is the board's (power_main.cpp writes it, woke.power sends it); powerlog.c keeps its per-hour difference for 24 hours, because that is the one thing a device that is offline cannot get from the Hub;
 *   - the panel refresh count is the node core's (node_last_present().seq);
 *   - the list of apps is appcat.c's, the per-app store is store.c's, the 24-hour boot count is prov_settings.c's (its ring), the heap numbers are the platform's (ew_status);
 *   - what this file owns is only what nobody measured before: how many bytes an app and its weave.store take, how full each storage is, and the highest Lua memory an app reached since boot. They are measured, not
 *     counted along the way, and cached.
 *
 * Power per app (APP-POWER) is the one thing this file counts itself, because nobody else can: who was in front when the battery gave out its charge. The platform gives the discharge current of the battery
 * (ew_sysplat.discharge_ma); the ui task reads it once a second while the device is unlocked and once per wake while it is locked, and books the charge since the previous reading (current x time) to the owner
 * that was in front then: an app (a visible one), or the system (the lock screen, sleep, sync windows, the system's own screens). The books are the 24-hour ledger (powerlog.c), not a second table. Under external
 * power the platform has no discharge current to give: the interval is booked with the ledger's own average of what it did measure, marked as an estimate.
 *
 * Measuring never happens inside an app's call and never on the lock screen. An app's call reads the cache and, when the cache is stale (never measured, dirty, older than 10 minutes), asks for a new measurement
 * (ew_res_want). The measurement is a small state machine that ew_system_step advances by one unit per round when nothing else is waiting: one storage's space, then one app (a directory walk of at most
 * 24 entries per level, plus one read of its weave.store). The ui task is therefore never held for more than one unit (a few directory reads), and a device that is locked does no measuring at all.
 * Memory: the cache is part of struct ew_system (PSRAM on the device, 40 apps x 48 bytes + 24 hour slots x 36 bytes); the only temporary is one EW_STORE_MAX buffer in PSRAM during a measurement. */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

#define RES_TTL_MS 600000u               /* a measurement is good for 10 minutes unless something said it is dirty */
#define PLOG_KEY "power.hist"
#define POWER_KEY "power.apps"           /* the charge per owner: the second record of the ledger (powerlog.c), written together with PLOG_KEY */
#define PW_PERIOD_MS 1000u               /* a reading of the discharge current at most this often while awake */
#define PW_SLEEP_SLACK_MS 1500u          /* the wall clock says more time went by than the monotonic clock: a sleep that the monotonic clock did not count */
#define PW_GAP_MAX_MS (9u * 3600u * 1000u)   /* the longest interval that is one stretch of sleep (the deep sleep rule is 8 hours); a longer gap is a clock that was set, not time */
#define PW_SHARE_TTL_MS 2000u            /* the shares an app reads are computed at most this often, so two calls in a row agree */
#define PW_MAX_MA 2000                   /* a reading above this is not a battery current */

typedef char ew_plog_id_fits_the_app_id[EW_PLOG_ID_MAX == EW_APP_ID_MAX ? 1 : -1];
#define WALK_ENTRIES 24
#define WALK_DEPTH 3

/* ---- 24-hour power ledger: sampling and persistence */

void ew_res_start(ew_system *s)
{
    uint8_t buf[EW_KV_MAX];
    size_t n = 0;

    ew_plog_init(&s->res.plog);
    if (s->p.kv_get != NULL && s->p.kv_get(s->p.ctx, PLOG_KEY, buf, sizeof(buf), &n) == 0) {
        if (ew_plog_load(&s->res.plog, buf, n) == 0 && s->p.kv_get(s->p.ctx, POWER_KEY, buf, sizeof(buf), &n) == 0) {      /* damaged or foreign: starts empty */
            (void)ew_plog_owners_load(&s->res.plog, buf, n);
        }
    }
}

static void plog_save(ew_system *s)
{
    uint8_t buf[EW_PLOG_BLOB_MAX + 16u];
    size_t n = ew_plog_save(&s->res.plog, buf, sizeof(buf));

    if (n > 0 && s->p.kv_put != NULL && s->p.kv_put(s->p.ctx, PLOG_KEY, buf, n) != 0) {
        ew_logf(s, "power history: could not save it");
    }
    n = ew_plog_owners_save(&s->res.plog, buf, sizeof(buf));
    if (n > 0 && s->p.kv_put != NULL && s->p.kv_put(s->p.ctx, POWER_KEY, buf, n) != 0) {
        ew_logf(s, "power per app: could not save it");
    }
}

/* ---- power per app: who was in front, and the charge since the last reading */

/* The owner of the charge drawn now: the visible app in front, else the system (the lock screen, a hidden system screen such as home or the update page, a remote screen). */
static const char *pw_owner(const ew_system *s)
{
    if (!s->standby && s->fg_kind == EW_FG_APP && s->fg_def != NULL && !s->fg_def->hidden) {
        return s->fg_def->id;
    }
    return "";
}

/* The length of the interval since the previous reading. The monotonic clock is exact while awake; a light sleep may not be counted by it (it is not known whether the chip's timer runs in light sleep:
 * the same insurance as the standby time of the power loop), so when the wall clock saw clearly more time than it did, the wall clock's is taken. A wall clock that jumped (more than a day) is not time. */
static uint32_t pw_interval_ms(const ew_system *s, uint32_t now, int64_t epoch)
{
    const uint32_t mono = now - s->res.pw.at_ms;
    const int64_t wall = (epoch - s->res.pw.epoch) * 1000;

    if (wall > (int64_t)mono + PW_SLEEP_SLACK_MS && wall <= (int64_t)PW_GAP_MAX_MS) {
        return (uint32_t)wall;
    }
    return mono;
}

/* One reading, called at the end of every step: books the interval that ended now to the owner that was in front during it, then remembers who is in front now. */
void ew_res_power_note(ew_system *s, uint32_t now)
{
    ew_res_pw *pw = &s->res.pw;
    const char *owner;
    unsigned cls;
    int64_t epoch = 0;
    int changed, ma = 0, rc;

    if (s->p.discharge_ma == NULL) {
        return;
    }
    owner = pw_owner(s);
    cls = s->standby ? 1u : 0u;
    changed = pw->have && (strcmp(owner, pw->owner) != 0 || cls != pw->cls);
    if (pw->armed && !changed && (uint32_t)(now - pw->at_ms) < PW_PERIOD_MS) {
        return;
    }
    pw->armed = 1;
    if (s->p.epoch == NULL || s->p.epoch(s->p.ctx, &epoch) != 0 || epoch <= 0) {
        pw->have = 0;                                        /* no trusted clock: no hour to book into */
        pw->at_ms = now;
        return;
    }
    rc = s->p.discharge_ma(s->p.ctx, &ma);
    if (pw->have) {
        const uint32_t dt = pw_interval_ms(s, now, epoch);
        int est = 0;
        int use = -1;

        if (rc == 0 && ma >= 0 && ma <= PW_MAX_MA) {
            use = ma;
            ew_plog_ema_note(&s->res.plog, pw->cls, ma, dt);
        } else if (ew_plog_ema_get16(&s->res.plog, pw->cls) > 0u) {
            use = (int)((ew_plog_ema_get16(&s->res.plog, pw->cls) + 8u) / 16u);      /* external power (or no reading): what this state drew when the battery was the only supply */
            est = 1;
        }
        if (use >= 0 && dt > 0u) {
            const uint64_t uc = (uint64_t)use * dt;

            if (ew_plog_charge(&s->res.plog, epoch, pw->owner, uc > 0xffffffffu ? 0xffffffffu : (uint32_t)uc, est)) {
                plog_save(s);                                /* a new hour began: the one before it is complete */
            }
        }
    }
    pw->have = 1;
    pw->at_ms = now;
    pw->epoch = epoch;
    pw->cls = (uint8_t)cls;
    snprintf(pw->owner, sizeof(pw->owner), "%s", owner);
}

int ew_res_power_wait_ms(const ew_system *s)
{
    const ew_res_pw *pw = &s->res.pw;
    int32_t d;

    if (s->p.discharge_ma == NULL || s->standby) {
        return -1;
    }
    if (!pw->armed) {
        return 0;
    }
    d = (int32_t)(pw->at_ms + PW_PERIOD_MS - s->p.now_ms(s->p.ctx));
    return d < 0 ? 0 : (int)d;
}

/* The shares of the 24-hour ledger (computed at most every 2 seconds, so an app that asks twice gets one answer). */
static void pw_shares(ew_system *s)
{
    ew_res_pw *pw = &s->res.pw;
    const uint32_t now = s->p.now_ms(s->p.ctx);
    int64_t epoch = 0;

    if (!pw->share_ok || (uint32_t)(now - pw->share_at) >= PW_SHARE_TTL_MS) {
        const char *ids[EW_MAX_APPS];
        unsigned i, n = ew_app_count(s);

        if (s->p.epoch == NULL || s->p.epoch(s->p.ctx, &epoch) != 0) {
            epoch = 0;
        }
        for (i = 0; i < n && i < EW_MAX_APPS; ++i) {
            ids[i] = ew_app_at(s, i)->id;
        }
        (void)ew_plog_shares(&s->res.plog, epoch, ids, n < EW_MAX_APPS ? n : EW_MAX_APPS, pw->share, &pw->share_sys);
        pw->share_ok = 1;
        pw->share_at = now;
    }
}

/* The share of the catalog entry i; NULL when nothing is recorded. */
const ew_plog_share *ew_res_power_share(ew_system *s, unsigned catalog_index)
{
    if (s->p.discharge_ma == NULL || catalog_index >= ew_app_count(s) || catalog_index >= EW_MAX_APPS) {
        return NULL;
    }
    pw_shares(s);
    return s->res.pw.share[catalog_index].pct >= 0 ? &s->res.pw.share[catalog_index] : NULL;
}

/* The system's share (everything that is not a listed app); NULL when nothing is recorded. */
const ew_plog_share *ew_res_power_system(ew_system *s)
{
    if (s->p.discharge_ma == NULL) {
        return NULL;
    }
    pw_shares(s);
    return s->res.pw.share_sys.pct >= 0 ? &s->res.pw.share_sys : NULL;
}

/* At most one sample per 5 minutes of the real clock. No trusted time, no record (the hour of a sample is its only key). The interval that just ended belongs to the hour of the second before the bucket we are in. */
static void plog_sample(ew_system *s)
{
    int64_t epoch;
    int64_t bucket;
    node_power_record pw;
    node_present_stat ps;
    ew_plog_counters c;
    unsigned i;

    if (s->p.power == NULL || s->p.epoch == NULL || s->p.epoch(s->p.ctx, &epoch) != 0 || epoch <= 0) {
        return;
    }
    bucket = epoch / EW_PLOG_SAMPLE_S;
    if (bucket == s->res.bucket) {
        return;
    }
    s->res.bucket = bucket;
    memset(&pw, 0, sizeof(pw));
    if (s->p.power(s->p.ctx, &pw) != 0) {
        return;
    }
    node_last_present(s->node, &ps);
    for (i = 0; i < 4; ++i) {
        c.awake_ms[i] = pw.awake_ms[i];
    }
    c.asleep_ms = pw.asleep_ms;
    c.wakes = pw.wakes;
    c.wifi_ms = pw.wifi_ms;
    c.refreshes = ps.seq;
    if (ew_plog_sample(&s->res.plog, bucket * (int64_t)EW_PLOG_SAMPLE_S - 1, &c, pw.pct, pw.vbus)) {
        plog_save(s);                    /* a new hour began: the one before it is complete */
    }
}

/* ---- measuring */

typedef struct {
    char name[EW_INST_PATH_MAX];
    uint8_t dir;
} walk_ent;

typedef struct {
    walk_ent e[WALK_ENTRIES];
    unsigned n;
} walk_list;

static int walk_collect(void *user, const char *name, int is_dir)
{
    walk_list *l = (walk_list *)user;

    if (l->n < WALK_ENTRIES && strlen(name) < sizeof(l->e[0].name)) {
        snprintf(l->e[l->n].name, sizeof(l->e[0].name), "%s", name);
        l->e[l->n].dir = is_dir != 0;
        ++l->n;
    }
    return l->n >= WALK_ENTRIES;
}

/* Sum of the file sizes under dir (relative to the storage root); a package has at most 16 files, a few folders deep. */
static uint32_t walk_bytes(const ew_fs *fs, const char *dir, int depth)
{
    walk_list l;
    uint32_t total = 0;
    unsigned i;

    l.n = 0;
    if (fs->list == NULL || fs->stat == NULL || fs->list(fs->ctx, dir, walk_collect, &l) != 0) {
        return 0;
    }
    for (i = 0; i < l.n; ++i) {
        char path[EW_INST_PATH_MAX * 2u + 32u];
        int is_dir = 0;
        size_t len = 0;

        if (snprintf(path, sizeof(path), "%s/%s", dir, l.e[i].name) >= (int)sizeof(path)) {
            continue;
        }
        if (l.e[i].dir) {
            if (depth < WALK_DEPTH) {
                total += walk_bytes(fs, path, depth + 1);
            }
        } else if (fs->stat(fs->ctx, path, &is_dir, &len) == 0) {
            total += (uint32_t)len;
        }
    }
    return total;
}

static ew_res_app *res_app(ew_system *s, const char *id, int create)
{
    unsigned i;

    for (i = 0; i < s->res.napps; ++i) {
        if (strcmp(s->res.app[i].id, id) == 0) {
            return &s->res.app[i];
        }
    }
    if (!create || s->res.napps >= EW_MAX_APPS || strlen(id) >= sizeof(s->res.app[0].id)) {
        return NULL;
    }
    memset(&s->res.app[s->res.napps], 0, sizeof(s->res.app[0]));
    snprintf(s->res.app[s->res.napps].id, sizeof(s->res.app[0].id), "%s", id);
    return &s->res.app[s->res.napps++];
}

static void measure_app(ew_system *s, const ew_app_def *d)
{
    ew_res_app *a = res_app(s, d->id, 1);
    const ew_fs *fs = d->src == EW_SRC_BUILTIN || d->src > EW_STORE_COUNT ? NULL : s->p.fs[d->src - 1u];
    char key[64];
    size_t n = 0;
    unsigned i;

    if (a == NULL) {
        return;
    }
    a->src = d->src;
    a->bytes = a->prev_bytes = a->data_bytes = 0;
    if (d->src == EW_SRC_BUILTIN) {                          /* the Lua sources compiled into the image (they take flash, not a storage) */
        for (i = 0; i < d->nfiles; ++i) {
            a->bytes += (uint32_t)d->files[i].len;
        }
    } else if (fs != NULL) {
        char dir[EW_APP_ID_MAX + 16u];
        snprintf(dir, sizeof(dir), "apps/%s", d->id);
        a->bytes = walk_bytes(fs, dir, 0);
        if (d->has_prev) {
            snprintf(dir, sizeof(dir), "apps/%s.prev", d->id);
            a->prev_bytes = walk_bytes(fs, dir, 0);
        }
    }
    if (s->p.kv_get != NULL && s->res.tmp != NULL) {         /* weave.store: the same record store.c reads (key store.<id>) */
        snprintf(key, sizeof(key), "store.%s", d->id);
        if (s->p.kv_get(s->p.ctx, key, s->res.tmp, EW_STORE_MAX, &n) == 0) {
            a->data_bytes = (uint32_t)n;
        }
    }
    a->sized = 1;
}

static void scan_finish(ew_system *s)
{
    ew_free(s, s->res.tmp);
    s->res.tmp = NULL;
    s->res.scanning = 0;
    s->res.dirty = 0;
    s->res.scanned_at = s->p.now_ms(s->p.ctx) | 1u;          /* 0 means "never" */
}

static void scan_unit(ew_system *s)
{
    if (s->res.phase == 0) {                                 /* one storage per unit */
        const unsigned i = s->res.idx++;
        const ew_fs *fs = i < EW_STORE_COUNT ? s->p.fs[i] : NULL;

        if (i >= EW_STORE_COUNT) {
            s->res.phase = 1;
            s->res.idx = 0;
            return;
        }
        s->res.store[i].known = 1;
        s->res.store[i].present = fs != NULL && fs->present != NULL && fs->present(fs->ctx);
        s->res.store[i].total_kb = s->res.store[i].used_kb = 0;
        if (s->res.store[i].present && fs->space != NULL) {
            uint32_t total = 0, used = 0;
            if (fs->space(fs->ctx, &total, &used) == 0) {
                s->res.store[i].total_kb = total;
                s->res.store[i].used_kb = used;
            } else {
                s->res.store[i].known = 0;                   /* present but the size cannot be read: no numbers */
            }
        }
        return;
    }
    while (s->res.idx < ew_app_count(s)) {                   /* one app per unit (hidden entries are not reported) */
        const ew_app_def *d = ew_app_at(s, s->res.idx++);
        if (!d->hidden) {
            measure_app(s, d);
            return;
        }
    }
    scan_finish(s);
}

void ew_res_step(ew_system *s, uint32_t now)
{
    (void)now;
    plog_sample(s);
    if (s->res.scanning && !s->standby) {
        scan_unit(s);
    }
}

int ew_res_wait_ms(const ew_system *s)
{
    return s->res.scanning && !s->standby ? 0 : -1;
}

void ew_res_dirty(ew_system *s)
{
    s->res.dirty = 1;
    s->res.pw.share_ok = 0;                                  /* the list of apps the shares are cut by changed */
    if (s->res.scanning) {                                   /* the catalog changed under a measurement: start it over */
        s->res.phase = 0;
        s->res.idx = 0;
    }
}

/* Entries of apps that are no longer in the catalog (removed since) leave the table, so installing and removing different apps never fills it. */
static void prune(ew_system *s)
{
    unsigned i, k = 0;

    for (i = 0; i < s->res.napps; ++i) {
        if (ew_app_find(s, s->res.app[i].id) != NULL) {
            if (k != i) {
                s->res.app[k] = s->res.app[i];
            }
            ++k;
        }
    }
    s->res.napps = k;
}

void ew_res_want(ew_system *s)
{
    const uint32_t now = s->p.now_ms(s->p.ctx);

    if (s->res.scanning) {
        return;
    }
    if (s->res.scanned_at != 0u && !s->res.dirty && (uint32_t)(now - s->res.scanned_at) < RES_TTL_MS) {
        return;
    }
    prune(s);
    s->res.tmp = (uint8_t *)ew_alloc(s, EW_STORE_MAX);       /* NULL is fine: the stores are then measured without weave.store */
    s->res.scanning = 1;
    s->res.phase = 0;
    s->res.idx = 0;
}

int ew_res_ready(const ew_system *s)
{
    return !s->res.scanning && s->res.scanned_at != 0u;
}

void ew_res_app_stopped(ew_system *s, const ew_app_def *def, size_t peak_bytes)
{
    ew_res_app *a = def != NULL ? res_app(s, def->id, 1) : NULL;
    const uint32_t kb = (uint32_t)((peak_bytes + 1023u) / 1024u);

    if (a != NULL && kb > a->peak_kb) {
        a->peak_kb = kb;
    }
}

void ew_res_usage_get(ew_system *s, const ew_app_def *def, ew_res_usage *u)
{
    const ew_res_app *a = res_app(s, def->id, 0);

    memset(u, 0, sizeof(*u));
    if (a != NULL) {
        u->sized = a->sized && a->src == def->src;           /* moved to another storage since: not measured yet */
        u->bytes = a->bytes;
        u->prev_bytes = a->prev_bytes;
        u->data_bytes = a->data_bytes;
        u->peak_kb = a->peak_kb;
    }
    u->has_prev = def->has_prev;
    if (s->fg_def == def && s->rt != NULL) {                 /* the one that runs now: its peak so far counts */
        rt_stats st;
        uint32_t kb;
        rt_stats_get(s->rt, &st);
        kb = (uint32_t)((st.mem_peak + 1023u) / 1024u);
        if (kb > u->peak_kb) {
            u->peak_kb = kb;
        }
    }
}

/* ---- results */

static void put_store(ncbor_w *w, const char *name, int present, int known, uint32_t total, uint32_t used)
{
    const int numbers = present && known;

    ncbor_w_text(w, name);
    ncbor_w_map(w, numbers ? 3 : 1);
    ncbor_w_text(w, "present");
    ncbor_w_bool(w, present);
    if (numbers) {
        ncbor_w_text(w, "total_kb");
        ncbor_w_uint(w, total);
        ncbor_w_text(w, "used_kb");
        ncbor_w_uint(w, used);
    }
}

size_t ew_res_storage(ew_system *s)
{
    ncbor_w w;
    unsigned i;
    int known[EW_STORE_COUNT], present[EW_STORE_COUNT];

    ew_res_want(s);
    for (i = 0; i < EW_STORE_COUNT; ++i) {                   /* a storage that is not measured yet still says whether it is there */
        const ew_fs *fs = s->p.fs[i];
        present[i] = fs != NULL && fs->present != NULL && fs->present(fs->ctx);
        known[i] = s->res.store[i].known && s->res.store[i].present == present[i];
    }
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, 3);
    ncbor_w_text(&w, "ready");
    ncbor_w_bool(&w, ew_res_ready(s));
    put_store(&w, "sd", present[EW_STORE_SD], known[EW_STORE_SD], s->res.store[EW_STORE_SD].total_kb, s->res.store[EW_STORE_SD].used_kb);
    put_store(&w, "internal", present[EW_STORE_INTERNAL], known[EW_STORE_INTERNAL], s->res.store[EW_STORE_INTERNAL].total_kb, s->res.store[EW_STORE_INTERNAL].used_kb);
    return w.overflow ? ew_result_error(s, "too_large") : w.len;
}

size_t ew_res_power(ew_system *s, int battery)
{
    ew_plog_view v;
    node_power_record pw;
    ncbor_w w;
    int64_t epoch = 0;
    int vbus = -1;
    unsigned i;

    if (s->p.power != NULL) {
        memset(&pw, 0, sizeof(pw));
        if (s->p.power(s->p.ctx, &pw) == 0) {
            vbus = pw.vbus;
        }
    }
    if (s->p.epoch == NULL || s->p.epoch(s->p.ctx, &epoch) != 0) {
        epoch = 0;                                           /* no trusted time: the ledger cannot be placed on the clock */
    }
    ew_plog_view_get(&s->res.plog, epoch, battery, vbus, &v);
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    const ew_plog_share *sysp = ew_res_power_system(s);
    ncbor_w_map(&w, 8u + (sysp != NULL ? 2u : 0u) + (v.vbus >= 0 ? 1u : 0u) + (v.drain_x10 >= 0 ? 1u : 0u) + (v.remain_h >= 0 ? 1u : 0u) + (v.asleep_pct >= 0 ? 1u : 0u));
    ncbor_w_text(&w, "battery");
    ncbor_w_int(&w, v.battery);
    if (v.vbus >= 0) {
        ncbor_w_text(&w, "vbus");
        ncbor_w_bool(&w, v.vbus);
    }
    if (v.drain_x10 >= 0) {
        ncbor_w_text(&w, "drain_x10");
        ncbor_w_int(&w, v.drain_x10);
    }
    if (v.remain_h >= 0) {
        ncbor_w_text(&w, "remain_h");
        ncbor_w_int(&w, v.remain_h);
    }
    if (v.asleep_pct >= 0) {
        ncbor_w_text(&w, "asleep_pct");
        ncbor_w_int(&w, v.asleep_pct);
    }
    ncbor_w_text(&w, "hours");
    ncbor_w_uint(&w, v.hours);
    ncbor_w_text(&w, "curve");
    ncbor_w_array(&w, EW_PLOG_HOURS);
    for (i = 0; i < EW_PLOG_HOURS; ++i) {
        ncbor_w_int(&w, v.curve[i]);
    }
    ncbor_w_text(&w, "awake_s");
    ncbor_w_array(&w, 4);
    for (i = 0; i < 4; ++i) {
        ncbor_w_uint(&w, v.awake_s[i]);
    }
    ncbor_w_text(&w, "asleep_s");
    ncbor_w_uint(&w, v.asleep_s);
    ncbor_w_text(&w, "wakes");
    ncbor_w_uint(&w, v.wakes);
    ncbor_w_text(&w, "refreshes");
    ncbor_w_uint(&w, v.refreshes);
    ncbor_w_text(&w, "wifi_s");
    ncbor_w_uint(&w, v.wifi_s);
    if (sysp != NULL) {                                      /* the system's share of the 24-hour charge (the apps' are in sys.apps.list); the same call's numbers add up to 100 with theirs */
        ncbor_w_text(&w, "system_pct");
        ncbor_w_int(&w, sysp->pct);
        ncbor_w_text(&w, "system_est");
        ncbor_w_bool(&w, sysp->est);
    }
    return w.overflow ? ew_result_error(s, "too_large") : w.len;
}
