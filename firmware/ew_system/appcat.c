/* app 目錄（catalog）：系統層認得的所有 app，和它們從哪裡來。
 *
 * 一個 app 的清單（app.cbor，runtime/app_manifest.py）有三個來源：韌體映像（ew_builtin_apps）、SD 卡與內建儲存的 apps/<id>/（ew_fs）。三個來源用同一支
 * 解析器（parse）讀成 ew_app_def，之後的啟動、綁定、權限、設定都不分來源。同名的 app 只有一個贏（better）：外部的版本要比內建的新才蓋過內建（韌體 OTA 帶來
 * 新的內建版本時，卡上舊的複本不會蓋掉它）；SD 與內建儲存都有時版本新的贏、一樣新就 SD。外部的 app 永遠不是系統 app：清單寫什麼都一樣（內建儲存與 SD 卡上的
 * 檔案不是韌體的一部分，不能自己拿到系統權限）。
 *
 * 誰動目錄：只有 ui task（啟動時 ew_appcat_scan、之後 ew_system_step 發現「儲存變了」或安裝完成時 ew_appcat_rescan）。def 與它的字串、陣列都在同一塊記憶體裡
 * （一塊配置，def 在最前面），換目錄時舊的整塊釋放；前景 app 若內容沒變就改指新的 def，變了或沒了就回首頁。
 */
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

static ew_app_def *parse(arena *a, const uint8_t *blob, size_t len, char *why, size_t whycap)
{
    ew_app_def *d = (ew_app_def *)aalloc(a, sizeof(*d));
    uint8_t *copy = (uint8_t *)aalloc(a, len);
    ncbor_r r;
    uint64_t pairs, i;
    int64_t v;
    int b, version_ok = 0;

    if (d == NULL || copy == NULL) {
        FAIL("manifest too large for memory");
    }
    memcpy(copy, blob, len);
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

/* 清單 → def。回傳的 def 在 *mem 這塊配置的最前面（釋放它就是釋放整塊）。 */
static ew_app_def *build(ew_system *s, const uint8_t *blob, size_t len, int src, const ew_app_pkg *pkg, char *why, size_t whycap)
{
    const size_t tcap = len * 2u + 8192u;
    uint8_t *tmp = (uint8_t *)ew_alloc(s, tcap);
    arena a = {tmp, tcap, 0, 0};
    ew_app_def *d;
    size_t need;

    if (tmp == NULL) {
        snprintf(why, whycap, "out of memory");
        return NULL;
    }
    d = parse(&a, blob, len, why, whycap);
    need = a.used;
    ew_free(s, tmp);
    if (d == NULL) {
        return NULL;
    }
    {
        uint8_t *mem = (uint8_t *)ew_alloc(s, need);
        arena b;
        if (mem == NULL) {
            snprintf(why, whycap, "out of memory");
            return NULL;
        }
        b.base = mem;
        b.cap = need;
        b.used = 0;
        b.bad = 0;
        d = parse(&b, blob, len, why, whycap);
        if (d == NULL) {
            ew_free(s, mem);
            return NULL;
        }
    }
    d->src = (uint8_t)src;
    if (src != EW_SRC_BUILTIN) {
        d->system = 0;                      /* 外部的 app 永遠不是系統 app */
    }
    if (pkg != NULL) {
        d->files = pkg->files;
        d->nfiles = pkg->nfiles;
    }
    return d;
}

/* ---- 目錄 */

const ew_app_def *ew_app_find(const ew_system *s, const char *id)
{
    unsigned i;

    for (i = 0; i < s->napps; ++i) {
        if (strcmp(s->apps[i]->id, id) == 0) {
            return s->apps[i];
        }
    }
    return NULL;
}

/* 別的 task（Hub 上的 app 經節點發布小工具的那個）問「有沒有這個 app」：換目錄的時候舊 def 才被釋放，兩邊都經 ew_lock */
int ew_app_exists(ew_system *s, const char *id)
{
    int found;

    ew_lock(s);
    found = ew_app_find(s, id) != NULL;
    ew_unlock(s);
    return found;
}

unsigned ew_app_count(const ew_system *s)
{
    return s->napps;
}

const ew_app_def *ew_app_at(const ew_system *s, unsigned i)
{
    return i < s->napps ? s->apps[i] : NULL;
}

/* 從某個儲存讀 apps/<name>/app.cbor 建 def（失敗回 NULL 並記一行 log）；清單裡的 id 要等於資料夾名 */
static ew_app_def *load_stored(ew_system *s, int store, const char *name)
{
    const ew_fs *fs = s->p.fs[store];
    char path[EW_APP_ID_MAX + 32], why[96];
    size_t len = 0;
    int is_dir = 0;
    uint8_t *buf;
    ew_app_def *d;

    snprintf(path, sizeof(path), "apps/%s/app.cbor", name);
    if (fs->stat(fs->ctx, path, &is_dir, &len) != 0 || is_dir || len == 0 || len > EW_MANIFEST_MAX) {
        ew_logf(s, "app %s on %s: no usable app.cbor", name, store == EW_STORE_SD ? "sd" : "internal");
        return NULL;
    }
    buf = (uint8_t *)ew_alloc(s, len);
    if (buf == NULL) {
        return NULL;
    }
    if (fs->read(fs->ctx, path, 0, buf, len, &len) != 0) {
        ew_free(s, buf);
        ew_logf(s, "app %s: cannot read app.cbor", name);
        return NULL;
    }
    d = build(s, buf, len, store + 1, NULL, why, sizeof(why));
    ew_free(s, buf);
    if (d == NULL) {
        ew_logf(s, "app %s: %s", name, why);
        return NULL;
    }
    if (strcmp(d->id, name) != 0) {
        ew_logf(s, "app %s: the manifest says %s", name, d->id);
        ew_free(s, d);
        return NULL;
    }
    snprintf(path, sizeof(path), "apps/%s.prev/app.cbor", name);
    d->has_prev = fs->stat(fs->ctx, path, &is_dir, &len) == 0 && !is_dir;
    return d;
}

typedef struct {
    char names[EW_MAX_APPS][EW_APP_ID_MAX];
    unsigned n;
} name_list;

static int collect(void *user, const char *name, int is_dir)
{
    name_list *l = (name_list *)user;

    if (is_dir && ew_app_id_ok(name) && l->n < EW_MAX_APPS) {          /* "<id>.new" 與 "<id>.prev" 有點，不是合法的 id：不會被當成 app */
        snprintf(l->names[l->n++], EW_APP_ID_MAX, "%s", name);
    }
    return 0;
}

/* b 要不要蓋過已經在目錄裡的 a（同一個 id）：內建的只有外部的版本比較新才被蓋；外部之間版本新的贏，一樣新先到的（SD）贏 */
static int better(const ew_app_def *b, const ew_app_def *a)
{
    return ew_ver_cmp(b->version, a->version) > 0;
}

static void sort_apps(const ew_app_def **v, unsigned n)
{
    unsigned i, j;

    for (i = 1; i < n; ++i) {
        const ew_app_def *x = v[i];
        for (j = i; j > 0 && (v[j - 1]->order > x->order || (v[j - 1]->order == x->order && strcmp(v[j - 1]->id, x->id) > 0)); --j) {
            v[j] = v[j - 1];
        }
        v[j] = x;
    }
}

/* 掃描全部來源，建出新的目錄（贏的 def 放進 out，回個數；輸家就地釋放） */
static unsigned scan_all(ew_system *s, const ew_app_def **out)
{
    unsigned n = 0, i, st;
    name_list *names = (name_list *)ew_alloc(s, sizeof(*names));
    char why[96];

    for (i = 0; i < ew_builtin_apps_count && n < EW_MAX_APPS; ++i) {
        ew_app_def *d = build(s, ew_builtin_apps[i].manifest, ew_builtin_apps[i].manifest_len, EW_SRC_BUILTIN, &ew_builtin_apps[i], why, sizeof(why));
        if (d == NULL) {
            ew_logf(s, "built-in app %u: %s", i, why);
        } else {
            out[n++] = d;
        }
    }
    for (st = 0; names != NULL && st < EW_STORE_COUNT; ++st) {
        const ew_fs *fs = s->p.fs[st];
        unsigned k;
        if (fs == NULL || fs->present == NULL || !fs->present(fs->ctx)) {
            continue;
        }
        names->n = 0;
        if (fs->list(fs->ctx, "apps", collect, names) != 0) {
            continue;
        }
        for (k = 0; k < names->n; ++k) {
            ew_app_def *d = load_stored(s, (int)st, names->names[k]);
            unsigned j;
            int dup = 0;
            if (d == NULL) {
                continue;
            }
            for (j = 0; j < n; ++j) {
                if (strcmp(out[j]->id, d->id) == 0) {
                    dup = 1;
                    if (better(d, out[j])) {
                        ew_free(s, (void *)out[j]);
                        out[j] = d;
                    } else {
                        ew_free(s, d);
                    }
                    break;
                }
            }
            if (!dup) {
                if (n < EW_MAX_APPS) {
                    out[n++] = d;
                } else {
                    ew_free(s, d);
                }
            }
        }
    }
    ew_free(s, names);
    sort_apps(out, n);
    return n;
}

int ew_appcat_check(ew_system *s, const uint8_t *blob, size_t len, const char *id, char *why, size_t wc)
{
    ew_app_def *d = build(s, blob, len, EW_SRC_SD, NULL, why, wc);
    int ok;

    if (d == NULL) {
        return -1;
    }
    ok = strcmp(d->id, id) == 0;
    if (!ok) {
        snprintf(why, wc, "bad_manifest: the manifest is for %.28s", d->id);
    }
    ew_free(s, d);
    return ok ? 0 : -1;
}

void ew_appcat_scan(ew_system *s)
{
    s->napps = scan_all(s, s->apps);
    s->apps_dirty = 0;
}

void ew_appcat_free(ew_system *s)
{
    unsigned i;

    for (i = 0; i < s->napps; ++i) {
        ew_free(s, (void *)s->apps[i]);
    }
    s->napps = 0;
}

static int same_content(const ew_app_def *a, const ew_app_def *b)
{
    return a->src == b->src && strcmp(a->version, b->version) == 0 && strcmp(a->rev, b->rev) == 0 && a->has_prev == b->has_prev;
}

/* 儲存變了、安裝完成：重新掃描。前景 app 內容沒變就改指新的 def；變了或沒了就停掉、回首頁（回首頁要等新目錄換好）。 */
void ew_appcat_rescan(ew_system *s)
{
    ew_overlay_close(s, "apps");        /* the foreground app may be replaced or gone after the scan: an overlay never keeps a parked app that could be (overlay.c) */
    const ew_app_def *fresh[EW_MAX_APPS];
    const ew_app_def *old[EW_MAX_APPS];
    unsigned nold = s->napps, nnew, i;
    int go_home = 0;
    char why_id[EW_APP_ID_MAX] = "";

    s->apps_dirty = 0;
    memcpy(old, s->apps, sizeof(old[0]) * nold);
    nnew = scan_all(s, fresh);
    if (s->fg_kind == EW_FG_APP && s->fg_def != NULL) {
        const ew_app_def *cur = s->fg_def, *now = NULL;
        for (i = 0; i < nnew; ++i) {
            if (strcmp(fresh[i]->id, cur->id) == 0) {
                now = fresh[i];
            }
        }
        if (now != NULL && same_content(now, cur)) {
            s->fg_def = now;
        } else {
            snprintf(why_id, sizeof(why_id), "%s", cur->id);
            go_home = 1;
            ew_fg_stop(s);                        /* 舊的 def 還在（下面才釋放）：先把 app 停乾淨 */
        }
    }
    ew_lock(s);
    memcpy(s->apps, fresh, sizeof(fresh[0]) * nnew);
    s->napps = nnew;
    for (i = 0; i < nold; ++i) {
        ew_free(s, (void *)old[i]);
    }
    ew_unlock(s);
    s->pass_i = 0;
    s->pass_active = 0;
    ew_widgets_declare(s);                        /* 新裝的 app 宣告了小工具就先佔一格 */
    if (go_home) {
        ew_fg_go_home(s, NULL);
    }
    ew_res_dirty(s);                              /* 量好的大小作廢（resources.c）；量到一半的從頭來 */
    ew_logf(s, "apps: %u known after a rescan", nnew);
}

void ew_system_storage_changed(ew_system *s)
{
    ew_lock(s);
    s->apps_dirty = 1;
    ew_unlock(s);
    if (s->p.wake != NULL) {
        s->p.wake(s->p.ctx);
    }
}

/* ---- 檔案（rt_load 用）：外部的 app 從它的儲存讀；內嵌檔不經這裡 */
int ew_app_file_path(const ew_app_def *d, const char *rel, char *out, size_t cap)
{
    const char *p;

    if (rel[0] == '\0' || rel[0] == '/') {
        return -1;
    }
    for (p = rel; *p != '\0'; ++p) {
        if (p[0] == '.' && p[1] == '.') {
            return -1;
        }
    }
    return snprintf(out, cap, "apps/%s/%s", d->id, rel) < (int)cap ? 0 : -1;
}

int ew_system_app_info(const ew_system *s, unsigned i, ew_app_info *out)
{
    const ew_app_def *d = ew_app_at(s, i);

    if (d == NULL) {
        return 0;
    }
    out->id = d->id;
    out->version = d->version;
    out->rev = d->rev;
    out->src = d->src;
    out->system = d->system;
    out->hidden = d->hidden;
    out->has_prev = d->has_prev;
    return 1;
}
