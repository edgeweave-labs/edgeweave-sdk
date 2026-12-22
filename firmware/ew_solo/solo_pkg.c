/* Where the installed app is kept, and sys.install for the Hub: the same calls, answers and rules as the system layer's (ew_system/install.c), on a piece of flash instead of a file system.
 *
 * The flash is two equal halves. Each has a first sector that says what is in it (pkg_head) and the files after it, each in one piece, so that Lua compiles them straight from the flash. The half with a valid head and the
 * highest number is the app; the other one is the previous version, or free. An install writes the half that is not in use: begin makes it invalid, the files come in, and only when every file has its sha256, the manifest
 * can be read and this device has what the app needs does commit write the head: that single write is the change of version. Whatever is cut short before it leaves the version that runs as it was.
 *
 * One app at a time: another one is refused until this one is removed, so that a mistake at the Hub does not cost the first one its data.
 * sys.install calls come in the node's task under the lock (node_core's ext_call); remove and rollback are done by the app's task, because the app that runs reads the flash. */
#include <stdio.h>
#include <string.h>

#include "solo_priv.h"

#define MAGIC 0x31505745u                    /* "EWP1" */

_Static_assert(sizeof(pkg_head) <= EW_SOLO_SECTOR, "the head of a package does not fit in one sector");

static size_t half_size(const ew_solo *s) { return s->c.flash != NULL ? s->c.flash->size / 2u / EW_SOLO_SECTOR * EW_SOLO_SECTOR : 0u; }
static const pkg_head *head_at(const ew_solo *s, int half) { return (const pkg_head *)(const void *)(s->c.flash->map + (size_t)half * half_size(s)); }

static void head_sum(const pkg_head *h, uint8_t out[32]) { node_sha256_oneshot(h, offsetof(pkg_head, sum), out); }

/* The head of a half when all of it makes sense, NULL otherwise. The flash can hold anything (another firmware's data, half a write), so nothing in it is used before the checksum. */
static const pkg_head *valid(const ew_solo *s, int half)
{
    const pkg_head *h;
    uint8_t sum[32];
    unsigned i;

    if (half_size(s) < 2u * EW_SOLO_SECTOR) {
        return NULL;
    }
    h = head_at(s, half);
    if (h->magic != MAGIC || h->nfiles == 0 || h->nfiles > EW_INST_MAX_FILES) {
        return NULL;
    }
    head_sum(h, sum);
    if (memcmp(sum, h->sum, sizeof(sum)) != 0) {
        return NULL;
    }
    for (i = 0; i < h->nfiles; ++i) {
        if (h->f[i].off > half_size(s) || h->f[i].size > half_size(s) - h->f[i].off) {
            return NULL;
        }
    }
    return h;
}

const pkg_head *solo_pkg_current(const ew_solo *s, int *half)
{
    const pkg_head *a = valid(s, 0), *b = valid(s, 1);
    const int second = b != NULL && (a == NULL || (int32_t)(b->seq - a->seq) > 0);

    if (half != NULL) {
        *half = second;
    }
    return second ? b : a;
}

static const pkg_head *previous(const ew_solo *s)
{
    int half;
    const pkg_head *cur = solo_pkg_current(s, &half), *h = cur != NULL ? valid(s, !half) : NULL;

    return h != NULL && strcmp(h->id, cur->id) == 0 ? h : NULL;
}

const uint8_t *solo_pkg_file(const ew_solo *s, const pkg_head *h, const char *path, size_t *len)
{
    unsigned i;

    (void)s;
    for (i = 0; i < h->nfiles; ++i) {
        if (strcmp(h->f[i].path, path) == 0) {
            *len = h->f[i].size;
            return (const uint8_t *)h + h->f[i].off;
        }
    }
    return NULL;
}

/* ---- answers */

static int finish(const ncbor_w *w, size_t *out_len)
{
    *out_len = w->len;
    return w->overflow ? -1 : 0;
}

static void begin_ok(ncbor_w *w, uint8_t *out, size_t cap, unsigned pairs, int ok)
{
    ncbor_w_init(w, out, cap);
    ncbor_w_map(w, pairs);
    ncbor_w_text(w, "ok");
    ncbor_w_bool(w, ok);
}

static int error(uint8_t *out, size_t cap, size_t *out_len, const char *why)
{
    ncbor_w w;

    begin_ok(&w, out, cap, 2, 0);
    ncbor_w_text(&w, "error");
    ncbor_w_text(&w, why);
    return finish(&w, out_len);
}

static int queued(uint8_t *out, size_t cap, size_t *out_len)
{
    ncbor_w w;

    begin_ok(&w, out, cap, 2, 1);
    ncbor_w_text(&w, "queued");
    ncbor_w_bool(&w, 1);
    return finish(&w, out_len);
}

/* ---- the package on its way */

static void result(ew_solo *s, int state, const char *op, const char *id, const char *why)
{
    s->res_state = (uint8_t)state;
    snprintf(s->res_op, sizeof(s->res_op), "%s", op);
    snprintf(s->res_id, sizeof(s->res_id), "%s", id);
    snprintf(s->res_err, sizeof(s->res_err), "%s", why);
    solo_logf(s, "install: %s %s: %s%s%s", op, id, state == INST_DONE ? "done" : "failed", why[0] != '\0' ? ": " : "", why);
}

static void drop(ew_solo *s, const char *why)
{
    if (why != NULL) {
        result(s, INST_FAILED, "install", s->inst->id, why);
        s->res_total = s->inst->total;
    }
    solo_free(s, s->inst);
    s->inst = NULL;
    s->want_start = 1;                       /* the new version, or the one that was stopped for it */
    if (s->c.wake != NULL) {
        s->c.wake(s->c.ctx);
    }
}

int solo_pkg_busy(ew_solo *s)
{
    if (s->inst != NULL && (uint32_t)(solo_now(s) - s->inst->last_ms) >= EW_INST_IDLE_MS) {
        drop(s, "timeout: the rest of the package did not come");
    }
    return s->inst != NULL;
}

static int target_half(const ew_solo *s)
{
    int half;

    return solo_pkg_current(s, &half) != NULL ? !half : 0;
}

/* The files stand one after the other, each at a multiple of 4 */
static uint32_t file_off(const ew_inst *in, unsigned k)
{
    uint32_t off = EW_SOLO_SECTOR;
    unsigned i;

    for (i = 0; i < k; ++i) {
        off += (in->files[i].size + 3u) & ~3u;
    }
    return off;
}

/* Writes into the half being filled; the sectors are erased as the data reaches them, so no call takes longer than its own few sectors */
static int put(ew_solo *s, size_t off, const void *data, size_t n)
{
    const size_t base = (size_t)target_half(s) * half_size(s);
    const ew_solo_flash *f = s->c.flash;

    while (s->erased < off + n) {
        if (f->erase(f->ctx, base + s->erased, EW_SOLO_SECTOR) != 0) {
            return -1;
        }
        s->erased += EW_SOLO_SECTOR;
    }
    return f->write(f->ctx, base + off, data, n);
}

static int m_begin(ew_solo *s, const uint8_t *args, size_t n, uint8_t *out, size_t cap, size_t *out_len)
{
    ew_pkg_begin *a;
    const pkg_head *cur;
    char why[128] = "";
    unsigned i;
    ncbor_w w;

    if (solo_pkg_busy(s) || s->op != OP_NONE) {
        return error(out, cap, out_len, "busy: another install is in progress");
    }
    a = (ew_pkg_begin *)solo_alloc(s, sizeof(*a));
    s->inst = (ew_inst *)solo_alloc(s, sizeof(*s->inst));
    if (a == NULL || s->inst == NULL) {
        solo_free(s, a);
        solo_free(s, s->inst);
        s->inst = NULL;
        return error(out, cap, out_len, "busy: out of memory");
    }
    memset(s->inst, 0, sizeof(*s->inst));
    if (ew_pkg_begin_parse(args, n, a, why, sizeof(why)) == 0) {
        memcpy(s->inst->files, a->files, sizeof(a->files));
        memcpy(s->inst->perms, a->perms, sizeof(a->perms));
        s->inst->nfiles = a->nfiles;
        s->inst->total = a->total;
        snprintf(s->inst->id, sizeof(s->inst->id), "%s", a->id);
        snprintf(s->inst->rev, sizeof(s->inst->rev), "%s", a->rev);
        cur = solo_pkg_current(s, NULL);
        if (cur != NULL && strcmp(cur->id, a->id) != 0) {
            snprintf(why, sizeof(why), "occupied: this device keeps one app; remove %s first", cur->id);
        } else if (file_off(s->inst, a->nfiles) > half_size(s)) {
            snprintf(why, sizeof(why), "too_large: the package has %u KB, this device has room for %u KB", (unsigned)((a->total + 1023u) / 1024u), (unsigned)((half_size(s) - EW_SOLO_SECTOR) / 1024u));
        }
    }
    solo_free(s, a);
    if (why[0] != '\0') {
        solo_free(s, s->inst);
        s->inst = NULL;
        return error(out, cap, out_len, why);
    }
    for (i = 0; i < EW_PERM_COUNT; ++i) {
        s->inst->perms[i] = s->inst->perms[i] >= 0 ? s->inst->perms[i] : EW_PERM_ASK;
    }
    s->inst->last_ms = solo_now(s);
    s->erased = 0;
    if (put(s, 0, "\0\0\0", 4) != 0) {        /* the old head goes first: from here on this half is not an app */
        drop(s, "write_failed: the flash");
        return error(out, cap, out_len, "write_failed: the flash");
    }
    s->res_err[0] = '\0';
    if (s->rt != NULL) {
        rt_request_abort(s->rt);             /* an app that is busy: its turn ends now, not in two seconds */
    }
    if (s->c.wake != NULL) {
        s->c.wake(s->c.ctx);
    }
    begin_ok(&w, out, cap, 4, 1);
    ncbor_w_text(&w, "store");
    ncbor_w_text(&w, "internal");
    ncbor_w_text(&w, "fallback");
    ncbor_w_bool(&w, 0);
    ncbor_w_text(&w, "chunk_max");
    ncbor_w_uint(&w, SOLO_CHUNK_MAX);
    return finish(&w, out_len);
}

/* The files that are complete by now, against their sha256, as the flash gives them back */
static int check_files(ew_solo *s, char *why, size_t wc)
{
    ew_inst *in = s->inst;
    const uint8_t *base = s->c.flash->map + (size_t)target_half(s) * half_size(s);

    for (; in->cur < in->nfiles && in->files[in->cur].got == in->files[in->cur].size; ++in->cur) {
        uint8_t d[32];

        node_sha256_oneshot(base + file_off(in, in->cur), in->files[in->cur].size, d);
        if (memcmp(d, in->files[in->cur].sha, sizeof(d)) != 0) {
            snprintf(why, wc, "bad_sha: %s", in->files[in->cur].path);
            return -1;
        }
    }
    return 0;
}

static int m_chunk(ew_solo *s, const uint8_t *args, size_t n, uint8_t *out, size_t cap, size_t *out_len)
{
    ew_inst *in = s->inst;
    const uint8_t *d = NULL;
    size_t len = 0;
    int64_t offset = -1;
    char why[96] = "";
    ncbor_w w;

    if (ew_pkg_chunk_parse(args, n, &offset, &d, &len, why, sizeof(why)) != 0) {
        return error(out, cap, out_len, why);
    }
    if (in == NULL) {
        return error(out, cap, out_len, "not_started: begin first");
    }
    if (d == NULL || offset != (int64_t)in->received || len > SOLO_CHUNK_MAX || len > in->total - in->received) {
        return error(out, cap, out_len, "bad_chunk: offset or length does not match the progress");
    }
    in->last_ms = solo_now(s);
    in->received += (uint32_t)len;
    if (check_files(s, why, sizeof(why)) == 0) {             /* steps over empty files */
        while (len > 0 && why[0] == '\0') {
            ew_inst_file *f = &in->files[in->cur];
            size_t take;

            if (in->cur >= in->nfiles) {         /* total is the sum of the files (ew_pkg_begin_parse), so there is no byte without a file; said here because the loop and the room that was checked depend on it */
                snprintf(why, sizeof(why), "bad_chunk: more bytes than the files have");
                break;
            }
            take = len < f->size - f->got ? len : f->size - f->got;
            if (put(s, file_off(in, in->cur) + f->got, d, take) != 0) {
                snprintf(why, sizeof(why), "write_failed: %s", f->path);
                break;
            }
            f->got += (uint32_t)take;
            d += take;
            len -= take;
            (void)check_files(s, why, sizeof(why));
        }
    }
    if (why[0] != '\0') {
        drop(s, why);
        return error(out, cap, out_len, why);
    }
    begin_ok(&w, out, cap, 2, 1);
    ncbor_w_text(&w, "received");
    ncbor_w_uint(&w, in->received);
    return finish(&w, out_len);
}

/* The package is all there: can this device run it? Then its head. */
static int accept(ew_solo *s, char *why, size_t wc)
{
    ew_inst *in = s->inst;
    const pkg_head *cur = solo_pkg_current(s, NULL);
    const uint8_t *base = s->c.flash->map + (size_t)target_half(s) * half_size(s), *man = NULL;
    size_t mlen = 0;
    ew_app_def *d;
    pkg_head *h;
    unsigned i;
    int rc = -1;

    for (i = 0; i < in->nfiles; ++i) {
        if (strcmp(in->files[i].path, "app.cbor") == 0) {
            man = base + file_off(in, i);
            mlen = in->files[i].size;
        }
    }
    if (man == NULL || mlen == 0 || mlen > EW_MANIFEST_MAX) {
        snprintf(why, wc, "bad_manifest: app.cbor");
        return -1;
    }
    d = solo_manifest(s, man, mlen, why, wc);
    h = (pkg_head *)solo_alloc(s, sizeof(*h));
    if (d == NULL) {
        solo_free(s, h);
        return -1;
    }
    if (h == NULL) {
        snprintf(why, wc, "busy: out of memory");
    } else if (strcmp(d->id, in->id) != 0) {
        snprintf(why, wc, "bad_manifest: the id is %s", d->id);
    } else if (ew_pkg_files_match(man, mlen, in->files, in->nfiles, in->rev, why, wc) == 0 && solo_fits(s, d, why, wc) == 0) {
        memset(h, 0, sizeof(*h));
        h->magic = MAGIC;
        h->seq = cur != NULL ? cur->seq + 1u : 1u;
        h->nfiles = in->nfiles;
        h->bytes = in->total;
        snprintf(h->id, sizeof(h->id), "%s", in->id);
        snprintf(h->rev, sizeof(h->rev), "%s", in->rev);
        snprintf(h->version, sizeof(h->version), "%s", d->version);
        for (i = 0; i < EW_PERM_COUNT; ++i) {
            h->perms[i] = (uint8_t)in->perms[i];
        }
        for (i = 0; i < in->nfiles; ++i) {
            snprintf(h->f[i].path, sizeof(h->f[i].path), "%s", in->files[i].path);
            h->f[i].off = file_off(in, i);
            h->f[i].size = in->files[i].size;
        }
        head_sum(h, h->sum);
        rc = s->c.flash->erase(s->c.flash->ctx, (size_t)target_half(s) * half_size(s), EW_SOLO_SECTOR);
        rc = rc != 0 ? rc : s->c.flash->write(s->c.flash->ctx, (size_t)target_half(s) * half_size(s), h, sizeof(*h));
        if (rc != 0) {
            snprintf(why, wc, "write_failed: the flash");
        }
    }
    solo_free(s, h);
    solo_free(s, d);
    return rc;
}

static int m_commit(ew_solo *s, uint8_t *out, size_t cap, size_t *out_len)
{
    ew_inst *in = s->inst;
    char why[128] = "";

    if (in == NULL) {
        return error(out, cap, out_len, "not_started: begin first");
    }
    if (check_files(s, why, sizeof(why)) == 0 && in->cur < in->nfiles) {
        return error(out, cap, out_len, "incomplete: not every byte arrived");
    }
    if (why[0] != '\0' || accept(s, why, sizeof(why)) != 0) {
        drop(s, why);
        return error(out, cap, out_len, why);
    }
    result(s, INST_DONE, "install", in->id, "");
    s->res_total = in->total;
    drop(s, NULL);
    return queued(out, cap, out_len);
}

static int m_op(ew_solo *s, int op, const uint8_t *args, size_t n, uint8_t *out, size_t cap, size_t *out_len)
{
    const pkg_head *cur = solo_pkg_current(s, NULL);
    char id[EW_APP_ID_MAX];

    if (ew_pkg_arg_id(args, n, id, sizeof(id)) != 0) {
        return error(out, cap, out_len, "bad_args: id");
    }
    if (cur == NULL || strcmp(cur->id, id) != 0) {
        return error(out, cap, out_len, s->built_id[0] != '\0' && strcmp(id, s->built_id) == 0 ? "system: a built-in app cannot be removed" : "not_installed: no such app");
    }
    if (op == OP_ROLLBACK && previous(s) == NULL) {
        return error(out, cap, out_len, "no_previous: there is no previous version");
    }
    if (solo_pkg_busy(s) || s->op != OP_NONE) {
        return error(out, cap, out_len, "busy: another install is in progress");
    }
    snprintf(s->res_id, sizeof(s->res_id), "%s", id);
    snprintf(s->res_op, sizeof(s->res_op), "%s", op == OP_REMOVE ? "remove" : "rollback");
    s->res_err[0] = '\0';
    s->res_state = INST_QUEUED;
    s->op = op;
    if (s->c.wake != NULL) {
        s->c.wake(s->c.ctx);
    }
    return queued(out, cap, out_len);
}

/* The app's task; no app runs */
void solo_pkg_op(ew_solo *s, int op)
{
    const size_t size = half_size(s);
    const ew_solo_flash *f = s->c.flash;
    const pkg_head *cur, *prev;
    char id[EW_APP_ID_MAX];
    int half = 0, rc = -1;

    solo_lock(s);
    cur = solo_pkg_current(s, &half);
    snprintf(id, sizeof(id), "%s", cur != NULL ? cur->id : "");
    if (cur != NULL && op == OP_REMOVE) {    /* the previous version first: cut short, the app is still there, not a version the owner had replaced */
        rc = f->erase(f->ctx, (size_t)!half * size, EW_SOLO_SECTOR);
        rc = rc != 0 ? rc : f->erase(f->ctx, (size_t)half * size, EW_SOLO_SECTOR);
        (void)s->plat.store_put(s->plat.ctx, "app.store", "", 1);          /* its data goes with it */
    } else if (cur != NULL && (prev = previous(s)) != NULL) {
        pkg_head *h = (pkg_head *)solo_alloc(s, sizeof(*h));

        if (h != NULL) {
            memcpy(h, prev, sizeof(*h));
            h->seq = cur->seq + 1u;
            head_sum(h, h->sum);
            rc = f->erase(f->ctx, (size_t)!half * size, EW_SOLO_SECTOR);
            rc = rc != 0 ? rc : f->write(f->ctx, (size_t)!half * size, h, sizeof(*h));
        }
        solo_free(s, h);
    }
    result(s, rc == 0 ? INST_DONE : INST_FAILED, op == OP_REMOVE ? "remove" : "rollback", id, rc == 0 ? "" : "write_failed: the flash");
    s->op = OP_NONE;
    solo_unlock(s);
}

/* ---- status, list */

static int m_status(ew_solo *s, uint8_t *out, size_t cap, size_t *out_len)
{
    static const char *const STATE[] = {"idle", "staging", "ready", "queued", "running", "done", "failed"};
    const ew_inst *in = s->inst;
    ncbor_w w;

    begin_ok(&w, out, cap, 8, 1);
    ncbor_w_text(&w, "state");
    ncbor_w_text(&w, in != NULL ? STATE[in->received == in->total ? INST_READY : INST_STAGING] : STATE[s->res_state]);
    ncbor_w_text(&w, "op");
    ncbor_w_text(&w, in != NULL ? "install" : s->res_op);
    ncbor_w_text(&w, "id");
    ncbor_w_text(&w, in != NULL ? in->id : s->res_id);
    ncbor_w_text(&w, "received");
    ncbor_w_uint(&w, in != NULL ? in->received : s->res_total);
    ncbor_w_text(&w, "total");
    ncbor_w_uint(&w, in != NULL ? in->total : s->res_total);
    ncbor_w_text(&w, "error");
    ncbor_w_text(&w, in != NULL ? "" : s->res_err);
    ncbor_w_text(&w, "store");
    ncbor_w_text(&w, in == NULL && s->res_state == INST_DONE && strcmp(s->res_op, "remove") != 0 ? "internal" : "");
    return finish(&w, out_len);
}

static void put_app(ncbor_w *w, const char *id, const char *version, const char *rev, const char *store, int prev)
{
    ncbor_w_map(w, 6);
    ncbor_w_text(w, "id");
    ncbor_w_text(w, id);
    ncbor_w_text(w, "version");
    ncbor_w_text(w, version);
    ncbor_w_text(w, "rev");
    ncbor_w_text(w, rev);
    ncbor_w_text(w, "store");
    ncbor_w_text(w, store);
    ncbor_w_text(w, "prev");
    ncbor_w_bool(w, prev);
    ncbor_w_text(w, "system");
    ncbor_w_bool(w, 0);
}

static int m_list(ew_solo *s, uint8_t *out, size_t cap, size_t *out_len)
{
    const pkg_head *cur = solo_pkg_current(s, NULL);
    const int built = s->built_id[0] != '\0' && (cur == NULL || strcmp(cur->id, s->built_id) != 0);
    const unsigned n = (cur != NULL ? 1u : 0u) + (built ? 1u : 0u);
    ncbor_w w;

    begin_ok(&w, out, cap, 4, 1);
    ncbor_w_text(&w, "total");
    ncbor_w_uint(&w, n);
    ncbor_w_text(&w, "sd");
    ncbor_w_bool(&w, 0);
    ncbor_w_text(&w, "apps");
    ncbor_w_array(&w, n);
    if (cur != NULL) {
        put_app(&w, cur->id, cur->version, cur->rev, "internal", previous(s) != NULL);
    }
    if (built) {
        put_app(&w, s->built_id, s->built_ver, "", "builtin", 0);
    }
    return finish(&w, out_len);
}

int solo_pkg_call(ew_solo *s, const char *method, const uint8_t *args, size_t n, uint8_t *out, size_t cap, size_t *out_len)
{
    if (strcmp(method, "list") == 0) { return m_list(s, out, cap, out_len); }
    if (strcmp(method, "status") == 0) { (void)solo_pkg_busy(s); return m_status(s, out, cap, out_len); }
    if (strcmp(method, "begin") == 0) { return m_begin(s, args, n, out, cap, out_len); }
    if (strcmp(method, "chunk") == 0) { return m_chunk(s, args, n, out, cap, out_len); }
    if (strcmp(method, "commit") == 0) { return m_commit(s, out, cap, out_len); }
    if (strcmp(method, "remove") == 0) { return m_op(s, OP_REMOVE, args, n, out, cap, out_len); }
    if (strcmp(method, "rollback") == 0) { return m_op(s, OP_ROLLBACK, args, n, out, cap, out_len); }
    if (strcmp(method, "abort") == 0) {
        ncbor_w w;

        if (s->inst != NULL) {
            drop(s, NULL);
        }
        begin_ok(&w, out, cap, 1, 1);
        return finish(&w, out_len);
    }
    return -1;
}
