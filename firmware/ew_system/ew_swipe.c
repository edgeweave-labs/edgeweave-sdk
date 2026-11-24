#include "ew_swipe.h"

const int ew_swipe_up_px = 150;
const int ew_swipe_dominance = 2;

void ew_swipe_init(ew_swipe *s)
{
    s->active = 0;
    s->fired = 0;
    s->x0 = 0;
    s->y0 = 0;
}

static void start(ew_swipe *s, int x, int y)
{
    s->active = 1;
    s->fired = 0;
    s->x0 = (int16_t)x;
    s->y0 = (int16_t)y;
}

/* 從起點到 (x, y)：往上夠遠、而且垂直壓過水平 */
static int is_up_swipe(const ew_swipe *s, int x, int y)
{
    const int up = (int)s->y0 - y;
    const int side = x >= s->x0 ? x - (int)s->x0 : (int)s->x0 - x;
    return up >= ew_swipe_up_px && up > ew_swipe_dominance * side;
}

int ew_swipe_feed(ew_swipe *s, int kind, int x, int y)
{
    switch (kind) {
    case 2:                                   /* down：新的接觸，重新起算 */
        start(s, x, y);
        return 0;
    case 3:                                   /* move：沒有起點（down 遺失）就以這個點為起點 */
        if (!s->active) {
            start(s, x, y);
            return 0;
        }
        if (!s->fired && is_up_swipe(s, x, y)) {
            s->fired = 1;
            return 1;
        }
        return 0;
    case 4: {                                 /* up：還沒解鎖過才用放開的位置判斷一次；接觸到此結束 */
        const int hit = s->active && !s->fired && is_up_swipe(s, x, y);
        ew_swipe_init(s);
        return hit;
    }
    default:                                  /* tap 或不認識的：清掉 */
        ew_swipe_init(s);
        return 0;
    }
}
