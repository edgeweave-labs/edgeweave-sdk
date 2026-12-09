/* sys.install：Hub 推送安裝、更新、退回、移除 app（見裝置的 app 設計文件）。
 *
 * 流程（安裝不是韌體 OTA：不碰任何 app 分區，只寫 app 資料夾）：
 *   begin   Hub 說要裝哪個 app（id、版本識別、目標儲存、檔案清單：路徑、大小、sha256、權限）。裝置選儲存（SD 不在才退回內建儲存）、清掉舊的暫存，建 apps/<id>.new/。
 *   chunk   依 offset 順序送檔案內容（所有檔案接成一條串流）；每個檔案收滿就驗 sha256，不對整個安裝作廢（暫存資料夾刪掉，原本的 app 一個位元組都沒動）。
 *   commit  全部收齊、清單（app.cbor）解析得出來、清單列的檔案和收到的一一對得上（大小與 sha256）才排進請求；真正換上由 ui task 在下一輪做：
 *           <id> → <id>.prev（先刪舊的 .prev），<id>.new → <id>；另一個儲存上同名的複本移掉（一個 app 只住一處）；重掃目錄；套用權限；發一則通知。
 *   remove／rollback  同樣只排請求、由 ui task 做；rollback 把 <id> 和 <id>.prev 對調（再退一次就回到新版）。
 *   status  進度與最後一次動作的結果（Hub 輪詢它；做完的結果一直留到下一次 begin 或動作）。
 *   list    裝置上每個 app（含內建）的 id、版本、版本識別、儲存、有沒有上一版：Hub 的紀錄只從這份讀回來的事實更新。
 *
 * 執行緒：begin／chunk／commit／status／list 在 net task（node_core 的 ext_call，持有 node 的鎖）：寫暫存資料夾，不碰 app 目錄與 Lua；改 app 目錄與目錄表的事
 * 只有 ui task 做（ew_install_step）。兩邊共用的狀態（state、op、結果）由 ew_lock 保護；檔案 I/O 不在鎖裡。
 * 開機時 ew_install_recover 收拾上次中斷留下的 .new／.swap（見那裡的規則）。
 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"
#include "node_sha256.h"


static const char *const k_state_name[] = {"idle", "staging", "ready", "queued", "running", "done", "failed"};
static const char *const k_op_name[] = {"", "install", "remove", "rollback"};
static const char *const k_store_name[] = {"sd", "internal"};

/* ---- 回覆 */

static int put_map_begin(ncbor_w *w, uint8_t *out, size_t cap, unsigned pairs)
{
    ncbor_w_init(w, out, cap);
    ncbor_w_map(w, pairs);
    return 0;
}

static int finish(ncbor_w *w, size_t *out_len)
{
    if (w->overflow) {
        return -1;
    }
    *out_len = w->len;
    return 0;
}

static int reply_error(uint8_t *out, size_t cap, size_t *out_len, const char *error)
{
    ncbor_w w;

    put_map_begin(&w, out, cap, 2);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 0);
    ncbor_w_text(&w, "error");
    ncbor_w_text(&w, error);
    return finish(&w, out_len);
}

/* ---- 路徑 */
#define PATHBUF 192                          /* "apps/<id>.new/<相對路徑>" 放得下的暫存（id 最長 27、相對路徑最長 47） */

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

static int exists(const ew_fs *fs, const char *path)
{
    int is_dir;
    size_t n;

    return fs->stat(fs->ctx, path, &is_dir, &n) == 0;
}

/* ---- 刪整棵（先刪裡面的）；一次最多列幾個名字，沒刪乾淨就再列 */
typedef struct {
    char n[16][EW_INST_PATH_MAX];
    unsigned c;
} name_batch;

static int batch_add(void *user, const char *name, int is_dir)
{
    name_batch *b = (name_batch *)user;

    (void)is_dir;
    if (b->c < 16 && strlen(name) < EW_INST_PATH_MAX) {
        snprintf(b->n[b->c++], EW_INST_PATH_MAX, "%s", name);
    }
    return b->c >= 16;
}

static int rm_tree(const ew_fs *fs, const char *path, int depth)
{
    int is_dir = 0, round;
    size_t n = 0;

    if (fs->stat(fs->ctx, path, &is_dir, &n) != 0) {
        return 0;                            /* 本來就沒有 */
    }
    if (!is_dir) {
        return fs->remove(fs->ctx, path);
    }
    if (depth > 6) {
        return -1;
    }
    for (round = 0; round < 8; ++round) {
        name_batch b;
        unsigned i;
        b.c = 0;
        if (fs->list(fs->ctx, path, batch_add, &b) != 0 || b.c == 0) {
            break;
        }
        for (i = 0; i < b.c; ++i) {
            char sub[PATHBUF];
            snprintf(sub, sizeof(sub), "%s/%s", path, b.n[i]);
            if (rm_tree(fs, sub, depth + 1) != 0) {
                return -1;
            }
        }
    }
    return fs->remove(fs->ctx, path);
}

/* ---- 開機收拾：上次中斷在安裝、退回的中間留下的資料夾
 *   <id>.swap  退回做到一半：<id> 不見了就把它放回 <id>；<id> 在、<id>.prev 不見了就把它放回 <id>.prev；都在就刪掉它。
 *   <id> 不見了（安裝換到一半）：<id>.new 收齊了（有 app.cbor）就換上；否則 <id>.prev 在就放回。
 *   剩下的 <id>.new 是沒做完的暫存，刪掉。 */
static int has_suffix(const char *s, const char *suf)
{
    const size_t a = strlen(s), b = strlen(suf);

    return a > b && strcmp(s + a - b, suf) == 0;
}

static void recover_store(ew_system *s, const ew_fs *fs)
{
    name_batch b;
    unsigned i;
    char base[PATHBUF], p1[PATHBUF + 16], p2[PATHBUF + 16];

    b.c = 0;
    if (fs->list(fs->ctx, "apps", batch_add, &b) != 0) {
        return;
    }
    for (i = 0; i < b.c; ++i) {
        const char *name = b.n[i];
        size_t blen;
        if (!has_suffix(name, ".swap") && !has_suffix(name, ".new")) {
            continue;
        }
        blen = strlen(name) - (has_suffix(name, ".swap") ? 5u : 4u);
        snprintf(base, sizeof(base), "apps/%.*s", (int)blen, name);
        if (has_suffix(name, ".swap")) {
            snprintf(p1, sizeof(p1), "%s.prev", base);
            snprintf(p2, sizeof(p2), "apps/%s", name);
            if (!exists(fs, base)) {
                (void)fs->rename(fs->ctx, p2, base);
            } else if (!exists(fs, p1)) {
                (void)fs->rename(fs->ctx, p2, p1);
            } else {
                (void)rm_tree(fs, p2, 0);
            }
            ew_logf(s, "install: recovered %s", name);
        }
    }
    b.c = 0;
    if (fs->list(fs->ctx, "apps", batch_add, &b) != 0) {
        return;
    }
    for (i = 0; i < b.c; ++i) {
        const char *name = b.n[i];
        if (!has_suffix(name, ".new")) {
            continue;
        }
        snprintf(base, sizeof(base), "apps/%.*s", (int)(strlen(name) - 4u), name);
        snprintf(p2, sizeof(p2), "apps/%s", name);
        snprintf(p1, sizeof(p1), "%s.prev", base);
        if (!exists(fs, base)) {
            char man[PATHBUF + 32];
            snprintf(man, sizeof(man), "%s/app.cbor", p2);
            if (exists(fs, man) && fs->rename(fs->ctx, p2, base) == 0) {
                ew_logf(s, "install: finished the install of %s that was cut short", name);
                continue;
            }
            if (exists(fs, p1) && fs->rename(fs->ctx, p1, base) == 0) {
                ew_logf(s, "install: put back the previous version of %s", name);
            }
        }
        (void)rm_tree(fs, p2, 0);
        ew_logf(s, "install: removed the unfinished %s", name);
    }
}

void ew_install_recover(ew_system *s)
{
    unsigned st;

    for (st = 0; st < EW_STORE_COUNT; ++st) {
        const ew_fs *fs = s->p.fs[st];
        if (fs != NULL && fs->present != NULL && fs->present(fs->ctx)) {
            recover_store(s, fs);
        }
    }
}

/* ---- begin */

static void staging_path(const ew_system *s, char *out, size_t cap, const char *rel)
{
    if (rel != NULL) {
        snprintf(out, cap, "apps/%s.new/%s", s->inst.id, rel);
    } else {
        snprintf(out, cap, "apps/%s.new", s->inst.id);
    }
}

static const ew_fs *store_fs(const ew_system *s, int st)
{
    const ew_fs *fs = st >= 0 && st < EW_STORE_COUNT ? s->p.fs[st] : NULL;

    return fs != NULL && fs->present != NULL && fs->present(fs->ctx) ? fs : NULL;
}

/* 暫存丟掉（呼叫時不能持有鎖） */
static void drop_staging(ew_system *s)
{
    const ew_fs *fs = store_fs(s, s->inst.store);
    char p[PATHBUF];

    if (fs != NULL && s->inst.id[0] != '\0') {
        staging_path(s, p, sizeof(p), NULL);
        (void)rm_tree(fs, p, 0);
    }
}

static void set_failed_locked(ew_system *s, const char *op, const char *why)
{
    s->inst.state = INST_FAILED;
    snprintf(s->inst.res_op, sizeof(s->inst.res_op), "%s", op);
    snprintf(s->inst.res_id, sizeof(s->inst.res_id), "%s", s->inst.id);
    snprintf(s->inst.error, sizeof(s->inst.error), "%s", why);
}

static void fail_staging(ew_system *s, const char *why)
{
    ew_lock(s);
    set_failed_locked(s, "install", why);
    ew_unlock(s);
    drop_staging(s);
}

/* begin 的參數 */
typedef struct {
    char id[EW_APP_ID_MAX];
    char rev[EW_INST_REV_MAX];
    int target;                              /* EW_STORE_SD 或 EW_STORE_INTERNAL */
    int perms[EW_PERM_COUNT];                /* -1＝不指定（先問我） */
    ew_inst_file files[EW_INST_MAX_FILES];
    unsigned nfiles;
    uint32_t total;
} begin_args;

static int parse_files(ncbor_r *r, begin_args *a, char *why, size_t wc)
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

static int parse_perms(ncbor_r *r, begin_args *a)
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

static int in_sequence_has(const begin_args *a, const char *p)
{
    unsigned i;

    for (i = 0; i < a->nfiles; ++i) {
        if (strcmp(a->files[i].path, p) == 0) {
            return 1;
        }
    }
    return 0;
}

/* 跳過大小是 0 的檔案、把剛收滿的檔案收尾：建空檔、驗 sha256、換下一個。回 0＝正常，-1＝sha256 不對（why 填原因） */
static int advance(ew_system *s, const ew_fs *fs, char *why, size_t wc)
{
    ew_inst *in = &s->inst;

    while (in->cur < in->nfiles) {
        ew_inst_file *f = &in->files[in->cur];
        uint8_t digest[32];
        if (f->got < f->size) {
            return 0;
        }
        if (f->size == 0) {
            char p[PATHBUF];
            staging_path(s, p, sizeof(p), f->path);
            if (fs->write(fs->ctx, p, 0, "", 0) != 0) {
                snprintf(why, wc, "write_failed: %s", f->path);
                return -1;
            }
            node_sha256_init(&in->sha);
        }
        node_sha256_final(&in->sha, digest);
        if (!node_ct_equal(digest, f->sha, 32)) {
            snprintf(why, wc, "bad_sha: %s", f->path);
            return -1;
        }
        ++in->cur;
        node_sha256_init(&in->sha);
    }
    return 0;
}

static int mkdirs_for(ew_system *s, const ew_fs *fs, const char *rel)
{
    char dir[PATHBUF];
    const char *slash;
    size_t pre = (size_t)snprintf(dir, sizeof(dir), "apps/%s.new", s->inst.id);

    for (slash = strchr(rel, '/'); slash != NULL; slash = strchr(slash + 1, '/')) {
        snprintf(dir + pre, sizeof(dir) - pre, "/%.*s", (int)(slash - rel), rel);
        if (fs->mkdir(fs->ctx, dir) != 0) {
            return -1;
        }
    }
    return 0;
}

static int m_begin(ew_system *s, const uint8_t *args, size_t n, uint8_t *out, size_t cap, size_t *out_len)
{
    begin_args *a;
    ncbor_r r;
    uint64_t pairs, i;
    char why[96] = "";
    int st, fallback = 0;
    const ew_fs *fs;
    unsigned k;
    uint32_t now = s->p.now_ms(s->p.ctx);

    a = (begin_args *)ew_alloc(s, sizeof(*a));
    if (a == NULL) {
        return reply_error(out, cap, out_len, "busy: out of memory");
    }
    memset(a, 0, sizeof(*a));
    a->target = EW_STORE_SD;
    for (k = 0; k < EW_PERM_COUNT; ++k) {
        a->perms[k] = -1;
    }
    ncbor_r_init(&r, args, n);
    if (ncbor_r_map(&r, &pairs) != 0) {
        ew_free(s, a);
        return reply_error(out, cap, out_len, "bad_args: need a map");
    }
    for (i = 0; i < pairs; ++i) {
        const char *key;
        size_t kl;
        if (ncbor_r_text(&r, &key, &kl) != 0) {
            snprintf(why, sizeof(why), "bad_args");
            break;
        }
        if (ncbor_text_is(key, kl, "id")) {
            const char *v;
            size_t vl;
            if (ncbor_r_text(&r, &v, &vl) != 0 || vl >= sizeof(a->id)) {
                snprintf(why, sizeof(why), "bad_args: id");
                break;
            }
            memcpy(a->id, v, vl);
        } else if (ncbor_text_is(key, kl, "rev")) {
            const char *v;
            size_t vl;
            if (ncbor_r_text(&r, &v, &vl) != 0 || vl >= sizeof(a->rev)) {
                snprintf(why, sizeof(why), "bad_args: rev");
                break;
            }
            memcpy(a->rev, v, vl);
        } else if (ncbor_text_is(key, kl, "target")) {
            const char *v;
            size_t vl;
            if (ncbor_r_text(&r, &v, &vl) != 0 || !(ncbor_text_is(v, vl, "sd") || ncbor_text_is(v, vl, "internal"))) {
                snprintf(why, sizeof(why), "bad_args: target is sd or internal");
                break;
            }
            a->target = ncbor_text_is(v, vl, "sd") ? EW_STORE_SD : EW_STORE_INTERNAL;
        } else if (ncbor_text_is(key, kl, "perms")) {
            if (parse_perms(&r, a) != 0) {
                snprintf(why, sizeof(why), "bad_args: perms");
                break;
            }
        } else if (ncbor_text_is(key, kl, "files")) {
            if (parse_files(&r, a, why, sizeof(why)) != 0) {
                break;
            }
        } else if (ncbor_r_skip(&r) != 0) {
            snprintf(why, sizeof(why), "bad_args");
            break;
        }
    }
    if (why[0] == '\0' && !ew_app_id_ok(a->id)) {
        snprintf(why, sizeof(why), "bad_args: id");
    }
    if (why[0] == '\0' && (!in_sequence_has(a, "app.cbor") || !in_sequence_has(a, "main.lua"))) {
        snprintf(why, sizeof(why), "bad_args: a package has app.cbor and main.lua");
    }
    for (k = 0; why[0] == '\0' && k < a->nfiles; ++k) {
        unsigned j;
        for (j = k + 1; j < a->nfiles; ++j) {
            if (strcmp(a->files[k].path, a->files[j].path) == 0) {
                snprintf(why, sizeof(why), "bad_args: a file twice");
            }
        }
    }
    if (why[0] != '\0') {
        ew_free(s, a);
        return reply_error(out, cap, out_len, why);
    }
    /* 儲存：要的那個在就用，SD 不在才退回內建儲存；內建儲存要的卻不在就是沒有地方放 */
    st = a->target;
    fs = store_fs(s, st);
    if (fs == NULL && st == EW_STORE_SD) {
        st = EW_STORE_INTERNAL;
        fs = store_fs(s, st);
        fallback = 1;
    }
    if (fs == NULL) {
        ew_free(s, a);
        return reply_error(out, cap, out_len, "no_storage: no storage to install to");
    }
    ew_lock(s);
    if (s->inst.state == INST_QUEUED || s->inst.state == INST_RUNNING ||
        (s->inst.state == INST_STAGING && (uint32_t)(now - s->inst.last_ms) < EW_INST_IDLE_MS)) {
        ew_unlock(s);
        ew_free(s, a);
        return reply_error(out, cap, out_len, "busy: another install is in progress");
    }
    ew_unlock(s);
    if (s->inst.state == INST_STAGING || s->inst.state == INST_READY) {
        drop_staging(s);                         /* 上一次沒做完、閒置太久的暫存 */
    }
    ew_lock(s);
    memset(&s->inst.files, 0, sizeof(s->inst.files));
    memcpy(s->inst.files, a->files, sizeof(a->files));
    s->inst.nfiles = a->nfiles;
    s->inst.total = a->total;
    s->inst.received = 0;
    s->inst.cur = 0;
    snprintf(s->inst.id, sizeof(s->inst.id), "%s", a->id);
    snprintf(s->inst.rev, sizeof(s->inst.rev), "%s", a->rev);
    memcpy(s->inst.perms, a->perms, sizeof(s->inst.perms));
    s->inst.store = st;
    s->inst.state = INST_STAGING;
    s->inst.last_ms = now;
    s->inst.error[0] = '\0';
    s->inst.res_op[0] = '\0';
    node_sha256_init(&s->inst.sha);
    ew_unlock(s);
    ew_free(s, a);
    {
        char p[PATHBUF];
        staging_path(s, p, sizeof(p), NULL);
        (void)rm_tree(fs, p, 0);
        (void)fs->mkdir(fs->ctx, "apps");
        if (fs->mkdir(fs->ctx, p) != 0) {
            fail_staging(s, "write_failed: cannot make the staging folder");
            return reply_error(out, cap, out_len, "write_failed: cannot make the staging folder");
        }
        if (advance(s, fs, why, sizeof(why)) != 0) {
            fail_staging(s, why);
            return reply_error(out, cap, out_len, why);
        }
    }
    {
        ncbor_w w;
        put_map_begin(&w, out, cap, 4);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        ncbor_w_text(&w, "store");
        ncbor_w_text(&w, k_store_name[st]);
        ncbor_w_text(&w, "fallback");
        ncbor_w_bool(&w, fallback);
        ncbor_w_text(&w, "chunk_max");
        ncbor_w_uint(&w, EW_INST_CHUNK_MAX);
        return finish(&w, out_len);
    }
}

/* ---- chunk */

static int m_chunk(ew_system *s, const uint8_t *args, size_t n, uint8_t *out, size_t cap, size_t *out_len)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t offset = -1;
    const uint8_t *data = NULL;
    size_t dlen = 0, done = 0;
    const ew_fs *fs;
    char why[64] = "";
    ew_inst *in = &s->inst;

    ncbor_r_init(&r, args, n);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return reply_error(out, cap, out_len, "bad_args: need a map");
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ncbor_r_text(&r, &k, &kl) != 0) {
            return reply_error(out, cap, out_len, "bad_args");
        }
        if (ncbor_text_is(k, kl, "offset")) {
            if (ncbor_r_int(&r, &offset) != 0) { return reply_error(out, cap, out_len, "bad_args: offset"); }
        } else if (ncbor_text_is(k, kl, "data")) {
            if (ncbor_r_bytes(&r, &data, &dlen) != 0) { return reply_error(out, cap, out_len, "bad_args: data"); }
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(out, cap, out_len, "bad_args");
        }
    }
    ew_lock(s);
    if (in->state != INST_STAGING) {
        ew_unlock(s);
        return reply_error(out, cap, out_len, "not_started: begin first");
    }
    if (data == NULL || offset != (int64_t)in->received || dlen > EW_INST_CHUNK_MAX || in->received + dlen > in->total) {
        ew_unlock(s);
        return reply_error(out, cap, out_len, "bad_chunk: offset or length does not match the progress");
    }
    in->last_ms = s->p.now_ms(s->p.ctx);
    ew_unlock(s);
    fs = store_fs(s, in->store);
    if (fs == NULL) {
        fail_staging(s, "no_storage: the storage went away");
        return reply_error(out, cap, out_len, "no_storage: the storage went away");
    }
    while (done < dlen) {
        ew_inst_file *f = &in->files[in->cur];
        const size_t take = dlen - done < (size_t)(f->size - f->got) ? dlen - done : (size_t)(f->size - f->got);
        char p[PATHBUF];
        staging_path(s, p, sizeof(p), f->path);
        if (f->got == 0 && mkdirs_for(s, fs, f->path) != 0) {
            snprintf(why, sizeof(why), "write_failed: %s", f->path);
            break;
        }
        if (fs->write(fs->ctx, p, f->got, data + done, take) != 0) {
            snprintf(why, sizeof(why), "write_failed: %s", f->path);
            break;
        }
        node_sha256_update(&in->sha, data + done, take);
        f->got += (uint32_t)take;
        done += take;
        if (advance(s, fs, why, sizeof(why)) != 0) {
            break;
        }
    }
    if (why[0] != '\0') {
        fail_staging(s, why);
        return reply_error(out, cap, out_len, why);
    }
    ew_lock(s);
    in->received += (uint32_t)dlen;
    if (in->received == in->total && in->cur == in->nfiles) {
        in->state = INST_READY;
    }
    ew_unlock(s);
    {
        ncbor_w w;
        put_map_begin(&w, out, cap, 2);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        ncbor_w_text(&w, "received");
        ncbor_w_uint(&w, in->received);
        return finish(&w, out_len);
    }
}

/* ---- commit：收齊了才排進請求；清單要讀得懂、id 對、列的檔案和收到的一一對得上 */

static int manifest_matches(ew_system *s, const ew_fs *fs, char *why, size_t wc)
{
    char p[PATHBUF];
    size_t len = 0;
    uint8_t *buf;
    ncbor_r r;
    uint64_t pairs, i;
    unsigned listed = 0, k;
    int ok = 0;
    char mrev[EW_INST_REV_MAX] = "";
    int has_files = 0;

    staging_path(s, p, sizeof(p), "app.cbor");
    {
        int is_dir = 0;
        if (fs->stat(fs->ctx, p, &is_dir, &len) != 0 || is_dir || len == 0 || len > EW_MANIFEST_MAX) {
            snprintf(why, wc, "bad_manifest: app.cbor");
            return -1;
        }
    }
    buf = (uint8_t *)ew_alloc(s, len);
    if (buf == NULL || fs->read(fs->ctx, p, 0, buf, len, &len) != 0) {
        ew_free(s, buf);
        snprintf(why, wc, "busy: cannot read the manifest");
        return -1;
    }
    if (ew_appcat_check(s, buf, len, s->inst.id, why, wc) != 0) {
        ew_free(s, buf);
        return -1;
    }
    ncbor_r_init(&r, buf, len);
    if (ncbor_r_map(&r, &pairs) != 0) {
        ew_free(s, buf);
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
                    for (k = 0; k < s->inst.nfiles; ++k) {
                        const ew_inst_file *f = &s->inst.files[k];
                        if (strcmp(f->path, path) == 0) {
                            found = have_sha && size == (int64_t)f->size && node_ct_equal(sha, f->sha, 32);
                            break;
                        }
                    }
                    if (!found) {
                        snprintf(why, wc, "bad_manifest: %s does not match what was sent", path);
                        ew_free(s, buf);
                        return -1;
                    }
                    ++listed;
                }
            }
        } else if (ncbor_r_skip(&r) != 0) {
            ok = 0;
        }
    }
    ew_free(s, buf);
    if (!ok || !has_files) {
        snprintf(why, wc, "bad_manifest");
        return -1;
    }
    if (listed + 1u != s->inst.nfiles) {                         /* 收到的檔案 = 清單列的 + app.cbor 本身 */
        snprintf(why, wc, "bad_manifest: the file list and what was sent differ");
        return -1;
    }
    if (s->inst.rev[0] != '\0' && strcmp(s->inst.rev, mrev) != 0) {
        snprintf(why, wc, "bad_manifest: the revision differs from the request");
        return -1;
    }
    return 0;
}

static int m_commit(ew_system *s, uint8_t *out, size_t cap, size_t *out_len)
{
    const ew_fs *fs;
    char why[96] = "";

    ew_lock(s);
    if (s->inst.state != INST_READY) {
        const int staging = s->inst.state == INST_STAGING;
        ew_unlock(s);
        return reply_error(out, cap, out_len, staging ? "incomplete: not every byte arrived" : "not_started: begin first");
    }
    ew_unlock(s);
    fs = store_fs(s, s->inst.store);
    if (fs == NULL) {
        fail_staging(s, "no_storage: the storage went away");
        return reply_error(out, cap, out_len, "no_storage: the storage went away");
    }
    if (manifest_matches(s, fs, why, sizeof(why)) != 0) {
        fail_staging(s, why);
        return reply_error(out, cap, out_len, why);
    }
    ew_lock(s);
    s->inst.op = OP_INSTALL;
    s->inst.state = INST_QUEUED;
    ew_unlock(s);
    if (s->p.wake != NULL) {
        s->p.wake(s->p.ctx);
    }
    {
        ncbor_w w;
        put_map_begin(&w, out, cap, 2);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        ncbor_w_text(&w, "queued");
        ncbor_w_bool(&w, 1);
        return finish(&w, out_len);
    }
}

static int m_abort(ew_system *s, uint8_t *out, size_t cap, size_t *out_len)
{
    ncbor_w w;

    ew_lock(s);
    if (s->inst.state == INST_STAGING || s->inst.state == INST_READY) {
        s->inst.state = INST_IDLE;
        ew_unlock(s);
        drop_staging(s);
    } else {
        ew_unlock(s);                                  /* 排好或正在換上的不能中途取消 */
    }
    put_map_begin(&w, out, cap, 1);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    return finish(&w, out_len);
}

/* ---- remove、rollback：只排請求 */

static int arg_id(const uint8_t *args, size_t n, char *id, size_t cap)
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

/* id 目前贏的那一份外部複本的資訊（在目錄表裡，經 ew_lock 讀）；回 0＝有 */
static int find_external(ew_system *s, const char *id, int *src, int *has_prev)
{
    const ew_app_def *d;
    int ok;

    ew_lock(s);
    d = ew_app_find(s, id);
    ok = d != NULL && d->src != EW_SRC_BUILTIN;
    if (ok) {
        *src = d->src;
        *has_prev = d->has_prev;
    }
    ew_unlock(s);
    return ok ? 0 : -1;
}

/* remove／rollback 的請求：Hub（sys.install）與設定頁（sys.settings.app_remove／app_rollback）走同一個入口，所以兩邊的規則、排隊、結果（status）與通知都是同一份。
 * 內建 app 不能移除、沒有上一版不能退回、有別的安裝在進行回 busy；排上之後由 ui task 做（ew_install_step）。 */
int ew_install_request(ew_system *s, int op, const char *id, char *err, size_t err_cap)
{
    int src = 0, has_prev = 0;

    err[0] = '\0';
    if (!ew_app_id_ok(id)) {
        snprintf(err, err_cap, "bad_args: id");
        return -1;
    }
    if (find_external(s, id, &src, &has_prev) != 0) {
        snprintf(err, err_cap, "%s", ew_app_exists(s, id) ? "system: a built-in app cannot be removed" : "not_installed: no such app");
        return -1;
    }
    if (op == OP_ROLLBACK && !has_prev) {
        snprintf(err, err_cap, "no_previous: there is no previous version");
        return -1;
    }
    ew_lock(s);
    if (s->inst.state == INST_QUEUED || s->inst.state == INST_RUNNING || s->inst.state == INST_STAGING) {
        ew_unlock(s);
        snprintf(err, err_cap, "busy: another install is in progress");
        return -1;
    }
    snprintf(s->inst.id, sizeof(s->inst.id), "%s", id);
    s->inst.op = (uint8_t)op;
    s->inst.state = INST_QUEUED;
    s->inst.error[0] = '\0';
    ew_unlock(s);
    if (s->p.wake != NULL) {
        s->p.wake(s->p.ctx);
    }
    return 0;
}

static int m_queue(ew_system *s, int op, const uint8_t *args, size_t n, uint8_t *out, size_t cap, size_t *out_len)
{
    char id[EW_APP_ID_MAX], err[96];
    ncbor_w w;

    if (arg_id(args, n, id, sizeof(id)) != 0) {
        return reply_error(out, cap, out_len, "bad_args: id");
    }
    if (ew_install_request(s, op, id, err, sizeof(err)) != 0) {
        return reply_error(out, cap, out_len, err);
    }
    put_map_begin(&w, out, cap, 2);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "queued");
    ncbor_w_bool(&w, 1);
    return finish(&w, out_len);
}

/* ---- status、list */

static int m_status(ew_system *s, uint8_t *out, size_t cap, size_t *out_len)
{
    ncbor_w w;
    ew_inst *in = &s->inst;
    const int terminal = in->state == INST_DONE || in->state == INST_FAILED;

    ew_lock(s);
    put_map_begin(&w, out, cap, 8);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "state");
    ncbor_w_text(&w, k_state_name[in->state]);
    ncbor_w_text(&w, "op");
    ncbor_w_text(&w, terminal ? in->res_op : k_op_name[in->op]);
    ncbor_w_text(&w, "id");
    ncbor_w_text(&w, terminal ? in->res_id : in->id);
    ncbor_w_text(&w, "received");
    ncbor_w_uint(&w, in->received);
    ncbor_w_text(&w, "total");
    ncbor_w_uint(&w, in->total);
    ncbor_w_text(&w, "error");
    ncbor_w_text(&w, in->error);
    ncbor_w_text(&w, "store");
    ncbor_w_text(&w, terminal && in->res_store >= 0 ? k_store_name[in->res_store] : "");
    ew_unlock(s);
    return finish(&w, out_len);
}

static int m_list(ew_system *s, const uint8_t *args, size_t n, uint8_t *out, size_t cap, size_t *out_len)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t offset = 0;
    unsigned total, k, count, first;
    ncbor_w w;
    const ew_fs *sd = s->p.fs[EW_STORE_SD];

    ncbor_r_init(&r, args, n);
    if (n > 0 && ncbor_r_map(&r, &pairs) == 0) {
        for (i = 0; i < pairs; ++i) {
            const char *key;
            size_t kl;
            if (ncbor_r_text(&r, &key, &kl) != 0) {
                break;
            }
            if (ncbor_text_is(key, kl, "offset")) {
                if (ncbor_r_int(&r, &offset) != 0 || offset < 0) { return reply_error(out, cap, out_len, "bad_args: offset"); }
            } else if (ncbor_r_skip(&r) != 0) {
                break;
            }
        }
    }
    ew_lock(s);
    total = ew_app_count(s);
    first = (unsigned)offset < total ? (unsigned)offset : total;
    count = total - first < EW_INST_LIST_PAGE ? total - first : EW_INST_LIST_PAGE;
    put_map_begin(&w, out, cap, 4);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "total");
    ncbor_w_uint(&w, total);
    ncbor_w_text(&w, "sd");
    ncbor_w_bool(&w, sd != NULL && sd->present != NULL && sd->present(sd->ctx));
    ncbor_w_text(&w, "apps");
    ncbor_w_array(&w, count);
    for (k = 0; k < count; ++k) {
        const ew_app_def *d = ew_app_at(s, first + k);
        ncbor_w_map(&w, 6);
        ncbor_w_text(&w, "id");
        ncbor_w_text(&w, d->id);
        ncbor_w_text(&w, "version");
        ncbor_w_text(&w, d->version);
        ncbor_w_text(&w, "rev");
        ncbor_w_text(&w, d->rev);
        ncbor_w_text(&w, "store");
        ncbor_w_text(&w, d->src == EW_SRC_BUILTIN ? "builtin" : k_store_name[d->src - 1]);
        ncbor_w_text(&w, "prev");
        ncbor_w_bool(&w, d->has_prev);
        ncbor_w_text(&w, "system");
        ncbor_w_bool(&w, d->system);
    }
    ew_unlock(s);
    return finish(&w, out_len);
}

/* ---- 入口：node_core 的 ext_call（net task） */

int ew_install_call(ew_system *s, const char *method, const uint8_t *args, size_t args_len, uint8_t *out, size_t out_cap, size_t *out_len)
{
    if (strcmp(method, "list") == 0) { return m_list(s, args, args_len, out, out_cap, out_len); }
    if (strcmp(method, "status") == 0) { return m_status(s, out, out_cap, out_len); }
    if (strcmp(method, "begin") == 0) { return m_begin(s, args, args_len, out, out_cap, out_len); }
    if (strcmp(method, "chunk") == 0) { return m_chunk(s, args, args_len, out, out_cap, out_len); }
    if (strcmp(method, "commit") == 0) { return m_commit(s, out, out_cap, out_len); }
    if (strcmp(method, "abort") == 0) { return m_abort(s, out, out_cap, out_len); }
    if (strcmp(method, "remove") == 0) { return m_queue(s, OP_REMOVE, args, args_len, out, out_cap, out_len); }
    if (strcmp(method, "rollback") == 0) { return m_queue(s, OP_ROLLBACK, args, args_len, out, out_cap, out_len); }
    return -1;                                         /* 不認識的方法：node_core 回 no_such_method */
}

/* ---- ui task：真正動 app 目錄的三件事 */

static void note(ew_system *s, const char *what, const char *name, const char *version)
{
    char title[80], detail[120];

    snprintf(title, sizeof(title), "%s %s", what, name);
    snprintf(detail, sizeof(detail), "%s", version != NULL && version[0] != '\0' ? version : "");
    ew_system_notify_post(s, "info", title, detail);
}

static int do_install(ew_system *s, char *why, size_t wc, int *was_update)
{
    ew_inst *in = &s->inst;
    char base[PATHBUF], prev[PATHBUF], neu[PATHBUF];
    const ew_fs *fs = store_fs(s, in->store);
    unsigned st;
    int had;

    if (fs == NULL) {
        snprintf(why, wc, "no_storage: the storage went away");
        return -1;
    }
    snprintf(base, sizeof(base), "apps/%s", in->id);
    snprintf(prev, sizeof(prev), "apps/%s.prev", in->id);
    snprintf(neu, sizeof(neu), "apps/%s.new", in->id);
    {
        int src = 0, hp = 0;
        *was_update = find_external(s, in->id, &src, &hp) == 0;
    }
    had = exists(fs, base);
    if (had) {
        if (rm_tree(fs, prev, 0) != 0 || fs->rename(fs->ctx, base, prev) != 0) {
            snprintf(why, wc, "write_failed: cannot keep the old version");
            return -1;
        }
    }
    if (fs->rename(fs->ctx, neu, base) != 0) {
        if (had) {
            (void)fs->rename(fs->ctx, prev, base);          /* 換不上：原本的放回去 */
        }
        snprintf(why, wc, "write_failed: cannot put the new version in place");
        return -1;
    }
    for (st = 0; st < EW_STORE_COUNT; ++st) {                /* 一個 app 只住一處：另一個儲存上的複本移掉 */
        const ew_fs *other = (int)st != in->store ? store_fs(s, (int)st) : NULL;
        if (other != NULL) {
            (void)rm_tree(other, prev, 0);
            (void)rm_tree(other, base, 0);
        }
    }
    return 0;
}

static int do_rollback(ew_system *s, char *why, size_t wc, int store)
{
    const ew_fs *fs = store_fs(s, store);
    char base[PATHBUF], prev[PATHBUF], swap[PATHBUF];

    if (fs == NULL) {
        snprintf(why, wc, "no_storage: the storage went away");
        return -1;
    }
    snprintf(base, sizeof(base), "apps/%s", s->inst.id);
    snprintf(prev, sizeof(prev), "apps/%s.prev", s->inst.id);
    snprintf(swap, sizeof(swap), "apps/%s.swap", s->inst.id);
    if (fs->rename(fs->ctx, base, swap) != 0) {
        snprintf(why, wc, "write_failed: cannot start the rollback");
        return -1;
    }
    if (fs->rename(fs->ctx, prev, base) != 0) {
        (void)fs->rename(fs->ctx, swap, base);
        snprintf(why, wc, "write_failed: cannot bring the previous version back");
        return -1;
    }
    if (fs->rename(fs->ctx, swap, prev) != 0) {
        ew_logf(s, "install: rollback of %s left %s behind (cleaned at the next boot)", s->inst.id, swap);
    }
    return 0;
}

static void do_remove(ew_system *s)
{
    unsigned st;
    char base[PATHBUF], prev[PATHBUF];

    snprintf(base, sizeof(base), "apps/%s", s->inst.id);
    snprintf(prev, sizeof(prev), "apps/%s.prev", s->inst.id);
    for (st = 0; st < EW_STORE_COUNT; ++st) {
        const ew_fs *fs = store_fs(s, (int)st);
        if (fs != NULL) {
            (void)rm_tree(fs, prev, 0);                       /* 先刪上一版：中途斷電留下的是還在的 app，不是半個被復原的 */
            (void)rm_tree(fs, base, 0);
        }
    }
}

void ew_install_step(ew_system *s)
{
    ew_inst *in = &s->inst;
    char why[96] = "", name[40] = "", version[24] = "";
    int rc = 0, was_update = 0, src = 0, has_prev = 0, was_front = 0;
    int op;
    const ew_app_def *d;

    ew_lock(s);
    if (in->state != INST_QUEUED) {
        ew_unlock(s);
        return;
    }
    in->state = INST_RUNNING;
    op = in->op;
    ew_unlock(s);
    ew_logf(s, "install: %s %s start", k_op_name[op], in->id);   /* 除錯 log 的一步一行（常駐 INFO）：開始、成敗原因、權限、完成，Debug Mode 開著時這些行進 flash */
    d = ew_app_find(s, in->id);
    if (d != NULL) {
        snprintf(name, sizeof(name), "%s", d->name);
        src = d->src;
    }
    if (op == OP_INSTALL) {
        rc = do_install(s, why, sizeof(why), &was_update);
    } else if (op == OP_ROLLBACK) {
        rc = src != EW_SRC_BUILTIN && src != 0 ? do_rollback(s, why, sizeof(why), src - 1) : -1;
        if (rc != 0 && why[0] == '\0') {
            snprintf(why, sizeof(why), "not_installed: no such app");
        }
    } else {
        do_remove(s);
    }
    if (rc != 0) {
        ew_logf(s, "install: %s %s failed: %s", k_op_name[op], in->id, why);
        ew_lock(s);
        in->state = INST_FAILED;
        snprintf(in->res_op, sizeof(in->res_op), "%s", k_op_name[op]);
        snprintf(in->res_id, sizeof(in->res_id), "%s", in->id);
        snprintf(in->error, sizeof(in->error), "%s", why);
        in->res_store = -1;
        ew_unlock(s);
        if (op == OP_INSTALL) {
            drop_staging(s);
        }
        ew_apps_notify_changed(s, k_op_name[op], in->id, 0);
        return;
    }
    if (op == OP_REMOVE) {                                 /* 資料跟著 app 走：存放、設定、權限、小工具、通知。重掃與回首頁之前就清好，首頁畫的是沒有它的樣子 */
        was_front = s->fg_kind == EW_FG_APP && s->fg_def != NULL && strcmp(s->fg_def->id, in->id) == 0;
        if (was_front) {
            ew_fg_stop(s);                                 /* 先停：它的 weave.store 先存好，清資料才不會被它再寫回來 */
        }
        ew_app_data_drop(s, in->id);
    }
    ew_appcat_rescan(s);                                   /* 目錄換成新的；前景的就是被換掉的 app 時，這裡把它停掉、回首頁 */
    if (was_front) {
        ew_fg_go_home(s, NULL);
    }
    d = ew_app_find(s, in->id);
    if (op == OP_REMOVE) {
        note(s, "已移除", name[0] != '\0' ? name : in->id, NULL);
    } else if (d != NULL) {
        snprintf(version, sizeof(version), "%s", d->version);
        snprintf(name, sizeof(name), "%s", d->name);
        has_prev = d->has_prev;
        if (op == OP_INSTALL) {
            unsigned p;
            for (p = 0; p < EW_PERM_COUNT; ++p) {          /* 安裝時選好的權限（自動、先問我、不允許）；沒指定的維持預設（先問我） */
                if (in->perms[p] >= 0) {
                    if (ew_perm_set(s, d, (int)p, in->perms[p]) != 0) {   /* 不能吞掉：權限沒存好，owner 要看得到 */
                        ew_logf(s, "install: permission %s of %s FAILED to save", ew_perm_name((int)p), in->id);
                        note(s, "權限沒存好", d->name, ew_perm_name((int)p));
                    } else {
                        ew_logf(s, "install: permission %s of %s saved", ew_perm_name((int)p), in->id);
                    }
                }
            }
            note(s, was_update ? "已更新" : "已安裝", name, version);
        } else {
            note(s, "已退回", name, version);
        }
    }
    (void)has_prev;
    ew_logf(s, "install: %s %s done", k_op_name[op], in->id);
    ew_lock(s);
    in->state = INST_DONE;
    snprintf(in->res_op, sizeof(in->res_op), "%s", k_op_name[op]);
    snprintf(in->res_id, sizeof(in->res_id), "%s", in->id);
    in->error[0] = '\0';
    in->res_store = d != NULL && d->src != EW_SRC_BUILTIN ? d->src - 1 : -1;
    ew_unlock(s);
    ew_apps_notify_changed(s, k_op_name[op], in->id, 1);    /* 結果（status）寫好了才告訴前景 app：它重讀清單看到的就是做完的樣子 */
}
