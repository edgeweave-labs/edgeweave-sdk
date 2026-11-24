#include "node_refresh.h"

#include <string.h>

int node_rect_is_empty(const node_rect *r)
{
    return r->w <= 0 || r->h <= 0;
}

long node_rect_area(const node_rect *r)
{
    return node_rect_is_empty(r) ? 0L : (long)r->w * (long)r->h;
}

node_rect node_rect_union(const node_rect *a, const node_rect *b)
{
    node_rect u;
    int x1, y1;

    if (node_rect_is_empty(a)) {
        return *b;
    }
    if (node_rect_is_empty(b)) {
        return *a;
    }
    u.x = a->x < b->x ? a->x : b->x;
    u.y = a->y < b->y ? a->y : b->y;
    x1 = a->x + a->w > b->x + b->w ? a->x + a->w : b->x + b->w;
    y1 = a->y + a->h > b->y + b->h ? a->y + a->h : b->y + b->h;
    u.w = x1 - u.x;
    u.h = y1 - u.y;
    return u;
}

const char *node_refresh_why_name(int why)
{
    static const char *const N[] = {"forced_full", "no_baseline", "unchanged", "no_partial", "forced_partial", "over_half", "partial", "clean", "piggyback", "debt"};

    return why >= 0 && why < (int)(sizeof(N) / sizeof(N[0])) ? N[why] : "unknown";
}

static node_refresh_plan make_plan(const node_refresh_in *in, int mode, const node_rect *rect, int why, int cleaning)
{
    node_refresh_plan p;
    long screen = (long)in->width * (long)in->height;

    p.mode = mode;
    p.rect = *rect;
    p.why = why;
    p.fast = mode == NODE_PRESENT_FULL && cleaning && in->clean_fast ? 1 : 0;      /* fast 只給「清殘影」的原因，而且板子要宣告 clean_fast */
    p.area_pct = screen > 0 ? (unsigned)(100L * node_rect_area(&in->changed) / screen) : 0u;
    p.ghost_max = in->ghost_max;
    return p;
}

node_refresh_plan node_refresh_decide(const node_refresh_in *in)
{
    node_rect whole, none;
    long screen = (long)in->width * (long)in->height;
    long area = node_rect_area(&in->changed);
    unsigned area_pct = in->partial_area_pct == 0u ? 50u : in->partial_area_pct;
    unsigned big_pct = in->big_pct == 0u ? NODE_GHOST_BIG_PCT : in->big_pct;
    unsigned low = in->ghost_low == 0u ? 1u : in->ghost_low;       /* 0 當 1：沒有債（0）永遠不算到門檻 */

    whole.x = 0; whole.y = 0; whole.w = in->width; whole.h = in->height;
    none.x = 0; none.y = 0; none.w = 0; none.h = 0;
    if (in->req == NODE_REFRESH_FULL) {
        return make_plan(in, NODE_PRESENT_FULL, &whole, NODE_WHY_FORCED_FULL, 0);
    }
    if (!in->have_baseline) {
        return make_plan(in, NODE_PRESENT_FULL, &whole, NODE_WHY_NO_BASELINE, 0);
    }
    if (area == 0L) {
        if (in->partial_clean && in->ghost_hard != 0u && in->ghost_max >= low) {      /* 沒人在看的板子：債到了低門檻，沒變也整頁洗一次 */
            return make_plan(in, NODE_PRESENT_FULL, &whole, NODE_WHY_CLEAN, 1);
        }
        return make_plan(in, NODE_PRESENT_SKIP, &none, NODE_WHY_UNCHANGED, 0);
    }
    if (in->ghost_hard == 0u) {
        return make_plan(in, NODE_PRESENT_FULL, &whole, NODE_WHY_NO_PARTIAL, 0);
    }
    if (in->req == NODE_REFRESH_PARTIAL) {
        return make_plan(in, NODE_PRESENT_PARTIAL, &in->changed, NODE_WHY_FORCED_PARTIAL, 0);
    }
    if (100L * area > (long)area_pct * screen) {
        return make_plan(in, NODE_PRESENT_FULL, &whole, NODE_WHY_OVER_HALF, 0);
    }
    if (in->req == NODE_REFRESH_AMBIENT) {                                  /* nobody is operating the screen: nothing rides along, only a tile whose debt is at the hard limit forces a full refresh */
        if (in->ghost_touched >= in->ghost_hard) {
            return make_plan(in, NODE_PRESENT_FULL, &whole, NODE_WHY_DEBT, 1);
        }
        return make_plan(in, NODE_PRESENT_PARTIAL, &in->changed, NODE_WHY_PARTIAL, 0);
    }
    if (100L * area >= (long)big_pct * screen && in->ghost_max >= low) {   /* 大更新：清殘影搭這一次內容更換 */
        return make_plan(in, NODE_PRESENT_FULL, &whole, NODE_WHY_PIGGYBACK, 1);
    }
    if (in->ghost_touched >= in->ghost_hard) {                              /* 小更新，但碰到的格子債太高 */
        return make_plan(in, NODE_PRESENT_FULL, &whole, NODE_WHY_DEBT, 1);
    }
    return make_plan(in, NODE_PRESENT_PARTIAL, &in->changed, NODE_WHY_PARTIAL, 0);
}

/* 逐像素比：同一個迴圈，舊畫面怎麼取由 get 決定（兩個公開函式只差在這裡） */
typedef unsigned (*px_get)(const void *old, size_t i, unsigned bpp);

static unsigned get_plain(const void *old, size_t i, unsigned bpp)
{
    (void)bpp;
    return ((const uint8_t *)old)[i];
}

static unsigned get_packed(const void *old, size_t i, unsigned bpp)
{
    size_t bit = i * bpp;

    return (unsigned)((((const uint8_t *)old)[bit >> 3] >> (bit & 7u)) & ((1u << bpp) - 1u));
}

static size_t diff(const void *old, unsigned bpp, px_get get, const uint8_t *new_px, int width, int height, node_rect *bbox)
{
    int x, y, x0 = width, y0 = height, x1 = -1, y1 = -1;
    size_t n = 0, i = 0;
    unsigned mask = bpp >= 8u ? 0xFFu : ((1u << bpp) - 1u);

    for (y = 0; y < height; ++y) {
        for (x = 0; x < width; ++x, ++i) {
            if (get(old, i, bpp) != (unsigned)(new_px[i] & mask)) {
                ++n;
                if (x < x0) { x0 = x; }
                if (x > x1) { x1 = x; }
                if (y < y0) { y0 = y; }
                y1 = y;
            }
        }
    }
    if (n == 0u) {
        bbox->x = 0; bbox->y = 0; bbox->w = 0; bbox->h = 0;
    } else {
        bbox->x = x0; bbox->y = y0; bbox->w = x1 - x0 + 1; bbox->h = y1 - y0 + 1;
    }
    return n;
}

size_t node_fb_diff(const uint8_t *old_px, const uint8_t *new_px, int width, int height, node_rect *bbox)
{
    return diff(old_px, 8u, get_plain, new_px, width, height, bbox);
}

size_t node_fb_diff_packed(const uint8_t *old_packed, unsigned bpp, const uint8_t *new_px, int width, int height, node_rect *bbox)
{
    return diff(old_packed, bpp, get_packed, new_px, width, height, bbox);
}

/* ---- 殘影債的帳本 */

int node_ghost_init(node_ghost *g, int width, int height)
{
    int cols, rows;

    if (width <= 0 || height <= 0) {
        return -1;
    }
    cols = (width + NODE_GHOST_TILE - 1) / NODE_GHOST_TILE;
    rows = (height + NODE_GHOST_TILE - 1) / NODE_GHOST_TILE;
    if ((long)cols * (long)rows > (long)NODE_GHOST_MAX_TILES) {
        return -1;
    }
    memset(g, 0, sizeof(*g));
    g->width = width; g->height = height; g->cols = cols; g->rows = rows;
    return 0;
}

size_t node_ghost_bytes(const node_ghost *g)
{
    return (size_t)g->cols * (size_t)g->rows * 2u;
}

void node_ghost_pack(const node_ghost *g, uint8_t *out)
{
    size_t i, n = (size_t)g->cols * (size_t)g->rows;

    for (i = 0; i < n; ++i) {
        out[i * 2u] = (uint8_t)(g->debt[i] & 0xFFu);
        out[i * 2u + 1u] = (uint8_t)(g->debt[i] >> 8);
    }
}

int node_ghost_unpack(node_ghost *g, const uint8_t *in, size_t len)
{
    size_t i, n = (size_t)g->cols * (size_t)g->rows;

    if (len != n * 2u) {
        return -1;
    }
    for (i = 0; i < n; ++i) {
        g->debt[i] = (uint16_t)(in[i * 2u] | ((unsigned)in[i * 2u + 1u] << 8));
    }
    return 0;
}

void node_ghost_fill(node_ghost *g, unsigned debt)
{
    size_t i, n = (size_t)g->cols * (size_t)g->rows;

    for (i = 0; i < n; ++i) {
        g->debt[i] = (uint16_t)(debt > 65535u ? 65535u : debt);
    }
}

/* 外框（螢幕座標）碰到的格子範圍 [c0, c1] x [r0, r1]；外框是空的、或完全在螢幕外回 0 */
static int tile_span(const node_ghost *g, const node_rect *r, int *c0, int *c1, int *r0, int *r1)
{
    int x0, y0, x1, y1;

    if (node_rect_is_empty(r)) {
        return 0;
    }
    x0 = r->x < 0 ? 0 : r->x;
    y0 = r->y < 0 ? 0 : r->y;
    x1 = r->x + r->w > g->width ? g->width : r->x + r->w;       /* 不含 */
    y1 = r->y + r->h > g->height ? g->height : r->y + r->h;
    if (x0 >= x1 || y0 >= y1) {
        return 0;
    }
    *c0 = x0 / NODE_GHOST_TILE; *c1 = (x1 - 1) / NODE_GHOST_TILE;
    *r0 = y0 / NODE_GHOST_TILE; *r1 = (y1 - 1) / NODE_GHOST_TILE;
    return 1;
}

void node_ghost_clear_rect(node_ghost *g, const node_rect *r)
{
    int c, rr, c0, c1, r0, r1;

    if (!tile_span(g, r, &c0, &c1, &r0, &r1)) {
        return;
    }
    for (rr = r0; rr <= r1; ++rr) {
        for (c = c0; c <= c1; ++c) {
            g->debt[rr * g->cols + c] = 0u;
        }
    }
}

static void add_tile(node_ghost *g, int x, int y, unsigned n)
{
    uint16_t *d = &g->debt[(y / NODE_GHOST_TILE) * g->cols + (x / NODE_GHOST_TILE)];
    unsigned v = *d + n;

    *d = (uint16_t)(v > 65535u ? 65535u : v);
}

/* box 之內逐像素比，不同的算在它的格子上（和 diff 同一個取舊畫面的方式） */
static void ghost_add_diff(node_ghost *g, const void *old, unsigned bpp, px_get get, const uint8_t *new_px, const node_rect *box)
{
    int x, y, c0, c1, r0, r1, x0, y0, x1, y1;
    unsigned mask = bpp >= 8u ? 0xFFu : ((1u << bpp) - 1u);

    if (!tile_span(g, box, &c0, &c1, &r0, &r1)) {
        return;
    }
    x0 = box->x < 0 ? 0 : box->x;
    y0 = box->y < 0 ? 0 : box->y;
    x1 = box->x + box->w > g->width ? g->width : box->x + box->w;
    y1 = box->y + box->h > g->height ? g->height : box->y + box->h;
    for (y = y0; y < y1; ++y) {
        for (x = x0; x < x1; ++x) {
            size_t i = (size_t)y * (size_t)g->width + (size_t)x;

            if (get(old, i, bpp) != (unsigned)(new_px[i] & mask)) {
                add_tile(g, x, y, 1u);
            }
        }
    }
}

void node_ghost_add_diff(node_ghost *g, const uint8_t *old_px, const uint8_t *new_px, const node_rect *box)
{
    ghost_add_diff(g, old_px, 8u, get_plain, new_px, box);
}

void node_ghost_add_diff_packed(node_ghost *g, const uint8_t *old_packed, unsigned bpp, const uint8_t *new_px, const node_rect *box)
{
    ghost_add_diff(g, old_packed, bpp, get_packed, new_px, box);
}

void node_ghost_add_rect(node_ghost *g, const node_rect *r)
{
    int x, y, c0, c1, r0, r1, x0, y0, x1, y1;

    if (!tile_span(g, r, &c0, &c1, &r0, &r1)) {
        return;
    }
    x0 = r->x < 0 ? 0 : r->x;
    y0 = r->y < 0 ? 0 : r->y;
    x1 = r->x + r->w > g->width ? g->width : r->x + r->w;
    y1 = r->y + r->h > g->height ? g->height : r->y + r->h;
    for (y = y0; y < y1; ++y) {
        for (x = x0; x < x1; ++x) {
            add_tile(g, x, y, 1u);
        }
    }
}

void node_ghost_summary(const node_ghost *g, const node_rect *touched, unsigned *max_all, unsigned *max_touched)
{
    size_t i, n = (size_t)g->cols * (size_t)g->rows;
    unsigned m = 0u, t = 0u;
    int c, r, c0, c1, r0, r1;

    for (i = 0; i < n; ++i) {
        if (g->debt[i] > m) {
            m = g->debt[i];
        }
    }
    if (tile_span(g, touched, &c0, &c1, &r0, &r1)) {
        for (r = r0; r <= r1; ++r) {
            for (c = c0; c <= c1; ++c) {
                if (g->debt[r * g->cols + c] > t) {
                    t = g->debt[r * g->cols + c];
                }
            }
        }
    }
    *max_all = m;
    *max_touched = t;
}

unsigned node_ghost_limit(unsigned base, unsigned pct)
{
    unsigned long v;

    if (base == 0u) {
        return 0u;
    }
    v = ((unsigned long)base * pct + 50ul) / 100ul;
    return v == 0ul ? 1u : (unsigned)v;
}
