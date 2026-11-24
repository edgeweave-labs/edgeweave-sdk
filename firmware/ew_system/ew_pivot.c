#include "ew_pivot.h"

const int ew_pivot_dominance = 2;

void ew_pivot_init(ew_pivot *p)
{
    p->active = 0;
    p->fired = 0;
    p->x0 = 0;
    p->y0 = 0;
}

static int iabs(int v)
{
    return v < 0 ? -v : v;
}

/* 從起點到 (x, y) 是不是一次滑動；是就回方向 */
static int judge(const ew_pivot *p, int x, int y)
{
    const int dx = x - (int)p->x0;
    const int dy = y - (int)p->y0;
    const int ax = iabs(dx), ay = iabs(dy);

    if (ax >= EW_PIVOT_MIN_PX && ax > ew_pivot_dominance * ay) {
        return dx < 0 ? EW_PIVOT_LEFT : EW_PIVOT_RIGHT;
    }
    if (ay >= EW_PIVOT_MIN_PX && ay > ew_pivot_dominance * ax) {
        return dy < 0 ? EW_PIVOT_UP : EW_PIVOT_DOWN;
    }
    return EW_PIVOT_NONE;
}

static void start(ew_pivot *p, int x, int y)
{
    p->active = 1;
    p->fired = 0;
    p->x0 = (int16_t)x;
    p->y0 = (int16_t)y;
}

int ew_pivot_feed(ew_pivot *p, int kind, int x, int y)
{
    switch (kind) {
    case 2:                                   /* down：新的接觸，重新起算 */
        start(p, x, y);
        return EW_PIVOT_NONE;
    case 3: {                                 /* move：沒有起點（down 遺失）就以這個點為起點 */
        int d;
        if (!p->active) {
            start(p, x, y);
            return EW_PIVOT_NONE;
        }
        if (p->fired) {
            return EW_PIVOT_NONE;
        }
        d = judge(p, x, y);
        if (d != EW_PIVOT_NONE) {
            p->fired = 1;
        }
        return d;
    }
    case 4: {                                 /* up：還沒觸發過才用放開的位置判斷一次；接觸到此結束 */
        const int d = (p->active && !p->fired) ? judge(p, x, y) : EW_PIVOT_NONE;
        ew_pivot_init(p);
        return d;
    }
    default:                                  /* tap 或不認識的：清掉 */
        ew_pivot_init(p);
        return EW_PIVOT_NONE;
    }
}

const char *ew_pivot_name(int dir)
{
    switch (dir) {
    case EW_PIVOT_LEFT: return "left";
    case EW_PIVOT_RIGHT: return "right";
    case EW_PIVOT_UP: return "up";
    case EW_PIVOT_DOWN: return "down";
    default: return "";
    }
}
