#ifndef SOLO_PRIV_H
#define SOLO_PRIV_H
/* Shared by ew_solo.c (the app) and solo_pkg.c (where installed apps are kept, and sys.install). The rules of packages and messages are the system layer's own files: app_package.c, app_msg.c, ew_cbor.c, raster_text.c. */
#include "ew_solo.h"
#include "ew_sys_priv.h"
#include "rt_core.h"

#define SOLO_HANDLES 12
#define SOLO_SUBS 16
#define SOLO_PENDING 8
#define SOLO_EVENTS 8
#define SOLO_CHUNK_MAX (NODE_RPC_MAX > 4608 ? 4096u : NODE_RPC_MAX - 512u)

/* The first sector of a half: what is in it. The files follow from the second sector on. */
typedef struct {
    uint32_t magic, seq, nfiles, bytes;
    char id[EW_APP_ID_MAX], rev[EW_INST_REV_MAX], version[24];
    uint8_t perms[EW_PERM_COUNT];            /* what the owner chose when installing (EW_PERM_AUTO, ASK, DENY) */
    struct { char path[EW_INST_PATH_MAX]; uint32_t off, size; } f[EW_INST_MAX_FILES];     /* off: from the start of the half */
    uint8_t sum[32];                         /* sha256 of everything above */
} pkg_head;

typedef struct { int64_t id; int handle; char method[40]; uint8_t *args; size_t len; int bad; } solo_call;     /* bad: there was no memory for the arguments */
typedef struct { const node_cap_desc *cap; const char *name; uint8_t len, val[40]; } solo_event;
typedef struct { uint8_t type; int8_t a, b; int16_t x, y; uint32_t t; } solo_input;

struct ew_solo {
    ew_solo_cfg c;
    node *n;
    node_platform plat;                      /* as it was before ew_solo_attach: the store, the clock, the log, the lock, the original inputs */

    /* the app (the app's task only, except where the node's lock is named) */
    rt *rt;                                  /* written under the lock: another task may ask it to stop its turn */
    ew_app_def *def;
    const ew_app_pkg *built;                 /* the running app is this one ... */
    const pkg_head *head;                    /* ... or the one in this half of the flash */
    const node_cap_desc *h[SOLO_HANDLES];    /* a capability of the board, or this host's own (raster.text) */
    unsigned nh;
    uint8_t first[EW_MAX_NEEDS], count[EW_MAX_NEEDS];
    struct { uint8_t handle; char name[16]; } sub[SOLO_SUBS];
    unsigned nsub;
    solo_call pend[SOLO_PENDING];
    unsigned npend;
    uint8_t *store;                          /* the CBOR map of weave.store, exactly as large as it is */
    size_t store_len;
    int store_dirty, store_failed;           /* store_failed: the last try to save it did not work, at store_failed_at */
    uint32_t store_failed_at;
    char fail[160];
    int fail_mem, fail_turn;                 /* the error was the memory limit; the instruction limit */
    uint32_t stopped_at, sampled_at;
    int sample_due;

    /* shared with the node's task, under the lock (the platform's, the one node_core uses) */
    ew_solo_info info;
    char built_id[EW_APP_ID_MAX], built_ver[24];   /* the app in the firmware */
    solo_event ev[SOLO_EVENTS];
    unsigned ev_n;
    solo_input in[SOLO_EVENTS];
    unsigned in_n;
    int want_start, op;                      /* op: OP_REMOVE or OP_ROLLBACK, done by the app's task because the running app reads from the flash */
    ew_inst *inst;                           /* a package on its way (allocated by begin); NULL = none */
    size_t erased;                           /* of the half that is being written */
    uint8_t res_state;                       /* the last action, for `status` */
    char res_op[10], res_id[EW_APP_ID_MAX], res_err[128];
    uint32_t res_total;
};

void solo_lock(ew_solo *s);
void solo_unlock(ew_solo *s);
void *solo_alloc(ew_solo *s, size_t n);
void solo_free(ew_solo *s, void *p);
void solo_logf(ew_solo *s, const char *fmt, ...);
uint32_t solo_now(ew_solo *s);
ew_app_def *solo_manifest(ew_solo *s, const uint8_t *blob, size_t len, char *why, size_t cap);
/* 0 = this device has what the app needs, and the memory it declares; -1: why = what is missing, in one sentence. Reads only what does not change: any task. */
int solo_fits(const ew_solo *s, const ew_app_def *d, char *why, size_t cap);

/* solo_pkg.c */
const pkg_head *solo_pkg_current(const ew_solo *s, int *half);               /* the installed app, NULL = none */
const uint8_t *solo_pkg_file(const ew_solo *s, const pkg_head *h, const char *path, size_t *len);
int solo_pkg_call(ew_solo *s, const char *method, const uint8_t *args, size_t n, uint8_t *out, size_t cap, size_t *out_len);
void solo_pkg_op(ew_solo *s, int op);                                        /* the app's task, with no app running */
int solo_pkg_busy(ew_solo *s);                                               /* a package is on its way (one that stopped coming is dropped here) */
#endif
