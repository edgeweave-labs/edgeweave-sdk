#include "node_refresh.h"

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
    static const char *const N[] = {"forced_full", "no_baseline", "unchanged", "no_partial", "forced_partial", "over_half", "cap", "partial", "clean", "budget", "aged", "idle_clean"};

    return why >= 0 && why < (int)(sizeof(N) / sizeof(N[0])) ? N[why] : "unknown";
}

/* 整頁（歸零）的結果；fast 只給「清殘影」的原因，而且板子要宣告 clean_fast */
static node_refresh_plan full_plan(const node_refresh_in *in, const node_rect *whole, int why, int cleaning)
{
    node_refresh_plan p;

    p.mode = NODE_PRESENT_FULL;
    p.rect = *whole;
    p.partial_n = 0u;
    p.why = why;
    p.fast = cleaning && in->clean_fast ? 1 : 0;
    p.deferred = 0;
    return p;
}

/* 互動中：使用者剛碰過畫面，自動決策的「清殘影」要先延後 */
static int defer_cleaning(const node_refresh_in *in)
{
    return in->req == NODE_REFRESH_AUTO && in->quiet_after_ms != 0u && in->since_input_ms < in->quiet_after_ms;
}

long node_refresh_idle_wait_ms(int owed, unsigned quiet_after_ms, unsigned since_input_ms)
{
    if (!owed || quiet_after_ms == 0u) {
        return -1L;
    }
    return since_input_ms >= quiet_after_ms ? 0L : (long)(quiet_after_ms - since_input_ms);
}

node_refresh_plan node_refresh_decide(const node_refresh_in *in)
{
    node_refresh_plan p;
    node_rect whole;
    long screen = (long)in->width * (long)in->height;
    unsigned area_pct = in->partial_area_pct == 0u ? 50u : in->partial_area_pct;

    whole.x = 0; whole.y = 0; whole.w = in->width; whole.h = in->height;
    if (in->req == NODE_REFRESH_FULL) {
        return full_plan(in, &whole, NODE_WHY_FORCED_FULL, 0);
    }
    if (!in->have_baseline) {
        return full_plan(in, &whole, NODE_WHY_NO_BASELINE, 0);
    }
    if (node_rect_is_empty(&in->changed)) {
        p.deferred = 0;
        if (in->partial_clean && in->partial_n > 0u) {     /* 上一次是局部：沒變也整頁洗一次，偏色只停留一輪 */
            if (!defer_cleaning(in)) {
                return full_plan(in, &whole, NODE_WHY_CLEAN, 1);
            }
            p.deferred = 1;                                /* 互動中：先跳過，欠一次洗 */
        }
        p.mode = NODE_PRESENT_SKIP;
        p.rect.x = 0; p.rect.y = 0; p.rect.w = 0; p.rect.h = 0;
        p.partial_n = in->partial_n;
        p.why = NODE_WHY_UNCHANGED;
        p.fast = 0;
        return p;
    }
    if (in->partial_max == 0u) {
        return full_plan(in, &whole, NODE_WHY_NO_PARTIAL, 0);
    }
    p.mode = NODE_PRESENT_PARTIAL;
    p.rect = in->changed;
    p.partial_n = in->partial_n + 1u;
    p.fast = 0;
    p.deferred = 0;
    if (in->req == NODE_REFRESH_PARTIAL) {
        p.why = NODE_WHY_FORCED_PARTIAL;
        return p;
    }
    if (100L * node_rect_area(&in->changed) > (long)area_pct * screen) {
        return full_plan(in, &whole, NODE_WHY_OVER_HALF, 0);
    }
    p.why = NODE_WHY_PARTIAL;
    if ((in->full_after_s != 0u && in->since_full_s >= in->full_after_s) || in->partial_n >= in->partial_max ||
        (in->partial_budget_pct != 0u && 100L * in->area_acc >= (long)in->partial_budget_pct * screen)) {
        if (defer_cleaning(in)) {                          /* 該洗了，但使用者剛碰過畫面：這一次先局部，欠一次洗 */
            p.deferred = 1;
            return p;
        }
    }
    if (in->full_after_s != 0u && in->since_full_s >= in->full_after_s) {
        return full_plan(in, &whole, NODE_WHY_AGED, 0);
    }
    if (in->partial_n >= in->partial_max) {
        return full_plan(in, &whole, NODE_WHY_CAP, 1);
    }
    if (in->partial_budget_pct != 0u && 100L * in->area_acc >= (long)in->partial_budget_pct * screen) {
        return full_plan(in, &whole, NODE_WHY_BUDGET, 1);
    }
    return p;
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
