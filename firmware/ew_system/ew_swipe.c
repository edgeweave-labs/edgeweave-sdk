#include "ew_swipe.h"

const int ew_swipe_dominance = 2;

void ew_swipe_init(ew_swipe *s)
{
    s->active = 0;
    s->valid = 0;
    s->fired = 0;
    s->x0 = 0;
    s->y0 = 0;
}

static void start(const ew_slider *g, ew_swipe *s, int x, int y)
{
    const int top = g->y - g->margin;
    const int bottom = g->y + g->h + g->margin;
    const int left = g->x;
    const int right = g->x + g->w * g->start_pct / 100;

    s->active = 1;
    s->fired = 0;
    s->x0 = (int16_t)x;
    s->y0 = (int16_t)y;
    s->valid = (uint8_t)(y >= top && y < bottom && x >= left && x <= right);
}

/* 從起點到 (x, y)：到軌道寬度的 reach_pct、從起點往右至少 min_travel_px、而且水平壓過垂直 */
static int is_slide(const ew_slider *g, const ew_swipe *s, int x, int y)
{
    const int dx = x - (int)s->x0;
    const int dy = y >= s->y0 ? y - (int)s->y0 : (int)s->y0 - y;
    return s->valid && x >= g->x + g->w * g->reach_pct / 100 && dx >= g->min_travel_px && dx > ew_swipe_dominance * dy;
}

int ew_swipe_feed(const ew_slider *g, ew_swipe *s, int kind, int x, int y)
{
    switch (kind) {
    case 2:                                   /* down：新的接觸，重新起算 */
        start(g, s, x, y);
        return 0;
    case 3:                                   /* move：沒有起點（down 遺失）就以這個點為起點 */
        if (!s->active) {
            start(g, s, x, y);
            return 0;
        }
        if (!s->fired && is_slide(g, s, x, y)) {
            s->fired = 1;
            return 1;
        }
        return 0;
    case 4: {                                 /* up：還沒解鎖過才用放開的位置判斷一次；接觸到此結束 */
        const int hit = s->active && !s->fired && is_slide(g, s, x, y);
        ew_swipe_init(s);
        return hit;
    }
    default:                                  /* tap 或不認識的：清掉 */
        ew_swipe_init(s);
        return 0;
    }
}
