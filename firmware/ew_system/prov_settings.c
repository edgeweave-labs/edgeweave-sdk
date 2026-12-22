/* 設定：本機專用能力 sys.settings 與它背後的存放。
 *
 * 兩種設定，同一套宣告式接口：
 *   系統設定（整台機器的事，下面 k_sys 一張表）：音量鍵、殘影清除、待機時間、同步頻率、通知。每項只有幾個選項，值存選項的編號。
 *     側上鍵不是設定項：它固定是個人助理（keyroute.c）；kv 裡舊版存的 side 讀到時直接忽略（下一次存檔就不再寫它）。
 *     手動整頁刷新不是設定項而是動作：clear_afterimage（設定頁的「清除殘影」按鈕），做一次 FULL；自動清殘影（殘影債的門檻）照舊由「殘影清除」選項決定。
 *   App 設定（App 在 app.toml 宣告，嵌進 ew_app_def.decls；畫面由設定 app 統一畫）：值存在每個 App 自己一筆（kv 的 "ewapp"／<app id>，
 *     CBOR map：只存使用者改過的鍵，沒改的用宣告的預設）。「放在首頁」不在這裡存：它是 ui.widget 的版面（prov_widget.c，T8），這裡只是設定頁的入口。
 * 存放是平台給的 kv（和小工具快照同一個：sys 分區的 FAT，鍵 set.sys、set.boots、set.app.<app id>；它不在 OTA 會寫的 app 槽裡，所以斷電與更新韌體都還在）。讀出來的值每次都重新驗證一次：
 * 宣告改了（新版 app 換了選項）舊值不合就當作沒改過，不會把壞值交給 app。
 *
 * 驗證規則是 hub/settingsdecl.py 的 C 版本，tests/data/settings_vectors.json 兩邊逐筆比對。
 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

#define NS_SYS "sys"
#define NS_APP "app"
#define KEY_SET "set"
#define KEY_BOOTS "boots"
#define BOOT_RING 16u
#define DAY_S 86400
#define BOOT_RETRY_MS 10000u

/* ---------------------------------------------------------------- 系統設定表 */

typedef struct {
    const char *key;
    const char *label;
    uint8_t nopts;
    uint8_t def;
    const char *opts[3];
} sys_item;

static const sys_item k_sys[EW_SYSSET_COUNT] = {
    {"vol", "音量鍵", 2, 0, {"翻頁", "調音量"}},
    {"afterimage", "殘影清除", 3, 1, {"少", "平衡", "多"}},
    {"standby", "待機時間", 3, 1, {"1 分鐘", "3 分鐘", "10 分鐘"}},
    {"sync", "同步", EW_SYNC_MODES, EW_SYNC_DEFAULT, {"即時", "每 15 分鐘", "每小時"}},   /* 選項編號＝EW_SYNC_*（power_policy.h）；週期的數字只在 ew_power_sync_period_ms */
    {"notify", "要我決定的", 2, 0, {"震動", "不震"}},
    {"update", "更新方式", 2, EW_UPDATE_AUTO, {"自動", "先問我"}},   /* 選項編號＝EW_UPDATE_*；行為在 ew_update.c（ew_system_ota_ask） */
    {"lockshow", "鎖定畫面", EW_LOCKSHOW_MODES, EW_LOCKSHOW_CLOCK, {"時鐘", "省電"}},   /* 選項編號＝EW_LOCKSHOW_*；行為在 lockscreen.c（時鐘區塊）與 power_policy.c（待機睡眠計時） */
};
static const unsigned k_ghost_scale_pct[3] = {200u, 100u, 50u};   /* 殘影清除 少／平衡／多：殘影債門檻（板子宣告的 ghost_low、ghost_hard）的比例；少＝門檻放寬一倍、少洗，多＝減半、多洗 */
static const unsigned k_standby_min[3] = {1u, 3u, 10u};

/* ---------------------------------------------------------------- 值（從 CBOR 讀出來的）與驗證 */

enum { SV_NONE = 0, SV_BOOL, SV_INT, SV_FLOAT, SV_TEXT };
typedef struct {
    int type;
    int64_t i;
    const char *s;
    size_t n;
} sval;

static int read_sval(ncbor_r *r, sval *v)
{
    int major;
    uint8_t ib;

    memset(v, 0, sizeof(*v));
    if (r->pos >= r->n) {
        return -1;
    }
    ib = r->p[r->pos];
    major = ib >> 5;
    if (ib == 0xf4 || ib == 0xf5) {
        int b = 0;
        v->type = SV_BOOL;
        if (ncbor_r_bool(r, &b) != 0) {
            return -1;
        }
        v->i = b != 0;
    } else if (ib >= 0xf9 && ib <= 0xfb) {
        double d;
        v->type = SV_FLOAT;
        if (ncbor_r_num(r, &d) != 0) {
            return -1;
        }
    } else if (major == 0 || major == 1) {
        v->type = SV_INT;
        if (ncbor_r_int(r, &v->i) != 0) {
            return -1;
        }
    } else if (major == 2 || major == 3) {
        v->type = SV_TEXT;
        if (ew_r_str(r, &v->s, &v->n) != 0) {
            return -1;
        }
    } else {
        return -1;
    }
    return 0;
}

static unsigned utf8_chars(const char *s, size_t n)
{
    unsigned c = 0;
    size_t i;
    for (i = 0; i < n; ++i) {
        if (((unsigned char)s[i] & 0xC0u) != 0x80u) {
            ++c;
        }
    }
    return c;
}

static int text_is(const sval *v, const char *lit)
{
    return v->type == SV_TEXT && v->n == strlen(lit) && memcmp(v->s, lit, v->n) == 0;
}

/* 一個值合不合宣告。回 0＝通過（choice 的選項編號放 *opt）；否則回原因（靜態字串）。 */
static const char *check_decl(const ew_setting_decl *d, const sval *v, int *opt)
{
    unsigned i;

    switch (d->kind) {
    case EW_SET_CHOICE:
        if (v->type != SV_TEXT) {
            return "要是選項之一";
        }
        for (i = 0; i < d->nopts; ++i) {
            if (text_is(v, d->opts[i])) {
                if (opt != NULL) {
                    *opt = (int)i;
                }
                return NULL;
            }
        }
        return "不是這一項的選項";
    case EW_SET_TOGGLE:
        return v->type == SV_BOOL ? NULL : "要是 true 或 false";
    case EW_SET_NUMBER:
        if (v->type != SV_INT) {
            return "要是整數";
        }
        return (v->i >= d->min_i && v->i <= d->max_i) ? NULL : "不在範圍內";
    default:
        if (v->type != SV_TEXT) {
            return "要是文字";
        }
        return utf8_chars(v->s, v->n) <= d->max_len ? NULL : "太長";
    }
}

/* 對外給測試用的一筆驗證：sys-host 的 settings_check 命令走這裡（和 Python 的向量逐筆比對）。 */
int ew_setting_check_cbor(const ew_setting_decl *d, const uint8_t *val, size_t n)
{
    ncbor_r r;
    sval v;

    ncbor_r_init(&r, val, n);
    if (read_sval(&r, &v) != 0) {
        return 0;
    }
    return check_decl(d, &v, NULL) == NULL;
}

static void write_value(ncbor_w *w, const ew_setting_decl *d, const sval *v)
{
    switch (d->kind) {
    case EW_SET_TOGGLE:
        ncbor_w_bool(w, v->i != 0);
        break;
    case EW_SET_NUMBER:
        ncbor_w_int(w, v->i);
        break;
    default:
        ncbor_w_textn(w, v->s, v->n);
        break;
    }
}

static void write_default(ncbor_w *w, const ew_setting_decl *d)
{
    switch (d->kind) {
    case EW_SET_CHOICE:
        ncbor_w_text(w, d->opts[d->def_i]);
        break;
    case EW_SET_TOGGLE:
        ncbor_w_bool(w, d->def_i != 0);
        break;
    case EW_SET_NUMBER:
        ncbor_w_int(w, d->def_i);
        break;
    default:
        ncbor_w_text(w, d->def_s != NULL ? d->def_s : "");
        break;
    }
}

/* ---------------------------------------------------------------- kv 與 CBOR map 小工具 */

/* 鍵：set.<分類>.<名字>（分類 sys、app；平台的 kv 是一張扁平的表，和小工具快照共用） */
static void kv_full(char *out, size_t cap, const char *ns, const char *key)
{
    snprintf(out, cap, "set.%s.%s", ns, key);
}

static int kv_read(ew_system *s, const char *ns, const char *key, uint8_t *buf, size_t cap, size_t *len)
{
    char full[64];

    if (s->p.kv_get == NULL) {
        return -1;
    }
    kv_full(full, sizeof(full), ns, key);
    *len = 0;
    return s->p.kv_get(s->p.ctx, full, buf, cap, len) == 0 && *len > 0 && *len <= cap ? 0 : -1;
}

static int kv_write(ew_system *s, const char *ns, const char *key, const uint8_t *buf, size_t len)
{
    char full[64];

    if (s->p.kv_put == NULL || len > EW_KV_MAX) {
        return -1;
    }
    kv_full(full, sizeof(full), ns, key);
    return s->p.kv_put(s->p.ctx, full, buf, len);
}

/* 讀不出來或不是 map 就當作沒存過（壞資料不能讓設定壞掉） */
static size_t read_map_blob(ew_system *s, const char *ns, const char *key, uint8_t *buf, size_t cap)
{
    size_t len = 0;
    ncbor_r r;
    uint64_t pairs;

    if (kv_read(s, ns, key, buf, cap, &len) != 0) {
        return 0;
    }
    ncbor_r_init(&r, buf, len);
    return ncbor_r_map(&r, &pairs) == 0 ? len : 0;
}

/* old 這個 map 拿掉 key、再加上 key = val（val 為 NULL 就只是拿掉）；寫進 out，回長度（放不下回 0） */
static size_t map_put(const uint8_t *old, size_t oldn, const char *key, const uint8_t *val, size_t valn, uint8_t *out, size_t cap)
{
    ncbor_r r;
    ncbor_w w;
    uint64_t pairs = 0, i, kept = 0;
    size_t klen = strlen(key);
    size_t from[24], to[24];

    if (old != NULL && oldn > 0) {
        ncbor_r_init(&r, old, oldn);
        if (ncbor_r_map(&r, &pairs) != 0) {
            pairs = 0;
        }
        for (i = 0; i < pairs && kept < 24u; ++i) {
            const char *k;
            size_t kn, st = r.pos;
            if (ew_r_str(&r, &k, &kn) != 0 || ncbor_r_skip(&r) != 0) {
                break;
            }
            if (!(kn == klen && memcmp(k, key, klen) == 0)) {
                from[kept] = st;
                to[kept] = r.pos;
                ++kept;
            }
        }
    }
    ncbor_w_init(&w, out, cap);
    ncbor_w_map(&w, kept + (val != NULL ? 1u : 0u));
    for (i = 0; i < kept; ++i) {
        ncbor_w_raw(&w, old + from[i], to[i] - from[i]);
    }
    if (val != NULL) {
        ncbor_w_text(&w, key);
        ncbor_w_raw(&w, val, valn);
    }
    return w.overflow ? 0 : w.len;
}

static const ew_setting_decl *find_decl(const ew_app_def *def, const char *key, size_t klen)
{
    unsigned i;
    for (i = 0; i < def->ndecls; ++i) {
        if (strlen(def->decls[i].key) == klen && memcmp(def->decls[i].key, key, klen) == 0) {
            return &def->decls[i];
        }
    }
    return NULL;
}

/* ---------------------------------------------------------------- 系統設定：讀、存、套用 */

static void apply_sys(ew_system *s)
{
    ew_keymap km;

    ew_keymap_from_settings(&s->p.shell->keys, &km, s->sysset[EW_SYSSET_VOL] == 1);
    ew_lock(s);                                  /* 關機畫面（電源 task）也讀這張對照表：ew_system_keymap_get */
    ew_keyroute_set_map(&s->kr, &km);
    ew_unlock(s);
    node_set_ghost_scale(s->node, k_ghost_scale_pct[s->sysset[EW_SYSSET_AFTERIMAGE] % 3u]);
}

/* 存一組系統設定（還沒有套用的）：0＝存好了 */
static int save_sys(ew_system *s, const uint8_t set[EW_SYSSET_COUNT])
{
    uint8_t buf[96];
    ncbor_w w;
    unsigned i;

    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_map(&w, EW_SYSSET_COUNT);
    for (i = 0; i < EW_SYSSET_COUNT; ++i) {
        ncbor_w_text(&w, k_sys[i].key);
        ncbor_w_uint(&w, set[i]);
    }
    return w.overflow ? -1 : kv_write(s, NS_SYS, KEY_SET, buf, w.len);
}

void ew_settings_load(ew_system *s)
{
    uint8_t buf[EW_KV_MAX];
    size_t n;
    unsigned i;

    for (i = 0; i < EW_SYSSET_COUNT; ++i) {
        s->sysset[i] = k_sys[i].def;
    }
    n = read_map_blob(s, NS_SYS, KEY_SET, buf, sizeof(buf));
    for (i = 0; n > 0 && i < EW_SYSSET_COUNT; ++i) {
        const uint8_t *v;
        size_t vn;
        if (ew_cbor_map_find(buf, n, k_sys[i].key, &v, &vn) == 0) {
            ncbor_r r;
            uint64_t x;
            ncbor_r_init(&r, v, vn);
            if (ncbor_r_uint(&r, &x) == 0 && x < k_sys[i].nopts) {      /* 不合的值（版本換了選項數）當作沒設過 */
                s->sysset[i] = (uint8_t)x;
            }
        }
    }
    apply_sys(s);
}

int ew_system_setting(const ew_system *s, int which)
{
    return (which >= 0 && which < EW_SYSSET_COUNT) ? (int)s->sysset[which] : 0;
}

const char *ew_system_device_title(const ew_system *s)
{
    const char *n = s->node->cfg.name;
    return n != NULL && n[0] != '\0' ? n : s->p.shell->title_default;
}

unsigned ew_system_standby_min(const ew_system *s)
{
    return k_standby_min[s->sysset[EW_SYSSET_STANDBY] % 3u];
}

int ew_system_sync_mode(const ew_system *s)
{
    return (int)(s->sysset[EW_SYSSET_SYNC] % EW_SYNC_MODES);
}

int ew_system_lockshow(const ew_system *s)
{
    return (int)(s->sysset[EW_SYSSET_LOCKSHOW] % EW_LOCKSHOW_MODES);
}

unsigned ew_system_ghost_scale_pct(const ew_system *s)
{
    return k_ghost_scale_pct[s->sysset[EW_SYSSET_AFTERIMAGE] % 3u];
}

/* ---------------------------------------------------------------- App 設定：有效值 */

/* 在 blob（這個 app 存的 map）裡找某個宣告項使用者改過的值；改過而且仍然合法才回 1 並把值放進 *v（指標指在 blob 裡） */
static int override_for(const uint8_t *blob, size_t bn, const ew_setting_decl *d, sval *v)
{
    const uint8_t *p;
    size_t pn;
    ncbor_r r;

    if (bn == 0 || ew_cbor_map_find(blob, bn, d->key, &p, &pn) != 0) {
        return 0;
    }
    ncbor_r_init(&r, p, pn);
    return read_sval(&r, v) == 0 && check_decl(d, v, NULL) == NULL;
}

size_t ew_settings_effective(ew_system *s, const ew_app_def *def, uint8_t *out, size_t cap)
{
    uint8_t blob[EW_KV_MAX];
    size_t bn = def->ndecls > 0 ? read_map_blob(s, NS_APP, def->id, blob, sizeof(blob)) : 0;
    ncbor_r r;
    ncbor_w w;
    uint64_t pairs, i;

    ncbor_w_init(&w, out, cap);
    ncbor_r_init(&r, def->settings, def->settings_len);
    if (ncbor_r_map(&r, &pairs) != 0) {
        ncbor_w_map(&w, 0);
        return w.overflow ? 0 : w.len;
    }
    ncbor_w_map(&w, pairs);
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kn, vst;
        const ew_setting_decl *d;
        sval v;
        if (ew_r_str(&r, &k, &kn) != 0) {
            return 0;
        }
        vst = r.pos;
        if (ncbor_r_skip(&r) != 0) {
            return 0;
        }
        ncbor_w_textn(&w, k, kn);
        d = find_decl(def, k, kn);
        if (d != NULL && override_for(blob, bn, d, &v)) {
            write_value(&w, d, &v);
        } else {
            ncbor_w_raw(&w, def->settings + vst, r.pos - vst);
        }
    }
    return w.overflow ? 0 : w.len;
}

void ew_settings_deliver(ew_system *s)
{
    size_t n;
    ncbor_w w;

    if (s->rt == NULL || s->fg_def == NULL) {
        return;
    }
    n = ew_settings_effective(s, s->fg_def, s->outbuf, EW_OUT_MAX);
    if (n == 0) {
        return;
    }
    ncbor_w_init(&w, s->msgbuf, EW_MSG_MAX);
    ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "op");
    ncbor_w_text(&w, "settings");
    ncbor_w_text(&w, "settings");
    ncbor_w_raw(&w, s->outbuf, n);
    if (!w.overflow) {
        (void)rt_deliver(s->rt, s->msgbuf, w.len);
    }
}

/* ---------------------------------------------------------------- 開機次數（最近 24 小時） */

static int clock_epoch(ew_system *s, int64_t *epoch)
{
    return s->p.epoch != NULL && s->p.epoch(s->p.ctx, epoch) == 0 && *epoch > 0 ? 0 : -1;     /* 時鐘還沒校準＝非 0 */
}

/* 讀「開機時間」的環（最多 BOOT_RING 筆，由舊到新） */
static unsigned read_boots(ew_system *s, int64_t out[BOOT_RING])
{
    uint8_t buf[EW_KV_MAX];
    size_t n = 0;
    ncbor_r r;
    uint64_t cnt, i;
    unsigned k = 0;

    if (kv_read(s, NS_SYS, KEY_BOOTS, buf, sizeof(buf), &n) != 0) {
        return 0;
    }
    ncbor_r_init(&r, buf, n);
    if (ncbor_r_array(&r, &cnt) != 0) {
        return 0;
    }
    for (i = 0; i < cnt && k < BOOT_RING; ++i) {
        int64_t x;
        if (ncbor_r_int(&r, &x) != 0) {
            break;
        }
        out[k++] = x;
    }
    return k;
}

void ew_settings_note_boot(ew_system *s, uint32_t now)
{
    int64_t ring[BOOT_RING + 1], epoch;
    unsigned n, i, from;
    uint8_t buf[BOOT_RING * 10u + 8u];
    ncbor_w w;

    if (s->boot_noted || (int32_t)(now - s->boot_try_at) < 0) {
        return;
    }
    s->boot_try_at = now + BOOT_RETRY_MS;
    if (clock_epoch(s, &epoch) != 0) {
        if (s->p.kv_put == NULL) {
            s->boot_noted = 1;          /* 存不了就不用等 */
        }
        return;
    }
    s->boot_noted = 1;
    epoch -= (int64_t)((now - s->boot_ms) / 1000u);     /* 這次是什麼時候開的機（時鐘校準得比開機晚） */
    n = read_boots(s, ring);
    ring[n++] = epoch;
    from = n > BOOT_RING ? n - BOOT_RING : 0;
    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_array(&w, n - from);
    for (i = from; i < n; ++i) {
        ncbor_w_int(&w, ring[i]);
    }
    if (!w.overflow) {
        (void)kv_write(s, NS_SYS, KEY_BOOTS, buf, w.len);
    }
}

int ew_settings_boot_wait_ms(const ew_system *s, uint32_t now)
{
    int32_t d;

    if (s->boot_noted) {
        return -1;
    }
    d = (int32_t)(s->boot_try_at - now);
    return d < 0 ? 0 : (int)d;
}

/* ---------------------------------------------------------------- sys.settings */

static size_t ok_result(ew_system *s)
{
    ncbor_w w;
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    return w.overflow ? 0 : w.len;
}

static size_t fail(ew_system *s, const char *why)
{
    return ew_result_error(s, why);
}

typedef struct {
    const char *id;
    size_t idn;
    const char *key;
    size_t keyn;
    int shown;
    sval value;
    const char *op;
    size_t opn;
    int has_id, has_key, has_shown, has_value, has_op;
    const uint8_t *value_raw;
    size_t value_len;
} sargs;

static int parse_args(const uint8_t *args, size_t n, sargs *a)
{
    ncbor_r r;
    uint64_t pairs, i;

    memset(a, 0, sizeof(*a));
    if (n == 0) {
        return 0;
    }
    ncbor_r_init(&r, args, n);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kn;
        if (ew_r_str(&r, &k, &kn) != 0) {
            return -1;
        }
        if (kn == 2 && memcmp(k, "id", 2) == 0) {
            if (ew_r_str(&r, &a->id, &a->idn) != 0) {
                return -1;
            }
            a->has_id = 1;
        } else if (kn == 3 && memcmp(k, "key", 3) == 0) {
            if (ew_r_str(&r, &a->key, &a->keyn) != 0) {
                return -1;
            }
            a->has_key = 1;
        } else if (kn == 2 && memcmp(k, "op", 2) == 0) {
            if (ew_r_str(&r, &a->op, &a->opn) != 0) {
                return -1;
            }
            a->has_op = 1;
        } else if (kn == 5 && memcmp(k, "shown", 5) == 0) {
            int b = 0;
            if (ncbor_r_bool(&r, &b) != 0) {
                return -1;
            }
            a->shown = b != 0;
            a->has_shown = 1;
        } else if (kn == 5 && memcmp(k, "value", 5) == 0) {
            const size_t st = r.pos;
            if (read_sval(&r, &a->value) != 0) {
                return -1;
            }
            a->value_raw = args + st;
            a->value_len = r.pos - st;
            a->has_value = 1;
        } else if (ncbor_r_skip(&r) != 0) {
            return -1;
        }
    }
    return 0;
}

static int id_is(const ew_app_def *d, const char *id, size_t n)
{
    return strlen(d->id) == n && memcmp(d->id, id, n) == 0;
}

static const ew_app_def *find_app(const ew_system *s, const char *id, size_t n)
{
    unsigned i;
    for (i = 0; i < ew_app_count(s); ++i) {
        if (id_is(ew_app_at(s, i), id, n)) {
            return ew_app_at(s, i);
        }
    }
    return NULL;
}

/* 系統 app（設定 app）可以讀寫任何 App 的設定；一般 App 只能碰自己的 */
static int may_touch(const ew_system *s, const ew_app_def *target)
{
    return ew_caller_is_system(s) || (s->fg_def != NULL && s->fg_def == target);
}

static void put_item_head(ncbor_w *w, const char *key, const char *label, const char *kind, unsigned extra)
{
    ncbor_w_map(w, 5u + extra);
    ncbor_w_text(w, "key");
    ncbor_w_text(w, key);
    ncbor_w_text(w, "label");
    ncbor_w_text(w, label);
    ncbor_w_text(w, "kind");
    ncbor_w_text(w, kind);
}

static size_t sys_system(ew_system *s)
{
    ncbor_w w;
    unsigned i, j;

    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "items");
    ncbor_w_array(&w, EW_SYSSET_COUNT);
    for (i = 0; i < EW_SYSSET_COUNT; ++i) {
        const sys_item *it = &k_sys[i];
        put_item_head(&w, it->key, it->label, "choice", 1);
        ncbor_w_text(&w, "value");
        ncbor_w_text(&w, it->opts[s->sysset[i] % it->nopts]);
        ncbor_w_text(&w, "default");
        ncbor_w_text(&w, it->opts[it->def]);
        ncbor_w_text(&w, "options");
        ncbor_w_array(&w, it->nopts);
        for (j = 0; j < it->nopts; ++j) {
            ncbor_w_text(&w, it->opts[j]);
        }
    }
    return w.overflow ? fail(s, "too_large: result does not fit") : w.len;
}

static size_t sys_set(ew_system *s, const sargs *a)
{
    unsigned i, j;

    if (!a->has_key || !a->has_value) {
        return fail(s, "bad_args: key、value");
    }
    if (!ew_caller_is_system(s)) {
        return fail(s, "denied: 只有系統 app 可以改系統設定");
    }
    for (i = 0; i < EW_SYSSET_COUNT; ++i) {
        if (strlen(k_sys[i].key) == a->keyn && memcmp(k_sys[i].key, a->key, a->keyn) == 0) {
            break;
        }
    }
    if (i >= EW_SYSSET_COUNT) {
        return fail(s, "找不到這項系統設定");
    }
    for (j = 0; j < k_sys[i].nopts; ++j) {
        if (text_is(&a->value, k_sys[i].opts[j])) {
            break;
        }
    }
    if (j >= k_sys[i].nopts) {
        return fail(s, "不是這一項的選項");
    }
    {
        uint8_t set[EW_SYSSET_COUNT];
        int saved;
        memcpy(set, s->sysset, sizeof(set));
        set[i] = (uint8_t)j;
        saved = save_sys(s, set) == 0;
        if (!saved && s->p.kv_put != NULL) {     /* 先存好才套用：存不下就什麼都沒變，畫面、行為和重開機之後是同一個值 */
            return fail(s, "沒有改：存不下這個設定（儲存空間有問題或已滿）");
        }
        s->sysset[i] = (uint8_t)j;
        apply_sys(s);
        return saved ? ok_result(s) : fail(s, "這台裝置存不了設定（重開機會回到原來的值）");       /* 沒有持久的儲存：只活到重開機 */
    }
}

/* App 的權限（唯讀；Hub 之後管「先問我」）：由它需要的能力種類推出來 */
static void perm_flags(const ew_system *s, const ew_app_def *def, int *net, int *notify, int *control, int *overlay)
{
    unsigned i, j;

    *net = *notify = *control = *overlay = 0;
    for (i = 0; i < def->nneeds; ++i) {
        const char *kind = def->needs[i].kind;
        const char *perm = "read";
        int local = 0;
        for (j = 0; j < ew_catalog_count; ++j) {
            if (strcmp(ew_catalog[j].kind, kind) == 0) {
                perm = ew_catalog[j].permission;
            }
        }
        for (j = 0; j < s->nlcaps; ++j) {
            if (strcmp(s->lcaps[j].kind, kind) == 0) {
                local = 1;
            }
        }
        if (strcmp(perm, "network") == 0) {
            *net = 1;
        }
        if (strcmp(kind, "sys.notify") == 0) {
            *notify = 1;
        }
        if (strcmp(perm, "control") == 0 && !local) {      /* 控制「別的裝置」：本機沒有、要向主機借的 control 能力 */
            *control = 1;
        }
        if (strcmp(perm, "overlay") == 0) {                /* 疊在畫面上、看畫面（sys.overlay、sys.inspect、sys.capture）：只有用得到的 App 才有這一列 */
            *overlay = 1;
        }
    }
}

/* 一項權限：內建的系統 app 一律「自動」（唯讀）；其他 app 用得到的才能改（key、options 給 app_perm 用）；用不到的就是「用不到」 */
static void put_perm(ncbor_w *w, ew_system *s, const ew_app_def *def, const char *label, int used, int perm)
{
    if (!used || def->system) {
        ncbor_w_map(w, 2);
        ncbor_w_text(w, "label");
        ncbor_w_text(w, label);
        ncbor_w_text(w, "value");
        ncbor_w_text(w, used ? "自動" : "用不到");
        return;
    }
    ncbor_w_map(w, 4);
    ncbor_w_text(w, "label");
    ncbor_w_text(w, label);
    ncbor_w_text(w, "value");
    ncbor_w_text(w, ew_perm_state_label(ew_perm_state(s, def, perm)));
    ncbor_w_text(w, "key");
    ncbor_w_text(w, ew_perm_name(perm));
    ncbor_w_text(w, "options");
    ncbor_w_array(w, 3);
    ncbor_w_text(w, ew_perm_state_label(EW_PERM_AUTO));
    ncbor_w_text(w, ew_perm_state_label(EW_PERM_ASK));
    ncbor_w_text(w, ew_perm_state_label(EW_PERM_DENY));
}

/* 改某個非系統 App 的一項權限（設定 app 與詢問頁用） */
static size_t sys_app_perm(ew_system *s, const sargs *a)
{
    const ew_app_def *def;
    int perm, state = -1;

    if (!a->has_id || !a->has_key || !a->has_value || a->value.type != SV_TEXT) {
        return fail(s, "bad_args: id、key、value");
    }
    if (!ew_caller_is_system(s)) {
        return fail(s, "denied: 只有系統 app 可以改權限");
    }
    def = find_app(s, a->id, a->idn);
    if (def == NULL) {
        return fail(s, "找不到這個 app");
    }
    if (def->system) {
        return fail(s, "denied: 內建的系統 app 一律自動");
    }
    perm = ew_perm_key(a->key, a->keyn);
    if (perm < 0) {
        return fail(s, "bad_args: key 要是 net、notify、control 或 overlay");
    }
    for (state = 0; state <= EW_PERM_DENY; ++state) {
        const char *l = ew_perm_state_label(state);
        if (strlen(l) == a->value.n && memcmp(l, a->value.s, a->value.n) == 0) {
            break;
        }
    }
    if (state > EW_PERM_DENY) {
        return fail(s, "bad_args: value 要是 自動、先問我 或 不允許");
    }
    if (ew_perm_set(s, def, perm, state) != 0) {
        return fail(s, "這台裝置存不了權限");
    }
    return ok_result(s);
}

static size_t sys_app(ew_system *s, const sargs *a)
{
    const ew_app_def *def;
    uint8_t blob[EW_KV_MAX];
    size_t bn;
    ncbor_w w;
    unsigned i, j, n_out;
    int net, notify, control, overlay;
    int home = -1;                                   /* 放在首頁：-1＝這個 app 沒有小工具 */

    if (!a->has_id) {
        return fail(s, "bad_args: id");
    }
    def = find_app(s, a->id, a->idn);
    if (def == NULL) {
        return fail(s, "找不到這個 app");
    }
    if (!may_touch(s, def)) {
        return fail(s, "denied: 只能讀自己的設定");
    }
    bn = read_map_blob(s, NS_APP, def->id, blob, sizeof(blob));
    if (def->widget_sizes != 0) {
        home = ew_widget_shown(s, def->id);          /* T8 的 ui.widget 版面：放上首頁與否 */
    }
    perm_flags(s, def, &net, &notify, &control, &overlay);
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    n_out = 6u + (home >= 0 ? 1u : 0u);
    ncbor_w_map(&w, n_out);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "id");
    ncbor_w_text(&w, def->id);
    ncbor_w_text(&w, "name");
    ncbor_w_text(&w, def->name);
    ncbor_w_text(&w, "tag");
    ncbor_w_text(&w, def->system ? "內建" : "");
    ncbor_w_text(&w, "items");
    ncbor_w_array(&w, def->ndecls);
    for (i = 0; i < def->ndecls; ++i) {
        const ew_setting_decl *d = &def->decls[i];
        sval v;
        const int over = override_for(blob, bn, d, &v);
        const char *kind = d->kind == EW_SET_CHOICE ? "choice" : d->kind == EW_SET_TOGGLE ? "toggle" : d->kind == EW_SET_NUMBER ? "number" : "text";
        unsigned extra = d->kind == EW_SET_CHOICE ? 1u : d->kind == EW_SET_NUMBER ? 3u + (d->unit[0] != '\0' ? 1u : 0u) : d->kind == EW_SET_TEXT ? 1u : 0u;
        put_item_head(&w, d->key, d->label, kind, extra);
        ncbor_w_text(&w, "value");
        if (over && d->kind == EW_SET_TEXT && ew_usb_hides(s, def)) {
            ncbor_w_text(&w, "***");                 /* 文字設定可能是使用者填的 token：USB 控制開著時，線上與設定頁（截圖看得到）都只看得出有沒有填；App 自己照常讀得到 */
        } else if (over) {
            write_value(&w, d, &v);
        } else {
            write_default(&w, d);
        }
        ncbor_w_text(&w, "default");
        write_default(&w, d);
        if (d->kind == EW_SET_CHOICE) {
            ncbor_w_text(&w, "options");
            ncbor_w_array(&w, d->nopts);
            for (j = 0; j < d->nopts; ++j) {
                ncbor_w_text(&w, d->opts[j]);
            }
        } else if (d->kind == EW_SET_NUMBER) {
            ncbor_w_text(&w, "min");
            ncbor_w_int(&w, d->min_i);
            ncbor_w_text(&w, "max");
            ncbor_w_int(&w, d->max_i);
            ncbor_w_text(&w, "step");
            ncbor_w_int(&w, d->step_i);
            if (d->unit[0] != '\0') {
                ncbor_w_text(&w, "unit");
                ncbor_w_text(&w, d->unit);
            }
        } else if (d->kind == EW_SET_TEXT) {
            ncbor_w_text(&w, "max_len");
            ncbor_w_uint(&w, d->max_len);
        }
    }
    if (home >= 0) {
        ncbor_w_text(&w, "home");
        ncbor_w_bool(&w, home != 0);
    }
    ncbor_w_text(&w, "perms");
    ncbor_w_array(&w, overlay ? 4u : 3u);
    put_perm(&w, s, def, "連網路", net, EW_PERM_NET);
    put_perm(&w, s, def, "發通知", notify, EW_PERM_NOTIFY);
    put_perm(&w, s, def, "控制其他裝置", control, EW_PERM_CONTROL);
    if (overlay) {
        put_perm(&w, s, def, "疊在畫面上、看畫面", overlay, EW_PERM_OVERLAY);
    }
    return w.overflow ? fail(s, "too_large: result does not fit") : w.len;
}

/* app 被移除：它的 App 設定一起刪掉 */
void ew_settings_drop_app(ew_system *s, const char *app_id)
{
    char full[64];

    if (s->p.kv_del != NULL) {
        kv_full(full, sizeof(full), NS_APP, app_id);
        (void)s->p.kv_del(s->p.ctx, full);
    }
}

/* 改完某個 App 的存放之後：寫進去、前景就是它的話安排送 settings 事件 */
static size_t commit_app(ew_system *s, const ew_app_def *def, const uint8_t *blob, size_t bn, int deleting)
{
    if (s->p.kv_put == NULL) {
        return fail(s, "這台裝置存不了設定");
    }
    if (deleting) {
        if (s->p.kv_del != NULL) {
            char full[64];
            uint8_t left[EW_KV_MAX];
            size_t ln = 0;
            kv_full(full, sizeof(full), NS_APP, def->id);
            (void)s->p.kv_del(s->p.ctx, full);       /* 本來就沒有的鍵，平台可能回錯：刪了沒有看讀不讀得到 */
            if (kv_read(s, NS_APP, def->id, left, sizeof(left), &ln) == 0) {
                return fail(s, "沒有改：清不掉存著的設定（儲存空間有問題）");
            }
        } else {
            static const uint8_t empty_map[] = {0xa0};
            if (kv_write(s, NS_APP, def->id, empty_map, sizeof(empty_map)) != 0) {
                return fail(s, "沒有改：清不掉存著的設定（儲存空間有問題）");
            }
        }
    } else if (kv_write(s, NS_APP, def->id, blob, bn) != 0) {
        return fail(s, "存不下這個設定（儲存空間有問題或已滿）");
    }
    if (s->fg_def == def) {
        s->settings_event = 1;
    }
    return ok_result(s);
}

static size_t app_put(ew_system *s, const ew_app_def *def, const char *key, const uint8_t *val, size_t valn)
{
    uint8_t old[EW_KV_MAX], out[EW_KV_MAX + 64u];
    const size_t on = read_map_blob(s, NS_APP, def->id, old, sizeof(old));
    const size_t n = map_put(on > 0 ? old : NULL, on, key, val, valn, out, sizeof(out));

    if (n == 0 || n > EW_KV_MAX) {
        return fail(s, "存不下這個設定（儲存空間有問題或已滿）");
    }
    return commit_app(s, def, out, n, 0);
}

static size_t sys_app_set(ew_system *s, const sargs *a)
{
    const ew_app_def *def;
    const ew_setting_decl *d;
    const char *why;
    uint8_t enc[EW_KV_MAX / 2];
    ncbor_w w;
    char key[32];

    if (!a->has_id || !a->has_key || !a->has_value) {
        return fail(s, "bad_args: id、key、value");
    }
    def = find_app(s, a->id, a->idn);
    if (def == NULL) {
        return fail(s, "找不到這個 app");
    }
    if (!may_touch(s, def)) {
        return fail(s, "denied: 一般 App 只能改自己的設定");
    }
    d = find_decl(def, a->key, a->keyn);
    if (d == NULL) {
        return fail(s, "這個 App 沒有宣告這項設定");
    }
    why = check_decl(d, &a->value, NULL);
    if (why != NULL) {
        char err[96];
        snprintf(err, sizeof(err), "「%s」的值不對：%s", d->label, why);
        return fail(s, err);
    }
    ncbor_w_init(&w, enc, sizeof(enc));
    write_value(&w, d, &a->value);
    if (w.overflow) {
        return fail(s, "太長");
    }
    snprintf(key, sizeof(key), "%.*s", (int)a->keyn, a->key);
    return app_put(s, def, key, enc, w.len);
}

static size_t sys_app_reset(ew_system *s, const sargs *a)
{
    const ew_app_def *def;

    if (!a->has_id) {
        return fail(s, "bad_args: id");
    }
    def = find_app(s, a->id, a->idn);
    if (def == NULL) {
        return fail(s, "找不到這個 app");
    }
    if (!may_touch(s, def)) {
        return fail(s, "denied: 一般 App 只能改自己的設定");
    }
    return commit_app(s, def, NULL, 0, 1);
}

static size_t sys_app_home(ew_system *s, const sargs *a)
{
    const ew_app_def *def;
    char id[40];

    if (!a->has_id || !a->has_shown) {
        return fail(s, "bad_args: id、shown");
    }
    def = find_app(s, a->id, a->idn);
    if (def == NULL) {
        return fail(s, "找不到這個 app");
    }
    if (!ew_caller_is_system(s)) {
        return fail(s, "denied: 只有系統 app 可以安排首頁");
    }
    if (def->widget_sizes == 0) {
        return fail(s, "這個 App 沒有小工具，不能放在首頁");
    }
    snprintf(id, sizeof(id), "%s", def->id);
    switch (ew_widget_set_shown(s, id, a->shown)) {
    case 0: break;
    case -1: return fail(s, "首頁還沒有這個 App 的位置");
    default: return fail(s, "沒有改：存不下首頁的安排（儲存空間有問題或已滿）");
    }
    return ok_result(s);
}

static size_t sys_open(ew_system *s, const sargs *a)
{
    const ew_app_def *def;

    if (!a->has_id) {
        return fail(s, "bad_args: id");
    }
    if (!ew_caller_is_system(s)) {
        return fail(s, "denied: 只有系統 app 可以打開設定頁");
    }
    s->open_op[0] = '\0';
    if (a->has_op && !((a->opn == 6 && memcmp(a->op, "remove", 6) == 0) || (a->opn == 8 && memcmp(a->op, "rollback", 8) == 0))) {
        return fail(s, "bad_args: op");
    }
    if (a->idn == 7 && memcmp(a->id, "@update", 7) == 0) {          /* 設定的更新頁（不是哪個 App 的設定） */
        if (ew_app_find(s, "settings") == NULL) {
            return fail(s, "這個映像沒有設定 app");
        }
        snprintf(s->open_arg, sizeof(s->open_arg), "@update");
        snprintf(s->pending_launch, sizeof(s->pending_launch), "settings");
        return ok_result(s);
    }
    def = find_app(s, a->id, a->idn);
    if (def == NULL) {
        return fail(s, "找不到這個 app");
    }
    if (ew_app_find(s, "settings") == NULL) {
        return fail(s, "這個映像沒有設定 app");
    }
    snprintf(s->open_arg, sizeof(s->open_arg), "%s", def->id);
    if (a->has_op) {                                                        /* 直接停在這個 App 的「移除」或「換回上一版」確認頁 */
        snprintf(s->open_op, sizeof(s->open_op), "%.*s", (int)a->opn, a->op);
    }
    snprintf(s->pending_launch, sizeof(s->pending_launch), "settings");     /* 這一輪處理完才換 */
    return ok_result(s);
}

/* 設定頁的「清除殘影」：整頁刷新一次。這一輪事件（含 app 接著發的呼叫）處理完才做（ew_fg_after_turn），畫的是 app 最後送出的那一頁。 */
static size_t sys_clear_afterimage(ew_system *s)
{
    if (!ew_caller_is_system(s)) {
        return fail(s, "denied: 只有系統 app 可以要求整頁刷新");
    }
    s->full_req = 1;
    return ok_result(s);
}

/* 設定頁的「移除」「換回上一版」：和 Hub 的 sys.install.remove／rollback 同一個入口（install.c ew_install_request），只是呼叫的人是設定 app，不經 Hub，離線也能做。
 * 回來只代表排上了；做完（成功或失敗）由 sys.apps 的 changed 資料點告訴前景的設定 app。 */
static size_t sys_install_op(ew_system *s, const sargs *a, int op)
{
    char id[EW_APP_ID_MAX], err[96];

    if (!a->has_id) {
        return fail(s, "bad_args: id");
    }
    if (!ew_caller_is_system(s)) {
        return fail(s, op == OP_REMOVE ? "denied: 只有系統 app 可以移除 app" : "denied: 只有系統 app 可以退回 app");
    }
    if (a->idn >= sizeof(id)) {
        return fail(s, "bad_args: id");
    }
    memcpy(id, a->id, a->idn);
    id[a->idn] = '\0';
    if (ew_install_request(s, op, id, err, sizeof(err)) != 0) {
        return fail(s, err);
    }
    return ok_result(s);
}

/* 最近 24 小時開機幾次（開機次數環的唯一讀法：sys.settings.info 與 sys.status.get 都呼叫它）；known＝0：時鐘還沒校準、算不出來。 */
unsigned ew_settings_reboots_24h(ew_system *s, int *known)
{
    int64_t ring[BOOT_RING], epoch;
    unsigned n, i, c = 0;

    *known = 0;
    if (clock_epoch(s, &epoch) != 0) {
        return 0;
    }
    n = read_boots(s, ring);
    for (i = 0; i < n; ++i) {
        if (ring[i] >= epoch - DAY_S) {
            ++c;
        }
    }
    *known = 1;
    return c;
}

static size_t sys_info(ew_system *s)
{
    ncbor_w w;
    int known;
    const unsigned c = ew_settings_reboots_24h(s, &known);

    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "reboots_24h");
    ncbor_w_int(&w, known ? (int64_t)c : -1);
    return w.overflow ? 0 : w.len;
}

size_t ew_prov_settings(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    sargs a;

    if (parse_args(args, n, &a) != 0) {
        return fail(s, "bad_args: need a map");
    }
    if (strcmp(method, "system") == 0) {
        return sys_system(s);
    }
    if (strcmp(method, "set") == 0) {
        return sys_set(s, &a);
    }
    if (strcmp(method, "app") == 0) {
        return sys_app(s, &a);
    }
    if (strcmp(method, "app_set") == 0) {
        return sys_app_set(s, &a);
    }
    if (strcmp(method, "app_reset") == 0) {
        return sys_app_reset(s, &a);
    }
    if (strcmp(method, "app_home") == 0) {
        return sys_app_home(s, &a);
    }
    if (strcmp(method, "app_perm") == 0) {
        return sys_app_perm(s, &a);
    }
    if (strcmp(method, "open") == 0) {
        return sys_open(s, &a);
    }
    if (strcmp(method, "app_remove") == 0) {
        return sys_install_op(s, &a, OP_REMOVE);
    }
    if (strcmp(method, "app_rollback") == 0) {
        return sys_install_op(s, &a, OP_ROLLBACK);
    }
    if (strcmp(method, "info") == 0) {
        return sys_info(s);
    }
    if (strcmp(method, "clear_afterimage") == 0) {
        return sys_clear_afterimage(s);
    }
    return ew_result_not_supported(s, "sys.settings", method);
}
