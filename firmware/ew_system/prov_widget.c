/* ui.widget：首頁的小工具（快照模式）。
 *
 * App 有新資料時發布一張「小工具畫面」（以小工具左上角為原點的場景片段，加上大小）；系統只存最後一張、負責排版，App 沒在跑也照樣顯示。
 * 快照放 PSRAM（plat.alloc），同時經 plat.kv_put 存進 sys 分區（重開機後首頁照樣有內容）；每個 app 一份、上限 EW_WIDGET_MAX_BYTES。
 * 發布時系統驗證：場景裡每個元素都要落在格子裡（超出整份拒絕並指出第幾個）、元素數有上限、size 要在 app.toml 的 [widget] sizes 裡。
 * 兩條路進來：本機 app（經 do_call，呼叫者是前景 app）與 Hub 上的 app（經 node_core 的 ext_call，net task，呼叫者用 app 參數自報）；
 * 所以這裡的函式都不碰 ui task 的緩衝（argbuf／outbuf）——結果寫進呼叫端給的 out。
 *
 * 順序、拿掉與否是「首頁的版面」（編輯首頁用）：存在 kv 的 w/_layout。 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

#define KEY_LAYOUT "w/_layout"

/* ---- 小工具 */

static unsigned size_mask(const char *s, size_t n)
{
    if (n == 5 && memcmp(s, "small", 5) == 0) {
        return EW_WSIZE_SMALL;
    }
    if (n == 4 && memcmp(s, "wide", 4) == 0) {
        return EW_WSIZE_WIDE;
    }
    return 0;
}

static const char *size_name(unsigned m)
{
    return m == EW_WSIZE_WIDE ? "wide" : "small";
}

static size_t put_ok(uint8_t *out, size_t cap)
{
    ncbor_w w;
    ncbor_w_init(&w, out, cap);
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    return w.overflow ? 0 : w.len;
}

static size_t put_err(uint8_t *out, size_t cap, const char *error)
{
    ncbor_w w;
    ncbor_w_init(&w, out, cap);
    ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 0);
    ncbor_w_text(&w, "error");
    ncbor_w_text(&w, error);
    return w.overflow ? 0 : w.len;
}

int ew_caller_is_system(const ew_system *s)
{
    return ew_usb_calling(s) || (s->fg_kind == EW_FG_APP && s->fg_def != NULL && s->fg_def->system);
}

static int64_t now_epoch(ew_system *s)
{
    int64_t e = 0;
    if (s->p.epoch != NULL && s->p.epoch(s->p.ctx, &e) == 0 && e > 0) {
        return e;
    }
    return 0;
}

/* ---- 格子表（呼叫時要持有 ew_lock） */

static ew_widget *w_find(ew_system *s, const char *app)
{
    unsigned i;
    for (i = 0; i < s->nwidgets; ++i) {
        if (strcmp(s->widgets[i].app, app) == 0) {
            return &s->widgets[i];
        }
    }
    return NULL;
}

static ew_widget *w_slot(ew_system *s, const char *app)
{
    ew_widget *w = w_find(s, app);
    if (w != NULL) {
        return w;
    }
    if (s->nwidgets >= EW_MAX_WIDGETS || strlen(app) >= EW_APP_ID_MAX) {
        return NULL;
    }
    w = &s->widgets[s->nwidgets++];
    memset(w, 0, sizeof(*w));
    snprintf(w->app, sizeof(w->app), "%s", app);
    w->shown = 1;
    return w;
}

static const char *w_name(const ew_system *s, const ew_widget *w)
{
    const ew_app_def *d = ew_app_find(s, w->app);
    if (d != NULL) {
        return d->name;
    }
    return w->name[0] != '\0' ? w->name : w->app;
}

/* A widget whose snapshot only the system's pass refreshes (app.toml [widget] pass) says how the device is while it is in use (battery, Wi-Fi, the Hub); it is made when the home opens and cannot be
 * made while the device is locked, so the lock screen does not show it (the lock screen shows the time of the last sync instead, lockscreen.c). */
static int w_live(const ew_system *s, const ew_widget *w)
{
    const ew_app_def *d = ew_app_find(s, w->app);
    return d != NULL && d->widget_pass != 0;
}

/* ---- 驗證：場景的每個元素都落在 cw×ch 的格子裡 */

typedef struct {
    int64_t x, y, w, h;
    int has_x, has_y, has_w, has_h;
    int kind;       /* 0 其他、1 text、2 rect、3 mask、4 image、5 polyline */
    int pts_ok;
} elem;

static int read_elem(ncbor_r *r, elem *e, int cw, int ch)
{
    uint64_t pairs, i;
    memset(e, 0, sizeof(*e));
    e->pts_ok = 1;
    if (ncbor_r_map(r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ew_r_str(r, &k, &kl) != 0) {
            return -1;
        }
        if (kl == 4 && memcmp(k, "kind", 4) == 0) {
            const char *v;
            size_t vl;
            if (ew_r_str(r, &v, &vl) != 0) {
                return -1;
            }
            e->kind = (vl == 4 && memcmp(v, "text", 4) == 0) ? 1 : (vl == 4 && memcmp(v, "rect", 4) == 0) ? 2 :
                      (vl == 4 && memcmp(v, "mask", 4) == 0) ? 3 : (vl == 5 && memcmp(v, "image", 5) == 0) ? 4 :
                      (vl == 8 && memcmp(v, "polyline", 8) == 0) ? 5 : 0;
        } else if (kl == 1 && (k[0] == 'x' || k[0] == 'y' || k[0] == 'w' || k[0] == 'h')) {
            int64_t v;
            if (ncbor_r_int(r, &v) != 0) {
                return -1;
            }
            if (k[0] == 'x') { e->x = v; e->has_x = 1; }
            else if (k[0] == 'y') { e->y = v; e->has_y = 1; }
            else if (k[0] == 'w') { e->w = v; e->has_w = 1; }
            else { e->h = v; e->has_h = 1; }
        } else if (kl == 6 && memcmp(k, "points", 6) == 0) {
            uint64_t n, j;
            if (ncbor_r_array(r, &n) != 0) {
                return -1;
            }
            for (j = 0; j < n; ++j) {
                int64_t v;
                if (ncbor_r_int(r, &v) != 0) {
                    return -1;
                }
                if (v < 0 || v >= (int64_t)((j & 1u) ? ch : cw)) {
                    e->pts_ok = 0;
                }
            }
        } else if (ncbor_r_skip(r) != 0) {
            return -1;
        }
    }
    return 0;
}

/* 回 0＝通過；否則 *bad 是第幾個元素（1 起），0＝場景本身不合形狀 */
static int scene_check(const uint8_t *scene, size_t n, int cw, int ch, unsigned *bad)
{
    ncbor_r r;
    uint64_t pairs, i;
    int saw_elements = 0;

    *bad = 0;
    ncbor_r_init(&r, scene, n);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ew_r_str(&r, &k, &kl) != 0) {
            return -1;
        }
        if (kl == 8 && memcmp(k, "elements", 8) == 0) {
            uint64_t cnt, j;
            if (ncbor_r_array(&r, &cnt) != 0) {
                return -1;
            }
            saw_elements = 1;
            if (cnt > EW_WIDGET_MAX_ELEMS) {
                *bad = EW_WIDGET_MAX_ELEMS + 1u;
                return -2;
            }
            for (j = 0; j < cnt; ++j) {
                elem e;
                int ok;
                if (read_elem(&r, &e, cw, ch) != 0) {
                    return -1;
                }
                switch (e.kind) {
                case 2: case 3: case 4:
                    ok = e.has_x && e.has_y && e.has_w && e.has_h && e.x >= 0 && e.y >= 0 && e.w > 0 && e.h > 0 &&
                         e.x + e.w <= cw && e.y + e.h <= ch;
                    break;
                case 1:
                    ok = e.has_x && e.has_y && e.x >= 0 && e.y >= 0 && e.x < cw && e.y < ch;
                    break;
                case 5:
                    ok = e.pts_ok;
                    break;
                default:
                    ok = 0;
                    break;
                }
                if (!ok) {
                    *bad = (unsigned)j + 1u;
                    return -2;
                }
            }
        } else if (ncbor_r_skip(&r) != 0) {
            return -1;
        }
    }
    return saw_elements ? 0 : -1;
}

/* ---- 存取（kv） */

/* 首頁安排的一次改動（使用者改的）：shown（has_shown）、和另一格交換位置（swap 不是空字串）、或整個回到預設（reset） */
typedef struct {
    char app[EW_APP_ID_MAX], swap[EW_APP_ID_MAX];
    int has_shown, shown, reset;
} layout_change;

/* 套用到記憶體裡的版面；持有鎖時呼叫。用 app 的名字找，不用位置：存檔的時候沒有鎖，格子可能多了或少了 */
static void layout_apply_locked(ew_system *s, const layout_change *c)
{
    ew_widget tmp, *e, *o;
    unsigned i, j, at = 0;

    if (!c->reset) {
        e = w_find(s, c->app);
        o = c->swap[0] != '\0' ? w_find(s, c->swap) : NULL;
        if (e != NULL && c->has_shown) {
            e->shown = c->shown != 0;
        }
        if (e != NULL && o != NULL) {
            tmp = *e;
            *e = *o;
            *o = tmp;
        }
        return;
    }
    /* 預設順序：宣告了 [widget] 的系統 app 依 app 表的順序在前，Hub 上的 app 依原本的相對順序接在後面 */
    for (i = 0; i < ew_app_count(s); ++i) {
        e = w_find(s, ew_app_at(s, i)->id);
        if (e != NULL && (j = (unsigned)(e - s->widgets)) >= at) {
            tmp = *e;
            memmove(&s->widgets[at + 1u], &s->widgets[at], (j - at) * sizeof(tmp));
            s->widgets[at++] = tmp;
        }
    }
    for (i = 0; i < s->nwidgets; ++i) {
        s->widgets[i].shown = 1;
    }
}

#define LAYOUT_MAX (EW_MAX_WIDGETS * (EW_APP_ID_MAX + 4) * 2 + 64)

/* 版面寫成 CBOR（名單、順序、拿掉的）；持有鎖時呼叫。0＝放不下 */
static size_t layout_encode_locked(const ew_system *s, uint8_t *buf, size_t cap)
{
    ncbor_w w;
    unsigned i, nh = 0;

    ncbor_w_init(&w, buf, cap);
    ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "order");
    ncbor_w_array(&w, s->nwidgets);
    for (i = 0; i < s->nwidgets; ++i) {
        ncbor_w_text(&w, s->widgets[i].app);
        nh += s->widgets[i].shown ? 0u : 1u;
    }
    ncbor_w_text(&w, "hidden");
    ncbor_w_array(&w, nh);
    for (i = 0; i < s->nwidgets; ++i) {
        if (!s->widgets[i].shown) {
            ncbor_w_text(&w, s->widgets[i].app);
        }
    }
    return w.overflow ? 0 : w.len;
}

/* 0＝存好了 */
static int layout_write(ew_system *s, const uint8_t *buf, size_t n)
{
    if (n == 0 || s->p.kv_put(s->p.ctx, KEY_LAYOUT, buf, n) != 0) {
        ew_logf(s, "widgets: could not save the layout");
        return -1;
    }
    return 0;
}

/* 格子多了或少了（發布、清掉）：版面跟著存。存不下只記一行，下一次改動再存一次整份 */
static void layout_save(ew_system *s)
{
    uint8_t buf[LAYOUT_MAX];
    size_t n;

    if (s->p.kv_put == NULL) {
        return;
    }
    ew_lock(s);
    n = layout_encode_locked(s, buf, sizeof(buf));
    ew_unlock(s);
    (void)layout_write(s, buf, n);
}

/* 使用者改首頁的安排：先存改了之後的樣子，存好才套用；存不下就什麼都沒變（畫面和重開機之後是同一個樣子）。沒有持久儲存的裝置直接套用（只活到重開機）。0＝改好了 */
static int layout_change_do(ew_system *s, const layout_change *c)
{
    if (s->p.kv_put != NULL) {
        uint8_t buf[LAYOUT_MAX];
        ew_widget before[EW_MAX_WIDGETS];
        size_t n;

        ew_lock(s);
        memcpy(before, s->widgets, sizeof(before));
        layout_apply_locked(s, c);
        n = layout_encode_locked(s, buf, sizeof(buf));
        memcpy(s->widgets, before, sizeof(before));
        ew_unlock(s);
        if (layout_write(s, buf, n) != 0) {
            return -1;
        }
    }
    ew_lock(s);
    layout_apply_locked(s, c);
    ew_unlock(s);
    return 0;
}

/* 一張快照存成 w/<app>：{name, size, h, at, remote, scene}。scene 在 raw 裡（已經是合法的 CBOR）。 */
static void snap_save(ew_system *s, const char *app)
{
    uint8_t *buf;
    ncbor_w w;
    char key[EW_APP_ID_MAX + 4];
    ew_widget *wd;

    if (s->p.kv_put == NULL) {
        return;
    }
    buf = (uint8_t *)ew_alloc(s, EW_WIDGET_MAX_BYTES + 256u);
    if (buf == NULL) {
        return;
    }
    ew_lock(s);
    wd = w_find(s, app);
    if (wd == NULL || !wd->has || wd->scene == NULL) {
        ew_unlock(s);
        ew_free(s, buf);
        return;
    }
    ncbor_w_init(&w, buf, EW_WIDGET_MAX_BYTES + 256u);
    ncbor_w_map(&w, 6);
    ncbor_w_text(&w, "name");
    ncbor_w_text(&w, wd->name);
    ncbor_w_text(&w, "size");
    ncbor_w_int(&w, wd->size);
    ncbor_w_text(&w, "h");
    ncbor_w_int(&w, wd->h);
    ncbor_w_text(&w, "at");
    ncbor_w_int(&w, wd->at);
    ncbor_w_text(&w, "remote");
    ncbor_w_bool(&w, wd->remote);
    ncbor_w_text(&w, "scene");
    ncbor_w_raw(&w, wd->scene, wd->len);
    ew_unlock(s);
    snprintf(key, sizeof(key), "w/%s", app);
    if (!w.overflow) {
        if (s->p.kv_put(s->p.ctx, key, buf, w.len) != 0) {
            ew_logf(s, "widgets: could not save the snapshot of %s (it lasts until the next start)", app);
        }
    }
    ew_free(s, buf);
}

static void snap_delete(ew_system *s, const char *app)
{
    char key[EW_APP_ID_MAX + 4];
    if (s->p.kv_del != NULL) {
        snprintf(key, sizeof(key), "w/%s", app);
        (void)s->p.kv_del(s->p.ctx, key);
    }
}

/* 讀回一張存起來的快照（開機時；單執行緒） */
static void snap_load(ew_system *s, const char *app)
{
    uint8_t *buf;
    size_t len = 0;
    char key[EW_APP_ID_MAX + 4];
    ncbor_r r;
    uint64_t pairs, i;
    char name[32] = "";
    int64_t size = 0, h = 0, at = 0;
    int remote = 0;
    const uint8_t *scene = NULL;
    size_t scene_len = 0;
    ew_widget *w;

    buf = (uint8_t *)ew_alloc(s, EW_WIDGET_MAX_BYTES + 256u);
    if (buf == NULL) {
        return;
    }
    snprintf(key, sizeof(key), "w/%s", app);
    if (s->p.kv_get(s->p.ctx, key, buf, EW_WIDGET_MAX_BYTES + 256u, &len) != 0 || len == 0) {
        ew_free(s, buf);
        return;
    }
    ncbor_r_init(&r, buf, len);
    if (ncbor_r_map(&r, &pairs) != 0) {
        ew_free(s, buf);
        return;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ew_r_str(&r, &k, &kl) != 0) {
            break;
        }
        if (kl == 4 && memcmp(k, "name", 4) == 0) {
            const char *v;
            size_t vl;
            if (ew_r_str(&r, &v, &vl) != 0) { break; }
            snprintf(name, sizeof(name), "%.*s", (int)vl, v);
        } else if (kl == 4 && memcmp(k, "size", 4) == 0) {
            if (ncbor_r_int(&r, &size) != 0) { break; }
        } else if (kl == 1 && k[0] == 'h') {
            if (ncbor_r_int(&r, &h) != 0) { break; }
        } else if (kl == 2 && memcmp(k, "at", 2) == 0) {
            if (ncbor_r_int(&r, &at) != 0) { break; }
        } else if (kl == 6 && memcmp(k, "remote", 6) == 0) {
            if (ncbor_r_bool(&r, &remote) != 0) { break; }
        } else if (kl == 5 && memcmp(k, "scene", 5) == 0) {
            const size_t st = r.pos;
            if (ncbor_r_skip(&r) != 0) { break; }
            scene = buf + st;
            scene_len = r.pos - st;
        } else if (ncbor_r_skip(&r) != 0) {
            break;
        }
    }
    if (scene != NULL && scene_len > 0 && scene_len <= EW_WIDGET_MAX_BYTES && (size == (int64_t)EW_WSIZE_SMALL || size == (int64_t)EW_WSIZE_WIDE)) {
        w = w_slot(s, app);
        if (w != NULL) {
            uint8_t *copy = (uint8_t *)ew_alloc(s, scene_len);
            if (copy != NULL) {
                ew_free(s, w->scene);
                memcpy(copy, scene, scene_len);
                w->scene = copy;
                w->len = scene_len;
                w->size = (uint8_t)size;
                w->h = (int16_t)h;
                w->at = at;
                w->remote = remote != 0;
                w->has = 1;
                snprintf(w->name, sizeof(w->name), "%s", name);
            }
        }
    }
    ew_free(s, buf);
}

static void apply_layout(ew_system *s)
{
    uint8_t buf[EW_MAX_WIDGETS * (EW_APP_ID_MAX + 4) * 2 + 64];
    size_t len = 0;
    ncbor_r r;
    uint64_t pairs, i;
    ew_widget sorted[EW_MAX_WIDGETS];
    uint8_t used[EW_MAX_WIDGETS];
    unsigned ns = 0, k;

    if (s->p.kv_get == NULL || s->p.kv_get(s->p.ctx, KEY_LAYOUT, buf, sizeof(buf), &len) != 0 || len == 0) {
        return;
    }
    memset(used, 0, sizeof(used));
    ncbor_r_init(&r, buf, len);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k2;
        size_t kl;
        uint64_t cnt, j;
        if (ew_r_str(&r, &k2, &kl) != 0 || ncbor_r_array(&r, &cnt) != 0) {
            return;
        }
        for (j = 0; j < cnt; ++j) {
            const char *v;
            size_t vl;
            char app[EW_APP_ID_MAX];
            if (ew_r_str(&r, &v, &vl) != 0) {
                return;
            }
            snprintf(app, sizeof(app), "%.*s", (int)(vl < sizeof(app) - 1 ? vl : sizeof(app) - 1), v);
            for (k = 0; k < s->nwidgets; ++k) {
                if (strcmp(s->widgets[k].app, app) != 0) {
                    continue;
                }
                if (kl == 5 && memcmp(k2, "order", 5) == 0 && !used[k]) {
                    used[k] = 1;
                    sorted[ns++] = s->widgets[k];
                } else if (kl == 6 && memcmp(k2, "hidden", 6) == 0) {
                    s->widgets[k].shown = 0;
                }
                break;
            }
        }
    }
    for (k = 0; k < s->nwidgets; ++k) {                      /* 檔案裡沒提到的（新裝的 app）接在後面 */
        if (!used[k]) {
            sorted[ns++] = s->widgets[k];
        }
    }
    /* hidden 是在 order 之前或之後讀到都可以：sorted 是複本，所以重新對一次 */
    for (k = 0; k < ns; ++k) {
        unsigned q;
        for (q = 0; q < s->nwidgets; ++q) {
            if (strcmp(s->widgets[q].app, sorted[k].app) == 0) {
                sorted[k].shown = s->widgets[q].shown;
                break;
            }
        }
    }
    for (k = 0; k < ns; ++k) {
        s->widgets[k] = sorted[k];
    }
}

void ew_widgets_declare(ew_system *s)
{
    unsigned i;

    ew_lock(s);
    for (i = 0; i < ew_app_count(s); ++i) {
        const ew_app_def *d = ew_app_at(s, i);
        if (d->widget_sizes != 0) {
            ew_widget *w = w_slot(s, d->id);
            if (w != NULL && !w->declared) {
                w->declared = 1;
                w->size = (d->widget_sizes & EW_WSIZE_SMALL) ? EW_WSIZE_SMALL : EW_WSIZE_WIDE;
            }
        }
    }
    ew_unlock(s);
}

void ew_widgets_init(ew_system *s)
{
    unsigned i;

    if (s->widgets_ready) {
        return;
    }
    s->widgets_ready = 1;
    ew_widgets_declare(s);
    if (s->p.kv_get != NULL) {
        /* 存過快照的 app：先讀 layout 取得名單（含 Hub 上的遠端 app），再各讀自己的快照 */
        uint8_t buf[EW_MAX_WIDGETS * (EW_APP_ID_MAX + 4) * 2 + 64];
        size_t len = 0;
        if (s->p.kv_get(s->p.ctx, KEY_LAYOUT, buf, sizeof(buf), &len) == 0 && len > 0) {
            ncbor_r r;
            uint64_t pairs, p;
            ncbor_r_init(&r, buf, len);
            if (ncbor_r_map(&r, &pairs) == 0) {
                for (p = 0; p < pairs; ++p) {
                    const char *k;
                    size_t kl;
                    uint64_t cnt, j;
                    if (ew_r_str(&r, &k, &kl) != 0 || ncbor_r_array(&r, &cnt) != 0) {
                        break;
                    }
                    for (j = 0; j < cnt; ++j) {
                        const char *v;
                        size_t vl;
                        char app[EW_APP_ID_MAX];
                        if (ew_r_str(&r, &v, &vl) != 0) {
                            break;
                        }
                        if (kl == 5 && memcmp(k, "order", 5) == 0 && vl < sizeof(app)) {
                            snprintf(app, sizeof(app), "%.*s", (int)vl, v);
                            snap_load(s, app);
                        }
                    }
                }
            }
        }
        for (i = 0; i < s->nwidgets; ++i) {                  /* 宣告了 [widget] 的 app 沒進名單（舊檔）也試一下 */
            if (!s->widgets[i].has) {
                char app[EW_APP_ID_MAX];
                snprintf(app, sizeof(app), "%s", s->widgets[i].app);
                snap_load(s, app);
            }
        }
        ew_lock(s);
        apply_layout(s);
        ew_unlock(s);
    }
}

void ew_widgets_free(ew_system *s)
{
    unsigned i;
    for (i = 0; i < s->nwidgets; ++i) {
        ew_free(s, s->widgets[i].scene);
        s->widgets[i].scene = NULL;
    }
    s->nwidgets = 0;
}

/* ---- 發布與拿掉（本機與遠端共用的核心；結果寫進 out） */

typedef struct {
    char app[EW_APP_ID_MAX];
    char name[32];
    unsigned size;
    int h;
    const uint8_t *scene;
    size_t scene_len;
} pub_args;

static int parse_pub(const uint8_t *args, size_t n, pub_args *p)
{
    ncbor_r r;
    uint64_t pairs, i;

    memset(p, 0, sizeof(*p));
    p->h = -1;
    ncbor_r_init(&r, args, n);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k, *v;
        size_t kl, vl;
        if (ew_r_str(&r, &k, &kl) != 0) {
            return -1;
        }
        if (kl == 4 && memcmp(k, "size", 4) == 0) {
            if (ew_r_str(&r, &v, &vl) != 0) { return -1; }
            p->size = size_mask(v, vl);
        } else if (kl == 3 && memcmp(k, "app", 3) == 0) {
            if (ew_r_str(&r, &v, &vl) != 0) { return -1; }
            snprintf(p->app, sizeof(p->app), "%.*s", (int)vl, v);
        } else if (kl == 4 && memcmp(k, "name", 4) == 0) {
            if (ew_r_str(&r, &v, &vl) != 0) { return -1; }
            snprintf(p->name, sizeof(p->name), "%.*s", (int)vl, v);
        } else if (kl == 1 && k[0] == 'h') {
            int64_t hv;
            if (ncbor_r_int(&r, &hv) != 0) { return -1; }
            p->h = (int)hv;
        } else if (kl == 5 && memcmp(k, "scene", 5) == 0) {
            const size_t st = r.pos;
            if (ncbor_r_skip(&r) != 0) { return -1; }
            p->scene = args + st;
            p->scene_len = r.pos - st;
        } else if (ncbor_r_skip(&r) != 0) {
            return -1;
        }
    }
    return 0;
}

static size_t publish_core(ew_system *s, const char *app, int remote, const pub_args *p, uint8_t *out, size_t cap)
{
    int cw, ch;
    unsigned bad = 0;
    const ew_app_def *d = remote ? NULL : ew_app_find(s, app);
    ew_widget *w;
    uint8_t *copy;
    char msg[64];
    int rc;

    if (p->size == 0) {
        return put_err(out, cap, "bad_args: size 要是 small 或 wide");
    }
    if (p->scene == NULL || p->scene_len == 0) {
        return put_err(out, cap, "bad_args: 沒有 scene");
    }
    if (p->scene_len > EW_WIDGET_MAX_BYTES) {
        return put_err(out, cap, "too_large: 一張小工具快照最多 16 KB");
    }
    if (!remote && (d == NULL || (d->widget_sizes & p->size) == 0)) {
        return put_err(out, cap, "not_declared: app.toml 的 [widget] sizes 沒有這個大小");
    }
    cw = p->size == EW_WSIZE_WIDE ? EW_WIDGET_W_WIDE : EW_WIDGET_W_SMALL;
    if (p->size == EW_WSIZE_SMALL) {
        ch = EW_WIDGET_H_SMALL;
    } else {
        ch = p->h > 0 ? p->h : EW_WIDGET_H_WIDE;
        if (ch > EW_WIDGET_H_WIDE_MAX) {
            return put_err(out, cap, "bad_args: wide 的 h 最高 160");
        }
    }
    rc = scene_check(p->scene, p->scene_len, cw, ch, &bad);
    if (rc == -1) {
        return put_err(out, cap, "bad_args: scene 的形狀不對");
    }
    if (rc == -2) {
        snprintf(msg, sizeof(msg), "out_of_cell: 第 %u 個元素超出格子（%d×%d）", bad, cw, ch);
        return put_err(out, cap, msg);
    }
    copy = (uint8_t *)ew_alloc(s, p->scene_len);
    if (copy == NULL) {
        return put_err(out, cap, "no_memory");
    }
    memcpy(copy, p->scene, p->scene_len);
    ew_lock(s);
    w = w_slot(s, app);
    if (w == NULL) {
        ew_unlock(s);
        ew_free(s, copy);
        return put_err(out, cap, "too_many: 首頁的小工具格子滿了");
    }
    if (!w->has || w->len != p->scene_len || w->size != (uint8_t)p->size || w->h != (int16_t)ch || memcmp(w->scene, copy, w->len) != 0) {
        ++s->widget_gen;                     /* 首頁畫出來會不一樣（widget_pass.c）：同樣的內容再發布一次不算 */
    }
    ew_free(s, w->scene);
    w->scene = copy;
    w->len = p->scene_len;
    w->size = (uint8_t)p->size;
    w->h = (int16_t)ch;
    w->remote = remote != 0;
    w->has = 1;
    w->at = now_epoch(s);
    if (remote && p->name[0] != '\0') {
        snprintf(w->name, sizeof(w->name), "%s", p->name);
    }
    ew_unlock(s);
    snap_save(s, app);
    layout_save(s);                          /* 新的遠端 app 第一次發布：名單多一個 */
    return put_ok(out, cap);
}

static size_t clear_core(ew_system *s, const char *app, uint8_t *out, size_t cap)
{
    ew_widget *w;
    int removed = 0;

    ew_lock(s);
    w = w_find(s, app);
    if (w != NULL && w->has) {
        ew_free(s, w->scene);
        w->scene = NULL;
        w->len = 0;
        w->has = 0;
        w->at = 0;
        if (!w->declared) {                  /* 沒有宣告 [widget] 的（Hub 上的 app）整格拿掉 */
            const unsigned idx = (unsigned)(w - s->widgets);
            memmove(&s->widgets[idx], &s->widgets[idx + 1], (s->nwidgets - idx - 1u) * sizeof(ew_widget));
            --s->nwidgets;
        }
        ++s->widget_gen;
        removed = 1;
    }
    ew_unlock(s);
    if (removed) {
        snap_delete(s, app);
        layout_save(s);
    }
    return put_ok(out, cap);
}

/* ---- 本機 app 的呼叫（ui task） */

static int arg_str(const uint8_t *args, size_t n, const char *key, char *dst, size_t dcap)
{
    ncbor_r r;
    uint64_t pairs, i;
    ncbor_r_init(&r, args, n);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k, *v;
        size_t kl, vl;
        if (ew_r_str(&r, &k, &kl) != 0) {
            return -1;
        }
        if (strlen(key) == kl && memcmp(k, key, kl) == 0) {
            if (ew_r_str(&r, &v, &vl) != 0) {
                return -1;
            }
            snprintf(dst, dcap, "%.*s", (int)(vl < dcap - 1 ? vl : dcap - 1), v);
            return 0;
        }
        if (ncbor_r_skip(&r) != 0) {
            return -1;
        }
    }
    return 1;
}

static int arg_int(const uint8_t *args, size_t n, const char *key, int64_t *dst)
{
    ncbor_r r;
    uint64_t pairs, i;
    ncbor_r_init(&r, args, n);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ew_r_str(&r, &k, &kl) != 0) {
            return -1;
        }
        if (strlen(key) == kl && memcmp(k, key, kl) == 0) {
            return ncbor_r_int(&r, dst) == 0 ? 0 : -1;
        }
        if (ncbor_r_skip(&r) != 0) {
            return -1;
        }
    }
    return 1;
}

static int arg_bool(const uint8_t *args, size_t n, const char *key, int *dst)
{
    ncbor_r r;
    uint64_t pairs, i;
    ncbor_r_init(&r, args, n);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ew_r_str(&r, &k, &kl) != 0) {
            return -1;
        }
        if (strlen(key) == kl && memcmp(k, key, kl) == 0) {
            return ncbor_r_bool(&r, dst) == 0 ? 0 : -1;
        }
        if (ncbor_r_skip(&r) != 0) {
            return -1;
        }
    }
    return 1;
}

static size_t do_list(ew_system *s)
{
    ncbor_w w;
    unsigned i, count = 0;
    int customized = 0;

    ew_lock(s);
    for (i = 0; i < s->nwidgets; ++i) {
        count += (s->widgets[i].has || s->widgets[i].declared) ? 1u : 0u;
        customized += s->widgets[i].shown ? 0 : 1;
    }
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "widgets");
    ncbor_w_array(&w, count);
    for (i = 0; i < s->nwidgets; ++i) {
        const ew_widget *e = &s->widgets[i];
        if (!(e->has || e->declared)) {
            continue;
        }
        ncbor_w_map(&w, 9);
        ncbor_w_text(&w, "app");
        ncbor_w_text(&w, e->app);
        ncbor_w_text(&w, "name");
        ncbor_w_text(&w, w_name(s, e));
        ncbor_w_text(&w, "size");
        ncbor_w_text(&w, size_name(e->size));
        ncbor_w_text(&w, "h");
        ncbor_w_int(&w, e->h > 0 ? e->h : (e->size == EW_WSIZE_WIDE ? EW_WIDGET_H_WIDE : EW_WIDGET_H_SMALL));
        ncbor_w_text(&w, "at");
        ncbor_w_int(&w, e->at);
        ncbor_w_text(&w, "remote");
        ncbor_w_bool(&w, e->remote);
        ncbor_w_text(&w, "has");
        ncbor_w_bool(&w, e->has);
        ncbor_w_text(&w, "shown");
        ncbor_w_bool(&w, e->shown);
        ncbor_w_text(&w, "live");
        ncbor_w_bool(&w, w_live(s, e));
    }
    ew_unlock(s);
    ncbor_w_text(&w, "has_layout");
    ncbor_w_bool(&w, customized);
    return w.overflow ? ew_result_error(s, "too_large: result does not fit") : w.len;
}

static size_t do_get(ew_system *s, const uint8_t *args, size_t n)
{
    char app[EW_APP_ID_MAX];
    ncbor_w w;
    ew_widget *e;

    if (arg_str(args, n, "app", app, sizeof(app)) != 0) {
        return ew_result_error(s, "bad_args: app");
    }
    ew_lock(s);
    e = w_find(s, app);
    if (e == NULL || !e->has) {
        ew_unlock(s);
        return ew_result_error(s, "no_widget: 這個 app 還沒有小工具快照");
    }
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, 7);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "size");
    ncbor_w_text(&w, size_name(e->size));
    ncbor_w_text(&w, "h");
    ncbor_w_int(&w, e->h);
    ncbor_w_text(&w, "at");
    ncbor_w_int(&w, e->at);
    ncbor_w_text(&w, "remote");
    ncbor_w_bool(&w, e->remote);
    ncbor_w_text(&w, "name");
    ncbor_w_text(&w, w_name(s, e));
    ncbor_w_text(&w, "scene");
    ncbor_w_raw(&w, e->scene, e->len);
    ew_unlock(s);
    return w.overflow ? ew_result_error(s, "too_large: result does not fit") : w.len;
}

static size_t do_place(ew_system *s, const uint8_t *args, size_t n)
{
    char app[EW_APP_ID_MAX];
    int64_t delta = 0;
    int shown = 0, has_shown;
    layout_change c;
    ew_widget *e;

    if (arg_str(args, n, "app", app, sizeof(app)) != 0) {
        return ew_result_error(s, "bad_args: app");
    }
    (void)arg_int(args, n, "delta", &delta);
    has_shown = arg_bool(args, n, "shown", &shown) == 0;
    memset(&c, 0, sizeof(c));
    memcpy(c.app, app, sizeof(c.app));
    c.has_shown = has_shown;
    c.shown = shown;
    ew_lock(s);
    e = w_find(s, app);
    if (e == NULL) {
        ew_unlock(s);
        return ew_result_error(s, "no_widget");
    }
    if (delta != 0) {                        /* 和上一個（或下一個）「放在首頁上的」交換位置 */
        const int dir = delta < 0 ? -1 : 1;
        int j = (int)(e - s->widgets) + dir;
        while (j >= 0 && j < (int)s->nwidgets && !(s->widgets[j].shown && (s->widgets[j].has || s->widgets[j].declared))) {
            j += dir;
        }
        if (j >= 0 && j < (int)s->nwidgets) {
            memcpy(c.swap, s->widgets[j].app, sizeof(c.swap));
        }
    }
    ew_unlock(s);
    if (layout_change_do(s, &c) != 0) {
        return ew_result_error(s, "not_saved: 存不下首頁的安排，沒有改");
    }
    return put_ok(s->outbuf, EW_OUT_MAX);
}

int ew_widget_shown(ew_system *s, const char *app)
{
    const ew_widget *e;
    int r;

    ew_lock(s);
    e = w_find(s, app);
    r = e == NULL ? -1 : (e->shown ? 1 : 0);
    ew_unlock(s);
    return r;
}

int ew_widget_set_shown(ew_system *s, const char *app, int shown)
{
    layout_change c;
    int there;

    memset(&c, 0, sizeof(c));
    snprintf(c.app, sizeof(c.app), "%s", app);
    c.has_shown = 1;
    c.shown = shown;
    ew_lock(s);
    there = w_find(s, app) != NULL;
    ew_unlock(s);
    if (!there) {
        return -1;
    }
    return layout_change_do(s, &c) == 0 ? 0 : -2;
}

static size_t do_reset(ew_system *s)
{
    layout_change c;

    memset(&c, 0, sizeof(c));
    c.reset = 1;
    if (layout_change_do(s, &c) != 0) {
        return ew_result_error(s, "not_saved: 存不下首頁的安排，沒有改");
    }
    return put_ok(s->outbuf, EW_OUT_MAX);
}

/* app 被移除：它的小工具快照一起清掉 */
void ew_widget_drop(ew_system *s, const char *app)
{
    (void)clear_core(s, app, s->outbuf, EW_OUT_MAX);
}

size_t ew_prov_widget(ew_system *s, const char *method, const uint8_t *args, size_t n)
{

    if (strcmp(method, "publish") == 0 || strcmp(method, "clear") == 0) {
        const char *self = s->fg_def != NULL ? s->fg_def->id : "";
        if (strcmp(method, "clear") == 0) {
            return clear_core(s, self, s->outbuf, EW_OUT_MAX);
        }
        {
            pub_args p;
            /* args 是 Lua 來的（字串都是 bytes）：先把非 bytes 欄位轉回 text，場景 CBOR 才是標準形狀 */
            size_t alen = 0;
            if (n == 0 || ew_cbor_text_fix(args, n, s->argbuf, EW_ARG_MAX, &alen) != 0 || parse_pub(s->argbuf, alen, &p) != 0) {
                return ew_result_error(s, "bad_args");
            }
            return publish_core(s, self, 0, &p, s->outbuf, EW_OUT_MAX);   /* app 參數對本機 app 無效：只能發自己的 */
        }
    }
    if (strcmp(method, "list") == 0 || strcmp(method, "get") == 0 || strcmp(method, "place") == 0 || strcmp(method, "reset") == 0) {
        if (!ew_caller_is_system(s)) {
            return ew_result_error(s, "denied: 這個方法只給系統 app");
        }
        if (strcmp(method, "list") == 0) {
            return do_list(s);
        }
        if (strcmp(method, "get") == 0) {
            return do_get(s, args, n);
        }
        if (strcmp(method, "place") == 0) {
            return do_place(s, args, n);
        }
        return do_reset(s);
    }
    return ew_result_not_supported(s, "ui.widget", method);
}

/* ---- Hub 上的 app 經節點發來的呼叫（net task；node_platform.ext_call） */

int ew_system_ext_call(void *sv, const char *kind, const char *method, const uint8_t *args, size_t args_len, uint8_t *out, size_t out_cap, size_t *out_len)
{
    ew_system *s = (ew_system *)sv;
    size_t n;

    if (s == NULL) {
        return -1;
    }
    if (strcmp(kind, "sys.install") == 0) {               /* Hub 推送安裝、更新、退回、移除（install.c） */
        return ew_install_call(s, method, args, args_len, out, out_cap, out_len);
    }
    if (strcmp(kind, "ui.widget") != 0) {
        return -1;
    }
    if (strcmp(method, "publish") == 0) {
        pub_args p;
        if (parse_pub(args, args_len, &p) != 0) {
            n = put_err(out, out_cap, "bad_args");
        } else if (p.app[0] == '\0') {
            n = put_err(out, out_cap, "bad_args: Hub 上的 app 發布時要帶 app（自己的名稱）");
        } else if (ew_app_exists(s, p.app)) {
            n = put_err(out, out_cap, "denied: 這個名字是裝置上的 app");      /* 遠端 app 不能蓋掉本機 app 的快照 */
        } else {
            n = publish_core(s, p.app, 1, &p, out, out_cap);
        }
    } else if (strcmp(method, "clear") == 0) {
        char app[EW_APP_ID_MAX];
        if (arg_str(args, args_len, "app", app, sizeof(app)) != 0 || ew_app_exists(s, app)) {
            n = put_err(out, out_cap, "bad_args: app");
        } else {
            n = clear_core(s, app, out, out_cap);
        }
    } else {
        return -1;                            /* list／get／place／reset 只給系統 app，不經網路 */
    }
    if (n == 0) {
        return -1;
    }
    *out_len = n;
    return 0;
}
