/* What an app package is, and nothing about where it is kept: the rules of an app's id and version, the compiled manifest (app.cbor) read into an ew_app_def, the arguments of sys.install and the check of what was
 * received against the manifest, and the permission classes. Pure functions on buffers: no ew_system, no storage, no lock. Two hosts use them: the device system layer (appcat.c, install.c, perm.c) and the host of one app
 * on a chip without PSRAM (firmware/ew_solo). */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

#define TEXT_MAX 255u
#define MAX_DECLS 8u
#define MAX_OPTS 6u
#define ICON_BYTES 288u

/* ---- 版本比較：用點分隔的數字，一段一段比（"1.10" 比 "1.9" 新）；沒有數字的段當 0、少的段當 0；其他字元都忽略 */
int ew_ver_cmp(const char *a, const char *b)
{
    for (;;) {
        unsigned long x = 0, y = 0;
        while (*a >= '0' && *a <= '9') {
            x = x * 10u + (unsigned long)(*a++ - '0');
        }
        while (*b >= '0' && *b <= '9') {
            y = y * 10u + (unsigned long)(*b++ - '0');
        }
        if (x != y) {
            return x > y ? 1 : -1;
        }
        while (*a != '\0' && *a != '.') {
            ++a;
        }
        while (*b != '\0' && *b != '.') {
            ++b;
        }
        if (*a == '\0' && *b == '\0') {
            return 0;
        }
        if (*a == '.') {
            ++a;
        }
        if (*b == '.') {
            ++b;
        }
    }
}

int ew_app_id_ok(const char *id)
{
    size_t n = 0, i;

    if (id == NULL) {
        return 0;
    }
    n = strlen(id);
    if (n == 0 || n >= EW_APP_ID_MAX) {
        return 0;
    }
    for (i = 0; i < n; ++i) {
        const char c = id[i];
        const int alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!(alnum || (i > 0 && (c == '-' || c == '_')))) {
            return 0;
        }
    }
    return 1;
}

/* ---- 解析：清單 → ew_app_def（兩遍：第一遍量要多少記憶體，第二遍在剛好大小的一塊裡做） */
typedef struct {
    uint8_t *base;
    size_t cap, used;
    int bad;
} arena;

static void *aalloc(arena *a, size_t n)
{
    void *p;

    n = (n + 7u) & ~(size_t)7u;
    if (a->bad || a->used + n > a->cap) {
        a->bad = 1;
        return NULL;
    }
    p = a->base + a->used;
    a->used += n;
    memset(p, 0, n);
    return p;
}

static const char *astr(arena *a, const char *s, size_t n)
{
    char *p = (char *)aalloc(a, n + 1u);
    if (p != NULL) {
        memcpy(p, s, n);
    }
    return p;
}

#define FAIL(...) do { snprintf(why, whycap, __VA_ARGS__); return NULL; } while (0)

static int read_text(ncbor_r *r, arena *a, const char **out)
{
    const char *s;
    size_t n;

    if (ncbor_r_text(r, &s, &n) != 0 || n > TEXT_MAX) {
        return -1;
    }
    *out = astr(a, s, n);
    return a->bad ? -1 : 0;
}

static int read_raw(ncbor_r *r, const uint8_t *copy, const uint8_t **out, size_t *outlen)
{
    const size_t st = r->pos;

    if (ncbor_r_skip(r) != 0) {
        return -1;
    }
    *out = copy + st;
    *outlen = r->pos - st;
    return 0;
}

static int parse_need(ncbor_r *r, arena *a, const uint8_t *copy, ew_app_need *n)
{
    uint64_t pairs, i;

    if (ncbor_r_map(r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        int b;
        if (ncbor_r_text(r, &k, &kl) != 0) {
            return -1;
        }
        if (ncbor_text_is(k, kl, "n")) {
            if (read_text(r, a, &n->name) != 0) { return -1; }
        } else if (ncbor_text_is(k, kl, "k")) {
            if (read_text(r, a, &n->kind) != 0) { return -1; }
        } else if (ncbor_text_is(k, kl, "all")) {
            if (ncbor_r_bool(r, &b) != 0) { return -1; }
            n->all = (uint8_t)(b != 0);
        } else if (ncbor_text_is(k, kl, "opt")) {
            if (ncbor_r_bool(r, &b) != 0) { return -1; }
            n->optional = (uint8_t)(b != 0);
        } else if (ncbor_text_is(k, kl, "where")) {
            if (read_raw(r, copy, &n->where, &n->where_len) != 0) { return -1; }
        } else if (ncbor_r_skip(r) != 0) {
            return -1;
        }
    }
    return n->name != NULL && n->kind != NULL ? 0 : -1;
}

static int parse_decl(ncbor_r *r, arena *a, ew_setting_decl *d)
{
    uint64_t pairs, i;
    const char *kind = NULL;
    int has_kind = 0;

    d->unit = "";
    d->def_s = "";
    if (ncbor_r_map(r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        int64_t v;
        if (ncbor_r_text(r, &k, &kl) != 0) {
            return -1;
        }
        if (ncbor_text_is(k, kl, "key")) {
            if (read_text(r, a, &d->key) != 0) { return -1; }
        } else if (ncbor_text_is(k, kl, "label")) {
            if (read_text(r, a, &d->label) != 0) { return -1; }
        } else if (ncbor_text_is(k, kl, "unit")) {
            if (read_text(r, a, &d->unit) != 0) { return -1; }
        } else if (ncbor_text_is(k, kl, "def_s")) {
            if (read_text(r, a, &d->def_s) != 0) { return -1; }
        } else if (ncbor_text_is(k, kl, "kind")) {
            if (read_text(r, a, &kind) != 0) { return -1; }
            if (strcmp(kind, "choice") == 0) { d->kind = EW_SET_CHOICE; has_kind = 1; }
            else if (strcmp(kind, "toggle") == 0) { d->kind = EW_SET_TOGGLE; has_kind = 1; }
            else if (strcmp(kind, "number") == 0) { d->kind = EW_SET_NUMBER; has_kind = 1; }
            else if (strcmp(kind, "text") == 0) { d->kind = EW_SET_TEXT; has_kind = 1; }
        } else if (ncbor_text_is(k, kl, "opts")) {
            uint64_t cnt, j;
            const char **ops;
            if (ncbor_r_array(r, &cnt) != 0 || cnt > MAX_OPTS) { return -1; }
            ops = (const char **)aalloc(a, (size_t)(cnt + 1u) * sizeof(char *));
            if (ops == NULL) { return -1; }
            for (j = 0; j < cnt; ++j) {
                if (read_text(r, a, &ops[j]) != 0) { return -1; }
            }
            d->opts = (const char *const *)ops;
            d->nopts = (uint8_t)cnt;
        } else if (ncbor_text_is(k, kl, "def_i")) {
            if (ncbor_r_int(r, &v) != 0) { return -1; }
            d->def_i = (int32_t)v;
        } else if (ncbor_text_is(k, kl, "min")) {
            if (ncbor_r_int(r, &v) != 0) { return -1; }
            d->min_i = (int32_t)v;
        } else if (ncbor_text_is(k, kl, "max")) {
            if (ncbor_r_int(r, &v) != 0) { return -1; }
            d->max_i = (int32_t)v;
        } else if (ncbor_text_is(k, kl, "step")) {
            if (ncbor_r_int(r, &v) != 0) { return -1; }
            d->step_i = (int32_t)v;
        } else if (ncbor_text_is(k, kl, "max_len")) {
            if (ncbor_r_int(r, &v) != 0 || v < 0 || v > 255) { return -1; }
            d->max_len = (uint8_t)v;
        } else if (ncbor_r_skip(r) != 0) {
            return -1;
        }
    }
    return d->key != NULL && d->label != NULL && has_kind ? 0 : -1;
}

/* in_place: the manifest stays where it is for as long as the def is used (it is in flash), so no copy of it is made. */
static ew_app_def *parse(arena *a, const uint8_t *blob, size_t len, int in_place, char *why, size_t whycap)
{
    ew_app_def *d = (ew_app_def *)aalloc(a, sizeof(*d));
    uint8_t *own = in_place ? NULL : (uint8_t *)aalloc(a, len);
    const uint8_t *copy = in_place ? blob : own;
    ncbor_r r;
    uint64_t pairs, i;
    int64_t v;
    int b, version_ok = 0;

    if (d == NULL || copy == NULL) {
        FAIL("manifest too large for memory");
    }
    if (own != NULL) {
        memcpy(own, blob, len);
    }
    d->version = "";
    d->rev = "";
    d->order = 100;
    d->chrome = EW_CHROME_FULL;
    ncbor_r_init(&r, blob, len);
    if (ncbor_r_map(&r, &pairs) != 0) {
        FAIL("manifest is not a map");
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ncbor_r_text(&r, &k, &kl) != 0) {
            FAIL("bad manifest key");
        }
        if (ncbor_text_is(k, kl, "v")) {
            if (ncbor_r_int(&r, &v) != 0 || v != 1) { FAIL("unknown manifest version"); }
            version_ok = 1;
        } else if (ncbor_text_is(k, kl, "id")) {
            if (read_text(&r, a, &d->id) != 0) { FAIL("bad id"); }
        } else if (ncbor_text_is(k, kl, "name")) {
            if (read_text(&r, a, &d->name) != 0) { FAIL("bad name"); }
        } else if (ncbor_text_is(k, kl, "mark")) {
            if (read_text(&r, a, &d->mark) != 0) { FAIL("bad mark"); }
        } else if (ncbor_text_is(k, kl, "version")) {
            if (read_text(&r, a, &d->version) != 0) { FAIL("bad version"); }
        } else if (ncbor_text_is(k, kl, "rev")) {
            if (read_text(&r, a, &d->rev) != 0) { FAIL("bad rev"); }
        } else if (ncbor_text_is(k, kl, "order")) {
            if (ncbor_r_int(&r, &v) != 0) { FAIL("bad order"); }
            d->order = (int)v;
        } else if (ncbor_text_is(k, kl, "heap")) {
            if (ncbor_r_int(&r, &v) != 0 || v < 0 || v > (int64_t)EW_SYS_MAX_HEAP_LIMIT) { FAIL("bad heap"); }
            d->heap_limit = (uint32_t)v;
        } else if (ncbor_text_is(k, kl, "system")) {
            if (ncbor_r_bool(&r, &b) != 0) { FAIL("bad system"); }
            d->system = b != 0;
        } else if (ncbor_text_is(k, kl, "hidden")) {
            if (ncbor_r_bool(&r, &b) != 0) { FAIL("bad hidden"); }
            d->hidden = b != 0;
        } else if (ncbor_text_is(k, kl, "chrome")) {
            if (ncbor_r_int(&r, &v) != 0 || v < 0 || v > 2) { FAIL("bad chrome"); }
            d->chrome = (uint8_t)v;
        } else if (ncbor_text_is(k, kl, "settings")) {
            if (read_raw(&r, copy, &d->settings, &d->settings_len) != 0) { FAIL("bad settings"); }
        } else if (ncbor_text_is(k, kl, "icon")) {
            const uint8_t *ic;
            size_t il;
            if (ncbor_r_bytes(&r, &ic, &il) != 0 || il != ICON_BYTES) { FAIL("bad icon"); }
            d->icon = copy + (ic - blob);
            d->icon_len = (uint16_t)il;
        } else if (ncbor_text_is(k, kl, "needs")) {
            uint64_t cnt, j;
            ew_app_need *ns;
            if (ncbor_r_array(&r, &cnt) != 0 || cnt > EW_MAX_NEEDS) { FAIL("too many needs"); }
            ns = (ew_app_need *)aalloc(a, (size_t)(cnt + 1u) * sizeof(*ns));
            if (ns == NULL) { FAIL("manifest too large for memory"); }
            for (j = 0; j < cnt; ++j) {
                if (parse_need(&r, a, copy, &ns[j]) != 0) { FAIL("bad need"); }
            }
            d->needs = ns;
            d->nneeds = (unsigned)cnt;
        } else if (ncbor_text_is(k, kl, "decls")) {
            uint64_t cnt, j;
            ew_setting_decl *ds;
            if (ncbor_r_array(&r, &cnt) != 0 || cnt > MAX_DECLS) { FAIL("too many settings"); }
            ds = (ew_setting_decl *)aalloc(a, (size_t)(cnt + 1u) * sizeof(*ds));
            if (ds == NULL) { FAIL("manifest too large for memory"); }
            for (j = 0; j < cnt; ++j) {
                if (parse_decl(&r, a, &ds[j]) != 0) { FAIL("bad setting declaration"); }
            }
            d->decls = ds;
            d->ndecls = (unsigned)cnt;
        } else if (ncbor_text_is(k, kl, "widget")) {
            uint64_t wp, j;
            if (ncbor_r_map(&r, &wp) != 0) { FAIL("bad widget"); }
            for (j = 0; j < wp; ++j) {
                const char *wk;
                size_t wl;
                if (ncbor_r_text(&r, &wk, &wl) != 0) { FAIL("bad widget"); }
                if (ncbor_text_is(wk, wl, "sizes")) {
                    if (ncbor_r_int(&r, &v) != 0 || v < 0 || v > 3) { FAIL("bad widget"); }
                    d->widget_sizes = (uint8_t)v;
                } else if (ncbor_text_is(wk, wl, "pass")) {
                    if (ncbor_r_bool(&r, &b) != 0) { FAIL("bad widget"); }
                    d->widget_pass = (uint8_t)(b != 0);
                } else if (ncbor_r_skip(&r) != 0) {
                    FAIL("bad widget");
                }
            }
        } else if (ncbor_text_is(k, kl, "refresh")) {
            uint64_t rp, j;
            if (ncbor_r_map(&r, &rp) != 0) { FAIL("bad refresh"); }
            for (j = 0; j < rp; ++j) {
                const char *rk;
                size_t rl;
                if (ncbor_r_text(&r, &rk, &rl) != 0 || (!ncbor_text_is(rk, rl, "min") && !ncbor_text_is(rk, rl, "max")) || ncbor_r_int(&r, &v) != 0 || v < 0) {
                    FAIL("bad refresh");
                }
                if (ncbor_text_is(rk, rl, "min")) { d->refresh_min_s = (uint32_t)v; } else { d->refresh_max_s = (uint32_t)v; }
            }
        } else if (ncbor_r_skip(&r) != 0) {          /* files、以後新增的欄位 */
            FAIL("bad manifest");
        }
    }
    if (!version_ok) {
        FAIL("manifest has no version");
    }
    if (d->id == NULL || d->name == NULL || d->mark == NULL) {
        FAIL("manifest lacks id, name or mark");
    }
    if (!ew_app_id_ok(d->id)) {
        FAIL("bad app id");
    }
    if (d->settings == NULL) {
        static const uint8_t empty_map[] = {0xa0};
        d->settings = empty_map;
        d->settings_len = 1;
    }
    if (a->bad) {
        FAIL("manifest too large for memory");
    }
    return d;
}

ew_app_def *ew_manifest_build(void *(*alloc)(void *, size_t), void (*release)(void *, void *), void *ctx, const uint8_t *blob, size_t len, int in_place, char *why, size_t whycap)
{
    const size_t tcap = len * 2u + 8192u;
    uint8_t *tmp = (uint8_t *)alloc(ctx, tcap);
    arena a = {tmp, tcap, 0, 0};
    ew_app_def *d;
    uint8_t *mem;

    if (tmp == NULL) {
        snprintf(why, whycap, "out of memory");
        return NULL;
    }
    d = parse(&a, blob, len, in_place, why, whycap);
    release(ctx, tmp);
    if (d == NULL) {
        return NULL;
    }
    mem = (uint8_t *)alloc(ctx, a.used);
    if (mem == NULL) {
        snprintf(why, whycap, "out of memory");
        return NULL;
    }
    {
        arena b = {mem, a.used, 0, 0};

        d = parse(&b, blob, len, in_place, why, whycap);
    }
    if (d == NULL) {
        release(ctx, mem);
    }
    return d;
}

/* ---- The arguments of sys.install */

static int path_ok(const char *p, size_t n)
{
    size_t i, seg = 0, depth = 1;

    if (n == 0 || n >= EW_INST_PATH_MAX) {
        return 0;
    }
    for (i = 0; i < n; ++i) {
        const char c = p[i];
        if (c == '/') {
            if (seg == 0 || ++depth > 3) {
                return 0;
            }
            seg = 0;
            continue;
        }
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '-' || (c == '.' && seg > 0))) {
            return 0;                        /* 段不能以點開頭：沒有 "." 與 ".."，也沒有隱藏檔 */
        }
        ++seg;
    }
    return seg > 0;
}

static int hex_nibble(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : (c >= 'a' && c <= 'f' ? c - 'a' + 10 : (c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1));
}

static int hex_to_sha(const char *h, size_t n, uint8_t out[32])
{
    size_t i;

    if (n != 64) {
        return -1;
    }
    for (i = 0; i < 32; ++i) {
        const int a = hex_nibble(h[2 * i]), b = hex_nibble(h[2 * i + 1]);
        if (a < 0 || b < 0) {
            return -1;
        }
        out[i] = (uint8_t)(a << 4 | b);
    }
    return 0;
}

static int parse_files(ncbor_r *r, ew_pkg_begin *a, char *why, size_t wc)
{
    uint64_t cnt, i;

    if (ncbor_r_array(r, &cnt) != 0 || cnt == 0 || cnt > EW_INST_MAX_FILES) {
        snprintf(why, wc, "bad_args: files (1 to %d)", EW_INST_MAX_FILES);
        return -1;
    }
    for (i = 0; i < cnt; ++i) {
        uint64_t pairs, j;
        ew_inst_file *f = &a->files[i];
        int have_p = 0, have_h = 0, have_n = 0;
        memset(f, 0, sizeof(*f));
        if (ncbor_r_map(r, &pairs) != 0) {
            snprintf(why, wc, "bad_args: files");
            return -1;
        }
        for (j = 0; j < pairs; ++j) {
            const char *k;
            size_t kl;
            if (ncbor_r_text(r, &k, &kl) != 0) {
                snprintf(why, wc, "bad_args: files");
                return -1;
            }
            if (ncbor_text_is(k, kl, "p")) {
                const char *v;
                size_t vl;
                if (ncbor_r_text(r, &v, &vl) != 0 || !path_ok(v, vl)) {
                    snprintf(why, wc, "bad_args: file path");
                    return -1;
                }
                memcpy(f->path, v, vl);
                f->path[vl] = '\0';
                have_p = 1;
            } else if (ncbor_text_is(k, kl, "n")) {
                int64_t v;
                if (ncbor_r_int(r, &v) != 0 || v < 0 || v > (int64_t)EW_INST_MAX_BYTES) {
                    snprintf(why, wc, "too_large: a file");
                    return -1;
                }
                f->size = (uint32_t)v;
                have_n = 1;
            } else if (ncbor_text_is(k, kl, "h")) {
                const char *v;
                size_t vl;
                if (ncbor_r_text(r, &v, &vl) != 0 || hex_to_sha(v, vl, f->sha) != 0) {
                    snprintf(why, wc, "bad_args: sha256");
                    return -1;
                }
                have_h = 1;
            } else if (ncbor_r_skip(r) != 0) {
                snprintf(why, wc, "bad_args: files");
                return -1;
            }
        }
        if (!have_p || !have_n || !have_h) {
            snprintf(why, wc, "bad_args: a file needs p, n and h");
            return -1;
        }
        a->total += f->size;
    }
    a->nfiles = (unsigned)cnt;
    if (a->total > EW_INST_MAX_BYTES) {
        snprintf(why, wc, "too_large: %u bytes (at most %u)", (unsigned)a->total, (unsigned)EW_INST_MAX_BYTES);
        return -1;
    }
    return 0;
}

static int parse_perms(ncbor_r *r, ew_pkg_begin *a)
{
    uint64_t pairs, i;

    if (ncbor_r_map(r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k, *v;
        size_t kl, vl;
        int p;
        if (ncbor_r_text(r, &k, &kl) != 0 || ncbor_r_text(r, &v, &vl) != 0 || (p = ew_perm_key(k, kl)) < 0) {
            return -1;
        }
        if (ncbor_text_is(v, vl, "auto")) {
            a->perms[p] = EW_PERM_AUTO;
        } else if (ncbor_text_is(v, vl, "ask")) {
            a->perms[p] = EW_PERM_ASK;
        } else if (ncbor_text_is(v, vl, "deny")) {
            a->perms[p] = EW_PERM_DENY;
        } else {
            return -1;
        }
    }
    return 0;
}

static int in_sequence_has(const ew_pkg_begin *a, const char *p)
{
    unsigned i;

    for (i = 0; i < a->nfiles; ++i) {
        if (strcmp(a->files[i].path, p) == 0) {
            return 1;
        }
    }
    return 0;
}

int ew_pkg_begin_parse(const uint8_t *args, size_t n, ew_pkg_begin *a, char *why, size_t wc)
{
    ncbor_r r;
    uint64_t pairs, i;
    unsigned k, seen = 0u;

    why[0] = '\0';
    memset(a, 0, sizeof(*a));
    a->target = EW_STORE_SD;
    for (k = 0; k < EW_PERM_COUNT; ++k) {
        a->perms[k] = -1;
    }
    ncbor_r_init(&r, args, n);
    if (ncbor_r_map(&r, &pairs) != 0) {
        snprintf(why, wc, "bad_args: need a map");
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        static const char *const KNOWN[] = {"id", "rev", "target", "perms", "files"};
        const char *key;
        size_t kl;
        if (ncbor_r_text(&r, &key, &kl) != 0) {
            snprintf(why, wc, "bad_args");
            break;
        }
        /* A key is given once. Every field below is filled as it is read, and `files` adds the sizes up while it replaces the list: given twice, the total was no longer the sum of
         * the files that were kept, and the bytes beyond them were written behind the last file (install.c, solo_pkg.c). */
        for (k = 0; k < sizeof(KNOWN) / sizeof(KNOWN[0]); ++k) {
            if (ncbor_text_is(key, kl, KNOWN[k])) {
                if ((seen & (1u << k)) != 0u) {
                    snprintf(why, wc, "bad_args: %s twice", KNOWN[k]);
                }
                seen |= 1u << k;
            }
        }
        if (why[0] != '\0') {
            break;
        }
        if (ncbor_text_is(key, kl, "id")) {
            const char *v;
            size_t vl;
            if (ncbor_r_text(&r, &v, &vl) != 0 || vl >= sizeof(a->id)) {
                snprintf(why, wc, "bad_args: id");
                break;
            }
            memcpy(a->id, v, vl);
        } else if (ncbor_text_is(key, kl, "rev")) {
            const char *v;
            size_t vl;
            if (ncbor_r_text(&r, &v, &vl) != 0 || vl >= sizeof(a->rev)) {
                snprintf(why, wc, "bad_args: rev");
                break;
            }
            memcpy(a->rev, v, vl);
        } else if (ncbor_text_is(key, kl, "target")) {
            const char *v;
            size_t vl;
            if (ncbor_r_text(&r, &v, &vl) != 0 || !(ncbor_text_is(v, vl, "sd") || ncbor_text_is(v, vl, "internal"))) {
                snprintf(why, wc, "bad_args: target is sd or internal");
                break;
            }
            a->target = ncbor_text_is(v, vl, "sd") ? EW_STORE_SD : EW_STORE_INTERNAL;
        } else if (ncbor_text_is(key, kl, "perms")) {
            if (parse_perms(&r, a) != 0) {
                snprintf(why, wc, "bad_args: perms");
                break;
            }
        } else if (ncbor_text_is(key, kl, "files")) {
            if (parse_files(&r, a, why, wc) != 0) {
                break;
            }
        } else if (ncbor_r_skip(&r) != 0) {
            snprintf(why, wc, "bad_args");
            break;
        }
    }
    if (why[0] == '\0' && !ew_app_id_ok(a->id)) {
        snprintf(why, wc, "bad_args: id");
    }
    if (why[0] == '\0' && (!in_sequence_has(a, "app.cbor") || !in_sequence_has(a, "main.lua"))) {
        snprintf(why, wc, "bad_args: a package has app.cbor and main.lua");
    }
    for (k = 0; why[0] == '\0' && k < a->nfiles; ++k) {
        unsigned j;
        for (j = k + 1; j < a->nfiles; ++j) {
            if (strcmp(a->files[k].path, a->files[j].path) == 0) {
                snprintf(why, wc, "bad_args: a file twice");
            }
        }
    }
    return why[0] == '\0' ? 0 : -1;
}

int ew_pkg_chunk_parse(const uint8_t *args, size_t n, int64_t *offset, const uint8_t **data, size_t *len, char *why, size_t wc)
{
    ncbor_r r;
    uint64_t pairs, i;

    ncbor_r_init(&r, args, n);
    if (ncbor_r_map(&r, &pairs) != 0) {
        snprintf(why, wc, "bad_args: need a map"); return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ncbor_r_text(&r, &k, &kl) != 0) {
            snprintf(why, wc, "bad_args"); return -1;
        }
        if (ncbor_text_is(k, kl, "offset")) {
            if (ncbor_r_int(&r, offset) != 0) { snprintf(why, wc, "bad_args: offset"); return -1; }
        } else if (ncbor_text_is(k, kl, "data")) {
            if (ncbor_r_bytes(&r, data, len) != 0) { snprintf(why, wc, "bad_args: data"); return -1; }
        } else if (ncbor_r_skip(&r) != 0) {
            snprintf(why, wc, "bad_args"); return -1;
        }
    }
    return 0;
}

int ew_pkg_arg_id(const uint8_t *args, size_t n, char *id, size_t cap)
{
    ncbor_r r;
    uint64_t pairs, i;

    id[0] = '\0';
    ncbor_r_init(&r, args, n);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ncbor_r_text(&r, &k, &kl) != 0) {
            return -1;
        }
        if (ncbor_text_is(k, kl, "id")) {
            const char *v;
            size_t vl;
            if (ncbor_r_text(&r, &v, &vl) != 0 || vl >= cap) {
                return -1;
            }
            memcpy(id, v, vl);
            id[vl] = '\0';
        } else if (ncbor_r_skip(&r) != 0) {
            return -1;
        }
    }
    return ew_app_id_ok(id) ? 0 : -1;
}

/* The manifest lists exactly the files that were received (path, size, sha256; app.cbor itself is not in the list) and has the revision of the request. */
int ew_pkg_files_match(const uint8_t *blob, size_t len, const ew_inst_file *files, unsigned nfiles, const char *rev, char *why, size_t wc)
{
    ncbor_r r;
    uint64_t pairs, i;
    unsigned listed = 0, k;
    int ok = 0;
    char mrev[EW_INST_REV_MAX] = "";
    int has_files = 0;

    ncbor_r_init(&r, blob, len);
    if (ncbor_r_map(&r, &pairs) != 0) {
        snprintf(why, wc, "bad_manifest");
        return -1;
    }
    ok = 1;
    for (i = 0; ok && i < pairs; ++i) {
        const char *k2;
        size_t kl;
        if (ncbor_r_text(&r, &k2, &kl) != 0) { ok = 0; break; }
        if (ncbor_text_is(k2, kl, "rev")) {
            const char *v;
            size_t vl;
            if (ncbor_r_text(&r, &v, &vl) != 0 || vl >= sizeof(mrev)) { ok = 0; break; }
            memcpy(mrev, v, vl);
            mrev[vl] = '\0';
        } else if (ncbor_text_is(k2, kl, "files")) {
            uint64_t cnt, j;
            has_files = 1;
            if (ncbor_r_array(&r, &cnt) != 0) { ok = 0; break; }
            for (j = 0; ok && j < cnt; ++j) {
                uint64_t fp, q;
                char path[EW_INST_PATH_MAX] = "";
                int64_t size = -1;
                uint8_t sha[32];
                int have_sha = 0;
                if (ncbor_r_map(&r, &fp) != 0) { ok = 0; break; }
                for (q = 0; q < fp; ++q) {
                    const char *fk;
                    size_t fl;
                    if (ncbor_r_text(&r, &fk, &fl) != 0) { ok = 0; break; }
                    if (ncbor_text_is(fk, fl, "p")) {
                        const char *v;
                        size_t vl;
                        if (ncbor_r_text(&r, &v, &vl) != 0 || vl >= sizeof(path)) { ok = 0; break; }
                        memcpy(path, v, vl);
                        path[vl] = '\0';
                    } else if (ncbor_text_is(fk, fl, "n")) {
                        if (ncbor_r_int(&r, &size) != 0) { ok = 0; break; }
                    } else if (ncbor_text_is(fk, fl, "h")) {
                        const char *v;
                        size_t vl;
                        if (ncbor_r_text(&r, &v, &vl) != 0 || hex_to_sha(v, vl, sha) != 0) { ok = 0; break; }
                        have_sha = 1;
                    } else if (ncbor_r_skip(&r) != 0) { ok = 0; break; }
                }
                if (ok) {
                    int found = 0;
                    for (k = 0; k < nfiles; ++k) {
                        const ew_inst_file *f = &files[k];
                        if (strcmp(f->path, path) == 0) {
                            found = have_sha && size == (int64_t)f->size && node_ct_equal(sha, f->sha, 32);
                            break;
                        }
                    }
                    if (!found) {
                        snprintf(why, wc, "bad_manifest: %s does not match what was sent", path);
                                        return -1;
                    }
                    ++listed;
                }
            }
        } else if (ncbor_r_skip(&r) != 0) {
            ok = 0;
        }
    }
    if (!ok || !has_files) {
        snprintf(why, wc, "bad_manifest");
        return -1;
    }
    if (listed + 1u != nfiles) {                         /* 收到的檔案 = 清單列的 + app.cbor 本身 */
        snprintf(why, wc, "bad_manifest: the file list and what was sent differ");
        return -1;
    }
    if (rev[0] != '\0' && strcmp(rev, mrev) != 0) {
        snprintf(why, wc, "bad_manifest: the revision differs from the request");
        return -1;
    }
    return 0;
}

/* ---- The permission classes: the one table of them. key: in the store, in the calls and in what the Hub is told; label: what the owner reads (settings, notices); contract: the permission class of a kind in
 * contract/capabilities.toml that asks for it ("" = not by the kind's class: a notification is asked for by the kind sys.notify, perm.c) */
static const struct { const char *key, *label, *contract; } k_perm[EW_PERM_COUNT] = {
    [EW_PERM_NET] = {"net", "連網路", "network"},
    [EW_PERM_NOTIFY] = {"notify", "發通知", ""},
    [EW_PERM_CONTROL] = {"control", "控制其他裝置", "control"},
    [EW_PERM_OVERLAY] = {"overlay", "疊在畫面上、看畫面", "overlay"},
    [EW_PERM_MIC] = {"mic", "麥克風", "mic"},
    [EW_PERM_SPEAKER] = {"speaker", "喇叭", "speaker"},
    [EW_PERM_CAMERA] = {"camera", "相機", "camera"},
};

const char *ew_perm_name(int perm)
{
    return perm >= 0 && perm < EW_PERM_COUNT ? k_perm[perm].key : "";
}

const char *ew_perm_label(int perm)
{
    return perm >= 0 && perm < EW_PERM_COUNT ? k_perm[perm].label : "";
}

int ew_perm_key(const char *key, size_t n)
{
    int i;
    for (i = 0; i < EW_PERM_COUNT; ++i) {
        if (strlen(k_perm[i].key) == n && memcmp(k_perm[i].key, key, n) == 0) {
            return i;
        }
    }
    return -1;
}

/* The permission class that using a kind asks for (the contract's category of the kind: control, network, overlay, mic, speaker; reading data asks for nothing): -1 = none. One table for the device and the Hub (hub/devbind.py). */
int ew_perm_of_kind(const char *kind)
{
    unsigned i;

    for (i = 0; i < ew_catalog_count; ++i) {
        if (strcmp(ew_catalog[i].kind, kind) == 0) {
            int p;

            for (p = 0; p < EW_PERM_COUNT; ++p) {
                if (k_perm[p].contract[0] != '\0' && strcmp(k_perm[p].contract, ew_catalog[i].permission) == 0) {
                    return p;
                }
            }
            return -1;
        }
    }
    return -1;
}
