/* Blobs: the big data of the system layer (the picture of a screen, a recording) lives in PSRAM and the app holds only a handle.
 *
 * Only compiled for a board that has something that makes blobs (sys.capture or audio.mic; CAPGATE.toml, docs/design/capability-gating.md). docs/design/blob.md is the contract.
 *
 * What it does:
 *   - The store: a few entries (the shell says how many and how many bytes together). A blob belongs to the session that made it (`gen`, the foreground generation): it is dropped when that
 *     session stops (an app that stops, an overlay that closes) and the blobs of a parked foreground app stay until it comes back. The session may let one go before that (ew_blob_discard).
 *   - The upload: a remote call whose arguments contain a handle `{ "$blob" = id }` is held while the system layer sends the blobs to the Hub (hub.blob: begin, chunk, commit; the same shape as the
 *     push of an app to a device, with a few chunks in flight at once) and goes out when the last one is committed. The Hub puts the bytes where the handle is before it forwards the call
 *     (hub/blob.py). A blob that was committed is released here: the bytes have been handed over.
 * Threads: the table, the upload state and the held call are under ew_lock. The ui task makes blobs and starts uploads; the net task (node_core) asks for the next request (ew_bup_next) and
 * hands the answers back (ew_bup_reply). A READY blob's bytes never change; the net task copies the slice it sends while it holds the lock, so a blob that is freed meanwhile is never read. */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

#if EW_HAS_BLOB

static unsigned max_blobs(const ew_system *s)
{
    const unsigned m = s->p.shell->blob.max_blobs != 0 ? s->p.shell->blob.max_blobs : EW_BLOB_DEFAULT_COUNT;

    return m > EW_BLOBS_MAX ? EW_BLOBS_MAX : m;
}

static uint32_t max_bytes(const ew_system *s)
{
    return s->p.shell->blob.max_bytes != 0 ? s->p.shell->blob.max_bytes : EW_BLOB_DEFAULT_BYTES;
}

static ew_blob *find(ew_system *s, uint32_t id)
{
    unsigned i;

    for (i = 0; id != 0u && i < EW_BLOBS_MAX; ++i) {
        if (s->blobs[i].state != BLOB_FREE && s->blobs[i].id == id) {
            return &s->blobs[i];
        }
    }
    return NULL;
}

static void drop_entry(ew_system *s, ew_blob *b)         /* ew_lock held */
{
    ew_free(s, b->data);
    memset(b, 0, sizeof(*b));
}

static int being_sent(const ew_system *s, uint32_t id)   /* ew_lock held: a call that is waiting for its upload names this blob */
{
    unsigned i;

    for (i = 0; s->bup.active && i < s->bup.n; ++i) {
        if (s->bup.id[i] == id) {
            return 1;
        }
    }
    return 0;
}

/* ---- the store */

ew_blob *ew_blob_new(ew_system *s, uint32_t cap, const char *type, const char **why)
{
    ew_blob *b = NULL;
    uint32_t used = 0;
    unsigned i, live = 0;
    uint8_t *data;

    if (cap == 0u) {
        cap = 1u;
    }
    ew_lock(s);
    for (i = 0; i < EW_BLOBS_MAX; ++i) {
        if (s->blobs[i].state != BLOB_FREE) {
            ++live;
            used += s->blobs[i].cap;
        } else if (b == NULL) {
            b = &s->blobs[i];
        }
    }
    if (b == NULL || live >= max_blobs(s)) {
        ew_unlock(s);
        *why = "busy: too many blobs";
        return NULL;
    }
    if (cap > max_bytes(s) || used + cap > max_bytes(s)) {
        ew_unlock(s);
        *why = "busy: not enough room for blobs";
        return NULL;
    }
    memset(b, 0, sizeof(*b));
    b->id = ++s->blob_seq;
    if (b->id == 0u) {
        b->id = ++s->blob_seq;
    }
    b->gen = s->fg_gen;
    b->state = BLOB_FILLING;
    b->cap = cap;
    snprintf(b->type, sizeof(b->type), "%s", type != NULL ? type : "");
    ew_unlock(s);
    data = (uint8_t *)ew_alloc(s, cap);                  /* outside the lock: a big allocation */
    if (data == NULL) {
        ew_lock(s);
        memset(b, 0, sizeof(*b));
        ew_unlock(s);
        *why = "no_memory";
        return NULL;
    }
    ew_lock(s);
    b->data = data;
    ew_unlock(s);
    return b;
}

void ew_blob_seal(ew_system *s, ew_blob *b, uint32_t len)
{
    uint8_t *smaller;

    if (b->state != BLOB_FILLING) {                      /* only the one that fills a blob seals it, once: an entry that is free again, or one an app already holds, is not his any more */
        return;
    }
    if (len > b->cap) {
        len = b->cap;
    }
    smaller = len < b->cap ? (uint8_t *)s->p.alloc(s->p.ctx, b->data, len) : NULL;   /* a recording that ended early gives the rest of its reservation back;
                                                                                       alloc frees on n = 0, so a recording that failed at once (len = 0) gives it all back */
    ew_lock(s);
    if (smaller != NULL || len == 0u) {
        b->data = smaller;
    }
    b->len = len;
    b->cap = (smaller != NULL || len == 0u) ? len : b->cap;
    b->state = BLOB_READY;
    ew_unlock(s);
}

size_t ew_blob_put_handle(ncbor_w *w, const ew_blob *b)
{
    const size_t start = w->len;

    ncbor_w_map(w, 3);
    ncbor_w_text(w, "$blob");
    ncbor_w_uint(w, b->id);
    ncbor_w_text(w, "size");
    ncbor_w_uint(w, b->len);
    ncbor_w_text(w, "type");
    ncbor_w_text(w, b->type);
    return w->len - start;
}

ew_blob *ew_blob_get(ew_system *s, uint32_t id)
{
    ew_blob *b;

    ew_lock(s);
    b = find(s, id);
    ew_unlock(s);
    return b;
}

/* The blob of a playback (audio.speaker): the running app has to hold it, it has to be READY and of the type the caller plays, and no upload may be sending it (the bytes are about to belong to another owner). `unit` is the size of one sample. */
const char *ew_blob_check_take(ew_system *s, uint32_t id, const char *type, uint32_t unit, const uint8_t **data, uint32_t *len)
{
    const ew_blob *b;
    const char *err = NULL;

    ew_lock(s);
    b = find(s, id);
    if (b == NULL || b->gen != s->fg_gen) {
        err = "no_such_blob: the app does not hold that blob";
    } else if (b->state != BLOB_READY || strcmp(b->type, type) != 0) {
        err = "bad_args: the blob is not a finished recording of the type this takes";
    } else if (b->len < unit || b->len % unit != 0u) {
        err = "bad_args: the blob has no whole sample or ends in half of one";
    } else if (being_sent(s, id)) {
        err = "busy: the blob is being sent";
    }
    if (err == NULL) {
        *data = b->data;
        *len = b->len;
    }
    ew_unlock(s);
    return err;
}

void ew_blob_take(ew_system *s, uint32_t id)
{
    ew_blob *b;

    ew_lock(s);
    b = find(s, id);
    if (b != NULL) {
        memset(b, 0, sizeof(*b));                         /* the bytes stay: they are the caller's now */
    }
    ew_unlock(s);
}

void ew_blob_release(ew_system *s, uint32_t id)
{
    ew_blob *b;

    ew_lock(s);
    b = find(s, id);
    if (b != NULL) {
        drop_entry(s, b);
    }
    ew_unlock(s);
}

int ew_blob_arg(const uint8_t *args, size_t n, uint32_t *id)
{
    const uint8_t *v;
    size_t vn;
    ncbor_r r;
    uint64_t pairs, i;
    int found = 0;

    if (n == 0 || ew_cbor_map_find(args, n, "blob", &v, &vn) != 0) {
        return -1;
    }
    ncbor_r_init(&r, v, vn);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *key;
        size_t klen;

        if (ncbor_r_text(&r, &key, &klen) != 0) {
            return -1;
        }
        if (ncbor_text_is(key, klen, "$blob")) {
            uint64_t u;

            if (ncbor_r_uint(&r, &u) != 0 || u > 0xffffffffu) {
                return -1;
            }
            *id = (uint32_t)u;
            found = 1;
        } else if (ncbor_r_skip(&r) != 0) {
            return -1;
        }
    }
    return found ? 0 : -1;
}

/* The method `discard` of every kind that hands out a blob. Which of them made the blob does not matter: the store knows only whose it is. */
size_t ew_blob_discard(ew_system *s, const uint8_t *args, size_t n)
{
    const char *err = NULL;
    uint32_t id = 0u;
    ew_blob *b;
    ncbor_w w;

    if (ew_blob_arg(args, n, &id) != 0) {
        return ew_result_error(s, "bad_args: blob is the handle of a blob");
    }
    ew_lock(s);
    b = find(s, id);
    if (b == NULL || b->gen != s->fg_gen || b->state != BLOB_READY) {      /* one that is still being filled has no handle yet */
        err = "no_such_blob: the app does not hold that blob";
    } else if (being_sent(s, id)) {
        err = "busy: the blob is being sent";
    } else {
        drop_entry(s, b);
    }
    ew_unlock(s);
    if (err != NULL) {
        return ew_result_error(s, err);
    }
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    return w.len;
}

void ew_blob_session_end(ew_system *s)
{
    unsigned i;

    ew_mic_drop(s);                                      /* a recording of this session goes with it (each of the three leaves what another session started alone) */
    ew_speaker_drop(s);                                  /* and so does a playback (its bytes are not in the table any more, but they are this session's) */
    ew_camera_drop(s);                                   /* and so does a camera shot (and its picture) */
    ew_lock(s);
    for (i = 0; i < EW_BLOBS_MAX; ++i) {
        if (s->blobs[i].state != BLOB_FREE && s->blobs[i].gen == s->fg_gen) {
            drop_entry(s, &s->blobs[i]);
        }
    }
    ew_unlock(s);
}

void ew_blob_free_all(ew_system *s)
{
    unsigned i;

    ew_lock(s);
    for (i = 0; i < EW_BLOBS_MAX; ++i) {
        if (s->blobs[i].state != BLOB_FREE) {
            drop_entry(s, &s->blobs[i]);
        }
    }
    ew_unlock(s);
    ew_free(s, s->bup.buf);
    s->bup.buf = NULL;
}

void ew_blob_stats(const ew_system *s, unsigned *count, uint32_t *bytes)
{
    unsigned i;

    *count = 0u;
    *bytes = 0u;
    for (i = 0; i < EW_BLOBS_MAX; ++i) {
        if (s->blobs[i].state != BLOB_FREE) {
            ++*count;
            *bytes += s->blobs[i].cap;
        }
    }
}

/* ---- the handles inside the arguments of a call */

static int scan_item(ncbor_r *r, unsigned depth, uint32_t *ids, unsigned cap, unsigned *count)
{
    const int m = r->pos < r->n ? (int)(r->p[r->pos] >> 5) : -1;
    uint64_t cnt, i;

    if (depth > 12u || m < 0) {
        return -1;
    }
    if (m == 5) {
        if (ncbor_r_map(r, &cnt) != 0) {
            return -1;
        }
        for (i = 0; i < cnt; ++i) {
            const char *k = NULL;
            size_t kl = 0;
            int is_ref = 0;

            if (r->pos < r->n && (r->p[r->pos] >> 5) == 3) {
                if (ncbor_r_text(r, &k, &kl) != 0) {
                    return -1;
                }
                is_ref = ncbor_text_is(k, kl, "$blob");
            } else if (ncbor_r_skip(r) != 0) {
                return -1;
            }
            if (is_ref) {
                uint64_t id;
                unsigned j, seen = 0;

                if (ncbor_r_uint(r, &id) != 0) {
                    return -1;
                }
                for (j = 0; j < *count && j < cap; ++j) {
                    seen = seen || ids[j] == (uint32_t)id;
                }
                if (!seen) {
                    if (*count >= cap) {
                        return -2;
                    }
                    ids[(*count)++] = (uint32_t)id;
                }
            } else {
                const int rc = scan_item(r, depth + 1u, ids, cap, count);
                if (rc != 0) {
                    return rc;
                }
            }
        }
        return 0;
    }
    if (m == 4) {
        if (ncbor_r_array(r, &cnt) != 0) {
            return -1;
        }
        for (i = 0; i < cnt; ++i) {
            const int rc = scan_item(r, depth + 1u, ids, cap, count);
            if (rc != 0) {
                return rc;
            }
        }
        return 0;
    }
    return ncbor_r_skip(r) == 0 ? 0 : -1;
}

int ew_bup_scan(const uint8_t *args, size_t n, uint32_t *ids, unsigned cap, unsigned *count)
{
    ncbor_r r;

    *count = 0u;
    ncbor_r_init(&r, args, n);
    return scan_item(&r, 0, ids, cap, count);
}

const char *ew_bup_check(ew_system *s, const uint32_t *ids, unsigned n)
{
    const char *why = NULL;
    unsigned i;

    if (s->bup.buf == NULL) {
        s->bup.buf = (uint8_t *)ew_alloc(s, EW_RARGS_MAX + 128u);
        if (s->bup.buf == NULL) {
            return "no_memory";
        }
    }
    ew_lock(s);
    if (s->bup.active) {
        why = "busy: another upload to the Hub is going on";
    }
    for (i = 0; why == NULL && i < n; ++i) {
        const ew_blob *b = find(s, ids[i]);

        if (b == NULL || b->state != BLOB_READY || b->gen != s->fg_gen) {
            why = "no_such_blob: that handle is not a blob of this app (it may have been sent already)";
        }
    }
    ew_unlock(s);
    return why;
}

/* ---- the upload (state under ew_lock) */

void ew_bup_begin(ew_system *s, uint32_t main_token, const uint32_t *ids, unsigned n)
{
    ew_bup *u = &s->bup;
    unsigned i;

    ew_lock(s);
    u->active = 1;
    u->main_token = main_token;
    u->n = (uint8_t)n;
    u->cur = 0;
    for (i = 0; i < n && i < EW_BLOB_REFS; ++i) {
        u->id[i] = ids[i];
    }
    u->phase = BUP_BEGIN;
    u->wait = 0;
    u->sent = u->acked = 0u;
    u->inflight = 0;
    ew_unlock(s);
}

void ew_bup_cancel(ew_system *s)
{
    s->bup.active = 0;
}

static ew_rcall *held_call(ew_system *s)
{
    unsigned i;

    for (i = 0; i < EW_RCALLS; ++i) {
        if (s->rcalls[i].state == RC_QUEUED && s->rcalls[i].hold && s->rcalls[i].token == s->bup.main_token) {
            return &s->rcalls[i];
        }
    }
    return NULL;
}

static ew_rcall *free_slot(ew_system *s)
{
    unsigned i;

    for (i = 0; i < EW_RCALLS; ++i) {
        if (s->rcalls[i].state == RC_FREE) {
            return &s->rcalls[i];
        }
    }
    return NULL;
}

static void hex(const uint8_t *in, size_t n, char *out)
{
    static const char d[] = "0123456789abcdef";
    size_t i;

    for (i = 0; i < n; ++i) {
        out[2 * i] = d[in[i] >> 4];
        out[2 * i + 1] = d[in[i] & 15u];
    }
    out[2 * n] = '\0';
}

/* The held call is answered with the reason and the upload is over (ew_lock held). Returns 1: the app has to be told (the caller posts the event after it has let go of the lock). */
static int fail_upload(ew_system *s, const char *error)
{
    ew_rcall *main = held_call(s);

    s->bup.active = 0;
    if (main == NULL) {
        return 0;
    }
    main->hold = 0;
    main->ok = 0;
    snprintf(main->err, sizeof(main->err), "blob_upload: %s", error != NULL && error[0] != '\0' ? error : "the Hub did not take the data");
    ew_free(s, main->args);
    main->args = NULL;
    main->args_len = 0;
    main->state = RC_DONE;
    return main->sync ? 0 : 1;
}

int ew_bup_next(ew_system *s, node_remote_req *out)
{
    ew_bup *u = &s->bup;
    ew_rcall *step, *main;
    const ew_blob *b;
    ncbor_w w;
    const char *method;

    if (!u->active || u->wait || u->buf == NULL) {
        return 0;
    }
    main = held_call(s);
    b = u->cur < u->n ? find(s, u->id[u->cur]) : NULL;
    if (main == NULL || b == NULL || b->state != BLOB_READY) {      /* the app stopped (its call and its blobs are gone), or the blob went */
        u->active = 0;
        return 0;
    }
    step = free_slot(s);
    if (step == NULL) {
        return 0;
    }
    ncbor_w_init(&w, u->buf, EW_RARGS_MAX + 128u);
    if (u->phase == BUP_BEGIN) {
        method = "begin";
        node_sha256_init(&u->sha);
        ncbor_w_map(&w, 3);
        ncbor_w_text(&w, "id");
        ncbor_w_uint(&w, b->id);
        ncbor_w_text(&w, "size");
        ncbor_w_uint(&w, b->len);
        ncbor_w_text(&w, "type");
        ncbor_w_text(&w, b->type);
        u->wait = 1;
    } else if (u->phase == BUP_DATA) {
        uint32_t take;

        if (u->sent >= b->len) {                                    /* everything was handed over: wait for the answers, then commit */
            if (u->acked >= b->len) {
                u->phase = BUP_COMMIT;
                return ew_bup_next(s, out);
            }
            return 0;
        }
        if (u->inflight >= EW_BLOB_WINDOW) {
            return 0;
        }
        method = "chunk";
        take = b->len - u->sent;
        take = take > EW_BLOB_CHUNK ? EW_BLOB_CHUNK : take;
        ncbor_w_map(&w, 3);
        ncbor_w_text(&w, "id");
        ncbor_w_uint(&w, b->id);
        ncbor_w_text(&w, "offset");
        ncbor_w_uint(&w, u->sent);
        ncbor_w_text(&w, "data");
        ncbor_w_bytes(&w, b->data + u->sent, take);
        node_sha256_update(&u->sha, b->data + u->sent, take);
        u->sent += take;
        ++u->inflight;
        step->args_len = take;                                      /* what the answer will confirm */
    } else {
        uint8_t digest[32];
        char h[65];

        method = "commit";
        node_sha256_final(&u->sha, digest);
        hex(digest, sizeof(digest), h);
        ncbor_w_map(&w, 2);
        ncbor_w_text(&w, "id");
        ncbor_w_uint(&w, b->id);
        ncbor_w_text(&w, "sha256");
        ncbor_w_text(&w, h);
        u->wait = 1;
    }
    if (w.overflow) {
        u->active = 0;
        (void)fail_upload(s, "internal: the request did not fit");
        return 0;
    }
    {
        const size_t keep = step->args_len;                         /* (set above for a chunk) */

        memset(step, 0, sizeof(*step));
        step->args_len = keep;
    }
    step->state = RC_SENT;
    step->bx = 1;
    step->token = ++s->rtoken;
    step->node = s->node->hub_id;
    step->perm = -1;
    snprintf(step->cap, sizeof(step->cap), "blob");
    snprintf(step->method, sizeof(step->method), "%s", method);
    memset(out, 0, sizeof(*out));
    out->op = NODE_REMOTE_CALL;
    out->token = step->token;
    out->node = step->node;
    out->cap = step->cap;
    out->method = step->method;
    out->args = u->buf;
    out->args_len = w.len;
    out->app_id = step->app_id;
    out->app_version = step->app_ver;
    out->app_contract = WEAVE_CONTRACT_VERSION;
    return 1;
}

int ew_bup_reply(ew_system *s, ew_rcall *step, int ok, const char *error)
{
    ew_bup *u = &s->bup;
    const int is_begin = strcmp(step->method, "begin") == 0, is_chunk = strcmp(step->method, "chunk") == 0;
    const uint32_t took = (uint32_t)step->args_len;
    char why[sizeof(step->err)];
    int post = 0;

    memset(step, 0, sizeof(*step));                                 /* the slot is free again */
    if (!u->active) {                                               /* the upload is over already (the app stopped, the Hub went away): nothing to do */
        return 0;
    }
    if (!ok) {
        snprintf(why, sizeof(why), "%s", error != NULL ? error : "unknown_error");
        return fail_upload(s, why);
    }
    if (is_begin) {
        u->wait = 0;
        u->phase = BUP_DATA;
        return 0;
    }
    if (is_chunk) {
        u->acked += took;
        if (u->inflight > 0) {
            --u->inflight;
        }
        return 0;
    }
    /* commit: the Hub has the whole blob; it is not needed here any more */
    {
        ew_blob *b = find(s, u->id[u->cur]);

        if (b != NULL) {
            drop_entry(s, b);
        }
    }
    u->wait = 0;
    if (++u->cur >= u->n) {
        ew_rcall *main = held_call(s);

        u->active = 0;
        if (main != NULL) {
            main->hold = 0;                                         /* the call itself goes out now */
        }
        return post;
    }
    u->phase = BUP_BEGIN;
    u->sent = u->acked = 0u;
    u->inflight = 0;
    return post;
}

#else
typedef int ew_blob_not_compiled;           /* nothing on this board makes blobs (CAPGATE.toml keeps this file out of its build) */
#endif
