/* sys.install：Hub 推送安裝、更新、退回、移除 app（見裝置的 app 設計文件）。
 *
 * 流程（安裝不是韌體 OTA：不碰任何 app 分區，只寫 app 資料夾）：
 *   begin   Hub 說要裝哪個 app（id、版本識別、目標儲存、檔案清單：路徑、大小、sha256、權限）。裝置選儲存（SD 不在才退回內建儲存）、清掉舊的暫存，建 apps/<id>.new/。
 *   chunk   依 offset 順序送檔案內容（所有檔案接成一條串流）；每個檔案收滿就驗 sha256，不對整個安裝作廢（暫存資料夾刪掉，原本的 app 一個位元組都沒動）。
 *   commit  全部收齊、清單（app.cbor）解析得出來、清單列的檔案和收到的一一對得上（大小與 sha256）才算確認：最後一步把 <id>.new 改名成 <id>.ready（「已確認」的記號就是這個名字），排進請求；
 *           真正換上由 ui task 在下一輪做：<id> → <id>.prev（先丟掉舊的 .prev），<id>.ready → <id>；另一個儲存上同名的複本移掉（一個 app 只住一處）；重掃目錄；套用權限；發一則通知。
 *   remove／rollback  同樣只排請求、由 ui task 做；rollback 把 <id> 和 <id>.prev 對調（再退一次就回到新版）。
 *   status  進度與最後一次動作的結果（Hub 輪詢它；做完的結果一直留到下一次 begin 或動作）。
 *   list    裝置上每個 app（含內建）的 id、版本、版本識別、儲存、有沒有上一版：Hub 的紀錄只從這份讀回來的事實更新。
 *
 * 執行緒：begin／chunk／commit／status／list 在 net task（node_core 的 ext_call，持有 node 的鎖）：寫暫存資料夾，不碰 app 目錄與 Lua；改 app 目錄與目錄表的事
 * 只有 ui task 做（ew_install_step）。兩邊共用的狀態（state、op、結果）由 ew_lock 保護；檔案 I/O 不在鎖裡。
 * 開機時 ew_install_recover 收拾上次中斷留下的資料夾（見那裡的規則）。資料夾的名字就是狀態，換狀態只用一次改名：斷電停在哪一步，下次開機都看得出來。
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

static void app_path(char *out, size_t cap, const char *id, const char *suffix)
{
    snprintf(out, cap, "apps/%s%s", id, suffix);
}

/* 丟掉一個 app 的資料夾（<id>、.prev、.ready）：先改名成 <id>.gone，改成了才刪裡面的。直接刪的話，刪到一半斷電會留下少了檔案卻還有 app.cbor 的 app。
 * 0＝沒有了；1＝這個名字下沒有了，只是 .gone 沒刪乾淨（下次開機再刪）；-1＝改不了名：原本的資料夾一個檔案都沒少。 */
static int discard(ew_system *s, const ew_fs *fs, const char *id, const char *suffix)
{
    char from[PATHBUF], gone[PATHBUF];

    app_path(from, sizeof(from), id, suffix);
    if (!exists(fs, from)) {
        return 0;
    }
    app_path(gone, sizeof(gone), id, ".gone");
    if (rm_tree(fs, gone, 0) != 0 || fs->rename(fs->ctx, from, gone) != 0) {
        return -1;
    }
    if (rm_tree(fs, gone, 0) != 0) {
        ew_logf(s, "install: could not delete all of %s (tried again at the next boot)", gone);
        return 1;
    }
    return 0;
}

/* 已確認的 <id>.ready 換上：安裝與開機收拾走同一段，停在任何一步都可以從頭再做一次。-1＝換不上，原本的 app 還在它的位置 */
static int put_in_place(ew_system *s, const ew_fs *fs, const char *id)
{
    char base[PATHBUF], prev[PATHBUF], ready[PATHBUF];

    app_path(base, sizeof(base), id, "");
    app_path(prev, sizeof(prev), id, ".prev");
    app_path(ready, sizeof(ready), id, ".ready");
    if (exists(fs, base) && (discard(s, fs, id, ".prev") < 0 || fs->rename(fs->ctx, base, prev) != 0)) {
        return -1;
    }
    if (fs->rename(fs->ctx, ready, base) != 0) {
        if (exists(fs, prev)) {
            (void)fs->rename(fs->ctx, prev, base);          /* 換不上：原本的放回去 */
        }
        return -1;
    }
    return 0;
}

/* ---- 開機收拾：上次中斷留下的資料夾，一種一種照順序來
 *   <id>.swap   退回做到一半：<id> 不見了就把它放回 <id>；<id> 在、<id>.prev 不見了就把它放回 <id>.prev；都在就刪掉它。
 *   <id>.ready  確認過、還沒換上（或換到一半）：換上。
 *   <id>.new    沒有確認過的暫存：一律刪掉，不管裡面有什麼（檔案收到一半時也已經有 app.cbor，不能當作收齊的證據）。
 *   <id>.gone   丟到一半的：刪完。
 *   <id>.prev   <id> 不在：放回去（舊版韌體的安裝換到一半斷電，新的那份沒有確認的記號）。
 * 已經在位置上的 apps/<id> 不需要記號，這裡從不刪它：舊版韌體裝的 app 沒有任何記號。 */
static const char *const k_left[] = {".swap", ".ready", ".new", ".gone", ".prev"};

typedef struct {
    const char *suffix;
    unsigned skip;                           /* 前面這幾個已經看過、還留著（放著就對的，或這次收拾不了的） */
    char id[EW_APP_ID_MAX];
} left_find;

static int left_visit(void *user, const char *name, int is_dir)
{
    left_find *f = (left_find *)user;
    const size_t n = strlen(name), k = strlen(f->suffix);
    char id[EW_APP_ID_MAX];

    if (!is_dir || n <= k || n - k >= sizeof(id) || strcmp(name + n - k, f->suffix) != 0) {
        return 0;
    }
    snprintf(id, sizeof(id), "%.*s", (int)(n - k), name);
    if (!ew_app_id_ok(id)) {                 /* 不是我們放的（擁有者自己的資料夾）：不動 */
        return 0;
    }
    if (f->skip > 0u) {
        --f->skip;
        return 0;
    }
    memcpy(f->id, id, sizeof(id));
    return 1;
}

static void recover_one(ew_system *s, const ew_fs *fs, const char *id, const char *suffix)
{
    char base[PATHBUF], prev[PATHBUF], left[PATHBUF];
    const char *did;
    int rc;

    app_path(base, sizeof(base), id, "");
    app_path(prev, sizeof(prev), id, ".prev");
    app_path(left, sizeof(left), id, suffix);
    if (strcmp(suffix, ".swap") == 0) {
        did = "undid or finished the rollback of";
        rc = !exists(fs, base) ? fs->rename(fs->ctx, left, base) : !exists(fs, prev) ? fs->rename(fs->ctx, left, prev) : discard(s, fs, id, suffix);
    } else if (strcmp(suffix, ".ready") == 0) {
        did = "finished the install that was cut short of";
        rc = put_in_place(s, fs, id);
    } else if (strcmp(suffix, ".prev") == 0) {
        if (exists(fs, base)) {
            return;                          /* 上一版，本來就該在 */
        }
        did = "put back the previous version of";
        rc = fs->rename(fs->ctx, left, base);
    } else {
        did = strcmp(suffix, ".new") == 0 ? "removed the unfinished install of" : "removed what was left of";
        rc = rm_tree(fs, left, 0);
    }
    ew_logf(s, "install: %s%s %s (%s)", rc < 0 ? "FAILED: " : "", did, id, suffix);
}

static void recover_store(ew_system *s, const ew_fs *fs)
{
    unsigned k;

    for (k = 0; k < sizeof(k_left) / sizeof(k_left[0]); ++k) {
        unsigned seen = 0;
        for (;;) {                           /* 一次找一個：apps/ 裡有幾個 app、排在第幾個都一樣 */
            left_find f;
            char left[PATHBUF];
            f.suffix = k_left[k];
            f.skip = seen;
            f.id[0] = '\0';
            if (fs->list(fs->ctx, "apps", left_visit, &f) != 0 || f.id[0] == '\0') {
                break;
            }
            recover_one(s, fs, f.id, k_left[k]);
            app_path(left, sizeof(left), f.id, k_left[k]);
            if (exists(fs, left)) {
                ++seen;
            }
        }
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

/* 暫存丟掉（呼叫時不能持有鎖）。id 與儲存由呼叫的人在鎖裡抄下來：放開鎖之後 s->inst 可能已經是下一個動作的了 */
static void drop_staging(ew_system *s, int store, const char *id)
{
    const ew_fs *fs = store_fs(s, store);
    char p[PATHBUF];

    if (fs != NULL && id[0] != '\0') {
        app_path(p, sizeof(p), id, ".new");
        (void)rm_tree(fs, p, 0);
    }
}

/* 有安裝正在收、排著或在換（持有鎖時呼叫）。收到一半（或收齊了沒有 commit）卻很久沒有動靜的不算：送的人不見了，誰來都可以接手 */
static int inst_busy_locked(const ew_system *s, uint32_t now)
{
    const int st = s->inst.state;

    return st == INST_QUEUED || st == INST_RUNNING || ((st == INST_STAGING || st == INST_READY) && (uint32_t)(now - s->inst.last_ms) < EW_INST_IDLE_MS);
}

/* 接手之前抄下被丟下的暫存是誰的（持有鎖時呼叫）；沒有就是空字串 */
static int take_stale_locked(const ew_system *s, char id[EW_APP_ID_MAX])
{
    const int left = s->inst.state == INST_STAGING || s->inst.state == INST_READY;

    snprintf(id, EW_APP_ID_MAX, "%s", left ? s->inst.id : "");
    return s->inst.store;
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
    char id[EW_APP_ID_MAX];
    int store;

    ew_lock(s);
    store = take_stale_locked(s, id);
    set_failed_locked(s, "install", why);
    ew_unlock(s);
    drop_staging(s, store, id);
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
    ew_pkg_begin *a;
    char why[96] = "";
    char old_id[EW_APP_ID_MAX];
    int st, fallback = 0, old_store;
    const ew_fs *fs;
    uint32_t now = s->p.now_ms(s->p.ctx);

    a = (ew_pkg_begin *)ew_alloc(s, sizeof(*a));
    if (a == NULL) {
        return reply_error(out, cap, out_len, "busy: out of memory");
    }
    (void)ew_pkg_begin_parse(args, n, a, why, sizeof(why));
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
    if (s->inst.state != INST_READY && inst_busy_locked(s, now)) {      /* 收齊了沒有 commit 又來一次 begin：送的人自己重來 */
        ew_unlock(s);
        ew_free(s, a);
        return reply_error(out, cap, out_len, "busy: another install is in progress");
    }
    old_store = take_stale_locked(s, old_id);    /* 上一次沒做完、閒置太久的暫存 */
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
    drop_staging(s, old_store, old_id);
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
    int64_t offset = -1;
    const uint8_t *data = NULL;
    size_t dlen = 0, done = 0;
    const ew_fs *fs;
    char why[64] = "";
    ew_inst *in = &s->inst;

    if (ew_pkg_chunk_parse(args, n, &offset, &data, &dlen, why, sizeof(why)) != 0) {
        return reply_error(out, cap, out_len, why);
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
        size_t take;
        char p[PATHBUF];

        if (in->cur >= in->nfiles) {             /* total is the sum of the files (ew_pkg_begin_parse), so there is no byte without a file; said here because the loop depends on it */
            snprintf(why, sizeof(why), "bad_chunk: more bytes than the files have");
            break;
        }
        take = dlen - done < (size_t)(f->size - f->got) ? dlen - done : (size_t)(f->size - f->got);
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
    int ok;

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
    ok = ew_pkg_files_match(buf, len, s->inst.files, s->inst.nfiles, s->inst.rev, why, wc) == 0;
    ew_free(s, buf);
    return ok ? 0 : -1;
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
    s->inst.last_ms = s->p.now_ms(s->p.ctx);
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
    {
        char neu[PATHBUF], ready[PATHBUF];
        staging_path(s, neu, sizeof(neu), NULL);
        app_path(ready, sizeof(ready), s->inst.id, ".ready");
        if (discard(s, fs, s->inst.id, ".ready") < 0 || fs->rename(fs->ctx, neu, ready) != 0) {      /* 最後一步：從這裡起它是確認過的，斷電也會在下次開機換上 */
            fail_staging(s, "write_failed: cannot confirm the install");
            return reply_error(out, cap, out_len, "write_failed: cannot confirm the install");
        }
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
    char id[EW_APP_ID_MAX];
    int store;

    ew_lock(s);
    store = take_stale_locked(s, id);                  /* 排好或正在換上的不能中途取消 */
    if (id[0] != '\0') {
        s->inst.state = INST_IDLE;
    }
    ew_unlock(s);
    drop_staging(s, store, id);
    put_map_begin(&w, out, cap, 1);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    return finish(&w, out_len);
}

/* ---- remove、rollback：只排請求 */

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
    char old_id[EW_APP_ID_MAX];
    int src = 0, has_prev = 0, old_store;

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
    if (inst_busy_locked(s, s->p.now_ms(s->p.ctx))) {
        ew_unlock(s);
        snprintf(err, err_cap, "busy: another install is in progress");
        return -1;
    }
    old_store = take_stale_locked(s, old_id);
    snprintf(s->inst.id, sizeof(s->inst.id), "%s", id);
    s->inst.op = (uint8_t)op;
    s->inst.state = INST_QUEUED;
    s->inst.error[0] = '\0';
    ew_unlock(s);
    drop_staging(s, old_store, old_id);
    if (s->p.wake != NULL) {
        s->p.wake(s->p.ctx);
    }
    return 0;
}

static int m_queue(ew_system *s, int op, const uint8_t *args, size_t n, uint8_t *out, size_t cap, size_t *out_len)
{
    char id[EW_APP_ID_MAX], err[96];
    ncbor_w w;

    if (ew_pkg_arg_id(args, n, id, sizeof(id)) != 0) {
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

static void note(ew_system *s, const char *what, const char *name, const char *text)
{
    char title[80], detail[120];

    snprintf(title, sizeof(title), "%s %s", what, name);
    snprintf(detail, sizeof(detail), "%s", text != NULL ? text : "");
    ew_system_notify_post(s, "info", title, detail);
}

static int do_install(ew_system *s, char *why, size_t wc, int *was_update)
{
    ew_inst *in = &s->inst;
    const ew_fs *fs = store_fs(s, in->store);
    unsigned st;

    if (fs == NULL) {
        snprintf(why, wc, "no_storage: the storage went away");
        return -1;
    }
    {
        int src = 0, hp = 0;
        *was_update = find_external(s, in->id, &src, &hp) == 0;
    }
    if (put_in_place(s, fs, in->id) != 0) {
        (void)discard(s, fs, in->id, ".ready");              /* 說了失敗就不能在下次開機又裝上 */
        snprintf(why, wc, "write_failed: cannot put the new version in place");
        return -1;
    }
    for (st = 0; st < EW_STORE_COUNT; ++st) {                /* 一個 app 只住一處：另一個儲存上的複本移掉（移不掉或在這裡斷電：兩份都是完整的，目錄選版本新的） */
        const ew_fs *other = (int)st != in->store ? store_fs(s, (int)st) : NULL;
        if (other != NULL) {
            (void)discard(s, other, in->id, ".prev");
            (void)discard(s, other, in->id, "");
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

/* 0＝移除了（*left：有檔案沒刪掉，下次開機再刪），-1＝至少一個儲存上的它還在 */
static int do_remove(ew_system *s, char *why, size_t wc, int *left)
{
    unsigned st;

    for (st = 0; st < EW_STORE_COUNT; ++st) {
        const ew_fs *fs = store_fs(s, (int)st);
        if (fs != NULL) {
            const int prev = discard(s, fs, s->inst.id, ".prev");      /* 先丟上一版：中途斷電留下的是還在的 app，不是被放回來的上一版 */
            const int base = prev >= 0 ? discard(s, fs, s->inst.id, "") : -1;
            if (base < 0) {
                snprintf(why, wc, "write_failed: cannot remove the app from the %s storage", k_store_name[st]);
                return -1;
            }
            *left |= prev > 0 || base > 0;
        }
    }
    return 0;
}

void ew_install_step(ew_system *s)
{
    ew_inst *in = &s->inst;
    char why[96] = "", name[40] = "", version[24] = "";
    int rc = 0, was_update = 0, src = 0, has_prev = 0, was_front = 0, left = 0;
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
        rc = do_remove(s, why, sizeof(why), &left);
    }
    if (rc != 0) {
        ew_logf(s, "install: %s %s failed: %s", k_op_name[op], in->id, why);
        ew_appcat_rescan(s);                               /* 做到一半失敗的也動過資料夾（上一版可能已經丟了）：目錄照現在的樣子 */
        if (op == OP_REMOVE) {
            note(s, "沒有移除", name[0] != '\0' ? name : in->id, "儲存寫不進去，它還在");
        }
        ew_lock(s);
        in->state = INST_FAILED;
        snprintf(in->res_op, sizeof(in->res_op), "%s", k_op_name[op]);
        snprintf(in->res_id, sizeof(in->res_id), "%s", in->id);
        snprintf(in->error, sizeof(in->error), "%s", why);
        in->res_store = -1;
        ew_unlock(s);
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
        note(s, "已移除", name[0] != '\0' ? name : in->id, left ? "有檔案沒刪掉，下次開機再刪" : NULL);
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
                        note(s, "權限沒存好", d->name, ew_perm_label((int)p));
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
