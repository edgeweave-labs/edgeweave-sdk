#ifndef EW_TOUCH_CAL_H
#define EW_TOUCH_CAL_H
/*
 * 觸控軸的轉換（input.touch 的 calibration_*）：晶片回報的原始座標 → 螢幕座標。純函式，沒有任何平台依賴；
 * Python 版在平台的 tests/fake_device/touchcal.py（同一條規則，tests/test_touch_calibration.py 對每一個點逐一比對）。
 *
 * 旗標 {swap, flip_x, flip_y}：
 *   1. swap＝0：螢幕 x 取 raw_x、y 取 raw_y；swap＝1：x 取 raw_y、y 取 raw_x。
 *   2. 各自夾進螢幕範圍（x 0..width-1、y 0..height-1）。
 *   3. flip_x／flip_y＝1：該軸鏡射（x → width-1-x、y → height-1-y）。
 * 預設（沒人校準過）是 3.49 的 v0.1.9 映射：swap＝0、flip_x＝1、flip_y＝0（sx＝639－原始 x、sy＝原始 y），
 * 和 lcd349 的 board_rotate.hpp scene_from_touch_raw<0> 完全一致（測試逐點核對）。
 */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int swap, flip_x, flip_y;
} ew_tcal;

/* 板子的預設（沒存過校準時用的） */
static inline ew_tcal ew_tcal_default(void)
{
    ew_tcal c;
    c.swap = 0; c.flip_x = 1; c.flip_y = 0;
    return c;
}

static inline int ew_tcal_clamp(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* 原始座標 → 螢幕座標。width、height 是螢幕的寬高（3.49 是 640、172） */
static inline void ew_tcal_apply(const ew_tcal *c, int raw_x, int raw_y, int width, int height, int *x, int *y)
{
    int a = c->swap ? raw_y : raw_x;
    int b = c->swap ? raw_x : raw_y;

    a = ew_tcal_clamp(a, 0, width - 1);
    b = ew_tcal_clamp(b, 0, height - 1);
    *x = c->flip_x ? width - 1 - a : a;
    *y = c->flip_y ? height - 1 - b : b;
}

/* apply 的反方向：這塊硬體（轉換是 c）上，手指真的在螢幕 (x, y) 時晶片會回報的原始座標。只給主機版節點模擬觸控用 */
static inline void ew_tcal_invert(const ew_tcal *c, int x, int y, int width, int height, int *raw_x, int *raw_y)
{
    int a, b;

    x = ew_tcal_clamp(x, 0, width - 1);
    y = ew_tcal_clamp(y, 0, height - 1);
    a = c->flip_x ? width - 1 - x : x;
    b = c->flip_y ? height - 1 - y : y;
    *raw_x = c->swap ? b : a;
    *raw_y = c->swap ? a : b;
}

/* 存進 NVS 的格式：2 bytes，{版本 1, 旗標 bit0 swap、bit1 flip_x、bit2 flip_y}。其他位元必須是 0（壞掉的值不採用） */
#define EW_TCAL_STORE_LEN 2u
#define EW_TCAL_STORE_VERSION 1u

static inline void ew_tcal_pack(const ew_tcal *c, uint8_t out[EW_TCAL_STORE_LEN])
{
    out[0] = (uint8_t)EW_TCAL_STORE_VERSION;
    out[1] = (uint8_t)((c->swap ? 1u : 0u) | (c->flip_x ? 2u : 0u) | (c->flip_y ? 4u : 0u));
}

/* 解開存起來的值；格式不對（版本、保留位元）回 -1 */
static inline int ew_tcal_unpack(const uint8_t in[EW_TCAL_STORE_LEN], ew_tcal *c)
{
    if (in[0] != EW_TCAL_STORE_VERSION || (in[1] & ~7u) != 0u) {
        return -1;
    }
    c->swap = (in[1] & 1u) != 0u;
    c->flip_x = (in[1] & 2u) != 0u;
    c->flip_y = (in[1] & 4u) != 0u;
    return 0;
}

#ifdef __cplusplus
}
#endif
#endif
