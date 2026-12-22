/* Scene composition: what the node gets for one show (see ew_scene.h).
 *
 * Every show of the foreground app passes through here, and so does every redraw the system starts itself (a new minute, the settings button "clear afterimage", the lock screen tick):
 *   1. the builders add their elements (chrome.c: status bar, title row, soft key strip; lockscreen.c: the clock block) through the `ew_items_*` primitives;
 *   2. the refresh hint is decided (an explicit choice of the caller, else lockscreen.c: ambient while locked or just after unlocking, else what the app asked for);
 *   3. the args map is written again with the elements appended to the end of scene.elements (on top of the app's own) and `refresh` replaced. The app's other fields are copied byte for byte.
 * The scene that was written is never kept: s->lastshow holds the app's original, so a redraw composes it again from the current time and status. */
#include <string.h>

#include "ew_sys_priv.h"

/* ---- Collecting the elements */

static ew_item *next_item(ew_items *c)
{
    if (c->n >= EW_ITEMS_MAX) {
        c->ok = 0;
        return NULL;
    }
    return &c->it[c->n++];
}

void ew_items_rect(ew_items *c, int x, int y, int w, int h, const char *color, int filled, int radius)
{
    ew_item *i = next_item(c);
    if (i == NULL) {
        return;
    }
    memset(i, 0, sizeof(*i));
    i->kind = 0;
    i->x = x;
    i->y = y;
    i->w = w;
    i->h = h;
    i->color = color;
    i->filled = (uint8_t)filled;
    i->radius = (uint8_t)radius;
}

/* 文字遮罩。align：0＝x 是左緣、1＝x 是右緣、2＝x 是中心。回傳寬；失敗回 0 */
int ew_items_text(ew_items *c, int px, const char *str, int x, int y, int max_w, int align, int *out_h)
{
    const ew_font *f = c->s->p.font_for_px != NULL ? c->s->p.font_for_px(c->s->p.ctx, px) : NULL;
    int mw = 0, mh = 0, miss = 0;
    ew_item *i;
    size_t len;

    if (f == NULL || str[0] == '\0') {
        return 0;
    }
    if (c->cap - c->used < 64u) {
        c->ok = 0;
        return 0;
    }
    if (ew_text_render(f, str, strlen(str), max_w, c->scratch + c->used, c->cap - c->used - 32u, &mw, &mh, &miss) != EW_FONT_OK || mw <= 0 || mh <= 0) {
        return 0;
    }
    i = next_item(c);
    if (i == NULL) {
        return 0;
    }
    len = (size_t)((mw + 7) / 8) * (size_t)mh;
    memset(i, 0, sizeof(*i));
    i->kind = 1;
    i->x = align == 1 ? x - mw : (align == 2 ? x - mw / 2 : x);
    i->y = y;
    i->w = mw;
    i->h = mh;
    i->color = "black";
    i->bits = c->used;
    i->bits_len = len;
    c->used += len;
    if (out_h != NULL) {
        *out_h = mh;
    }
    return mw;
}

/* 字串畫的圖示 → 遮罩。回傳寬 */
int ew_items_art(ew_items *c, const char *const *art, int rows, int x, int y)
{
    const int w = (int)strlen(art[0]);
    const size_t stride = (size_t)(w + 7) / 8, len = stride * (size_t)rows;
    ew_item *i;
    int r, col;

    if (c->cap - c->used < len) {
        c->ok = 0;
        return 0;
    }
    i = next_item(c);
    if (i == NULL) {
        return 0;
    }
    memset(c->scratch + c->used, 0, len);
    for (r = 0; r < rows; ++r) {
        for (col = 0; col < w; ++col) {
            if (art[r][col] == '#') {
                c->scratch[c->used + (size_t)r * stride + (size_t)(col / 8)] |= (uint8_t)(0x80u >> (col % 8));
            }
        }
    }
    memset(i, 0, sizeof(*i));
    i->kind = 1;
    i->x = x;
    i->y = y;
    i->w = w;
    i->h = rows;
    i->color = "black";
    i->bits = c->used;
    i->bits_len = len;
    c->used += len;
    return w;
}


static void put_item(ncbor_w *w, const ew_item *i, const uint8_t *scratch)
{
    if (i->kind == 0) {
        ncbor_w_map(w, i->radius > 0 ? 8 : 7);
        ncbor_w_text(w, "kind");
        ncbor_w_text(w, "rect");
        ncbor_w_text(w, "x");
        ncbor_w_int(w, i->x);
        ncbor_w_text(w, "y");
        ncbor_w_int(w, i->y);
        ncbor_w_text(w, "w");
        ncbor_w_int(w, i->w);
        ncbor_w_text(w, "h");
        ncbor_w_int(w, i->h);
        ncbor_w_text(w, "color");
        ncbor_w_text(w, i->color);
        ncbor_w_text(w, "filled");
        ncbor_w_bool(w, i->filled);
        if (i->radius > 0) {
            ncbor_w_text(w, "radius");
            ncbor_w_int(w, i->radius);
        }
    } else if (i->kind == 1) {
        ncbor_w_map(w, 7);
        ncbor_w_text(w, "kind");
        ncbor_w_text(w, "mask");
        ncbor_w_text(w, "x");
        ncbor_w_int(w, i->x);
        ncbor_w_text(w, "y");
        ncbor_w_int(w, i->y);
        ncbor_w_text(w, "w");
        ncbor_w_int(w, i->w);
        ncbor_w_text(w, "h");
        ncbor_w_int(w, i->h);
        ncbor_w_text(w, "color");
        ncbor_w_text(w, i->color);
        ncbor_w_text(w, "bits");
        ncbor_w_bytes(w, scratch + i->bits, i->bits_len);
    }
}

/* ---- Writing the scene */

static void put_items(ncbor_w *w, const ew_items *c)
{
    unsigned k;

    for (k = 0; k < c->n; ++k) {
        const ew_item *it = &c->it[k];
        put_item(w, it, c->scratch);
    }
}

static int key_is(const char *k, size_t kl, const char *name)
{
    return kl == strlen(name) && memcmp(k, name, kl) == 0;
}

/* How many elements the scene of a show's args map has; -1 when there is no scene or it is not readable. */
int ew_scene_element_count(const uint8_t *args, size_t n)
{
    const uint8_t *sc, *el;
    size_t scn, eln;
    ncbor_r r;
    uint64_t count;

    if (ew_cbor_map_find(args, n, "scene", &sc, &scn) != 0 || ew_cbor_map_find(sc, scn, "elements", &el, &eln) != 0) {
        return -1;
    }
    ncbor_r_init(&r, el, eln);
    return ncbor_r_array(&r, &count) == 0 ? (int)count : -1;
}

/* The scene map with the items appended to its elements, then the overlay's elements (raw items, `ovn` of them) when an overlay is open. */
static int put_scene(ncbor_r *r, ncbor_w *w, const ew_items *c, const uint8_t *ov, size_t ovlen, unsigned ovn)
{
    uint64_t pairs, i;

    if (ncbor_r_map(r, &pairs) != 0) {
        return -1;
    }
    ncbor_w_map(w, pairs);
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl, st;

        if (ew_r_str(r, &k, &kl) != 0) {
            return -1;
        }
        ncbor_w_textn(w, k, kl);
        if (key_is(k, kl, "elements")) {
            uint64_t count, e;
            if (ncbor_r_array(r, &count) != 0) {
                return -1;
            }
            ncbor_w_array(w, count + c->n + ovn);
            st = r->pos;
            for (e = 0; e < count; ++e) {
                if (ncbor_r_skip(r) != 0) {
                    return -1;
                }
            }
            ncbor_w_raw(w, r->p + st, r->pos - st);
            put_items(w, c);
            if (ovn > 0) {
                ncbor_w_raw(w, ov, ovlen);
            }
        } else {
            st = r->pos;
            if (ncbor_r_skip(r) != 0) {
                return -1;
            }
            ncbor_w_raw(w, r->p + st, r->pos - st);
        }
    }
    return 0;
}

/* The value of the app's own "refresh" (what it asked for), or NULL. */
static int app_refresh_is(const uint8_t *src, size_t n, const char *what)
{
    const uint8_t *v;
    size_t vn;
    ncbor_r r;
    const char *t;
    size_t tl;

    if (ew_cbor_map_find(src, n, "refresh", &v, &vn) != 0) {
        return 0;
    }
    ncbor_r_init(&r, v, vn);
    return ew_r_str(&r, &t, &tl) == 0 && key_is(t, tl, what);
}

/* The one line an overlay left when it closed (sys.overlay.close{notice}): a white band right under the status bar, the text, a line below. It is part of this draw only: the line is taken out of
 * the system's state as it is put into the scene, so the next draw (any app, any redraw) does not have it and the node refreshes the band back to what the app drew. One redraw keeps it: the
 * home page's for new widgets, which nobody asked for and which comes seconds after the line (ew_app_widgets_changed puts banner_on back). */
#define BANNER_PX 28
#define BANNER_H 44
#define BANNER_SLIM_PX 16                            /* the system's own hint (banner_slim): a line of 16 px text in a band of 30 px */
#define BANNER_SLIM_H 30
static void build_banner(ew_items *c)
{
    ew_system *s = c->s;
    const int w = ew_screen_w(s), y = ew_chrome_bar_h(s);
    const int slim = s->banner_slim != 0;
    const int h = slim ? BANNER_SLIM_H : BANNER_H;

    if (c->n + 3u > EW_ITEMS_MAX) {
        return;
    }
    ew_items_rect(c, 0, y, w, h, "white", 1, 0);
    (void)ew_items_text(c, slim ? BANNER_SLIM_PX : BANNER_PX, s->banner, 20, y + (slim ? 5 : 6), w - 40, 0, NULL);
    ew_items_rect(c, 20, y + h - 2, w - 40, 2, "black", 1, 0);
    memcpy(s->banner_on, s->banner, sizeof(s->banner_on));
    s->banner[0] = '\0';
}

/* The elements the foreground may use (the app's own and the system's chrome): the app-visible spec.max_elements of the screen. The node takes more than that when the board declares
 * `system_elements` (the room of an overlay); a foreground scene is held to this number here, so the room stays free for the overlay. */
unsigned ew_scene_fg_max(const ew_system *s)
{
    unsigned i;

    for (i = 0; i < s->nlcaps; ++i) {
        const ew_cap *c = &s->lcaps[i];
        const uint8_t *v;
        size_t vn;
        ncbor_r r;
        uint64_t m;

        if (strcmp(c->kind, "display.scene") != 0 || ew_cbor_map_find(c->spec, c->spec_len, "max_elements", &v, &vn) != 0) {
            continue;
        }
        ncbor_r_init(&r, v, vn);
        if (ncbor_r_uint(&r, &m) == 0 && m > 0u && m <= s->node->cfg.board->scene.max_elements) {
            return (unsigned)m;
        }
    }
    return s->node->cfg.board->scene.max_elements;
}

size_t ew_scene_compose(ew_system *s, const uint8_t *src, size_t n, const char *refresh, uint8_t *dst, size_t cap)
{
    ew_items c;
    ncbor_r r;
    ncbor_w w;
    uint64_t pairs, i;
    int had_refresh = 0;
    const uint8_t *ov = NULL;
    size_t ovlen = 0;
    unsigned ovn = 0;

    memset(&c, 0, sizeof(c));
    c.s = s;
    c.scratch = s->outbuf;                           /* the show reply buffer: nobody uses it before the reply */
    c.cap = EW_OUT_MAX;
    c.ok = 1;
    ew_chrome_forget_hits(s);
    if (s->fg_kind == EW_FG_APP) {
        ew_chrome_build(&c);
        ew_lock_build(&c);
        if (!s->banner_hold) {
            s->banner_on[0] = '\0';
            if (s->banner[0] != '\0') {
                build_banner(&c);
            }
        }
    }
    if (!c.ok) {                                     /* something did not fit: add nothing at all */
        ew_chrome_forget_hits(s);
        c.n = 0;
        c.chrome_built = 0;
    }
    ew_overlay_scene_elements(s, &ov, &ovlen, &ovn);   /* an open overlay: its elements go on top of everything else (overlay.c) */
    if (ovn > 0) {
        const int app_n = ew_scene_element_count(src, n);

        if (app_n < 0 || (unsigned)app_n + c.n + ovn > s->node->cfg.board->scene.max_elements) {
            ovn = 0;                                 /* the screen cannot take them all: none is added (a scene is never trimmed); the one who asked finds out through `dropped` */
#if EW_CAP_SYS_OVERLAY
            s->ovl.dropped = 1;
#endif
        }
    }
    if (refresh == NULL && ew_lock_wants_ambient(s) && !app_refresh_is(src, n, "full") && !app_refresh_is(src, n, "partial")) {
        refresh = "ambient";                         /* a stronger request of the app stays */
    }
    if (c.n == 0 && ovn == 0 && refresh == NULL) {
        return 0;
    }
    ncbor_r_init(&r, src, n);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return 0;
    }
    for (i = 0; i < pairs; ++i) {                    /* only to know whether the map has a "refresh" already */
        const char *k;
        size_t kl;
        if (ew_r_str(&r, &k, &kl) != 0 || ncbor_r_skip(&r) != 0) {
            return 0;
        }
        had_refresh = had_refresh || key_is(k, kl, "refresh");
    }
    ncbor_r_init(&r, src, n);
    (void)ncbor_r_map(&r, &pairs);
    ncbor_w_init(&w, dst, cap);
    ncbor_w_map(&w, pairs - (refresh != NULL && had_refresh ? 1u : 0u) + (refresh != NULL ? 1u : 0u));
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl, st;

        if (ew_r_str(&r, &k, &kl) != 0) {
            return 0;
        }
        if (key_is(k, kl, "refresh") && refresh != NULL) {
            if (ncbor_r_skip(&r) != 0) {
                return 0;
            }
            continue;
        }
        ncbor_w_textn(&w, k, kl);
        if (key_is(k, kl, "scene") && (c.n > 0 || ovn > 0)) {
            if (put_scene(&r, &w, &c, ov, ovlen, ovn) != 0) {
                return 0;
            }
            continue;
        }
        st = r.pos;
        if (ncbor_r_skip(&r) != 0) {
            return 0;
        }
        ncbor_w_raw(&w, src + st, r.pos - st);
    }
    if (refresh != NULL) {
        ncbor_w_text(&w, "refresh");
        ncbor_w_text(&w, refresh);
    }
    if (w.overflow) {
        return 0;
    }
    if (c.chrome_built) {
        s->chrome_sig = c.chrome_sig;                /* what is on the screen now: ew_chrome_refresh compares with it */
    }
    return w.len;
}
