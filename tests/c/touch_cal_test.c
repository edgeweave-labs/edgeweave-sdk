/* ew_tcal_* in firmware/node_core/touch_cal.h, point by point: all 8 flag combinations
 * (swap x flip_x x flip_y) at the centre, both diagonals and out-of-range raw points
 * (clamp first, then mirror -- touch_cal.h:38-47), invert/apply round-trips, the v0.1.9
 * default, and pack/unpack. Driven by tests/test_touch_calibration.py. */
#include <stdint.h>
#include <stdio.h>

#include "touch_cal.h"

#define W 10
#define H 20

static int failures;

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL %s\n", what);
        failures++;
    }
}

static void check_apply(int swap, int fx, int fy, int raw_x, int raw_y, int want_x, int want_y)
{
    ew_tcal c;
    int x = -1, y = -1;
    c.swap = swap; c.flip_x = fx; c.flip_y = fy;
    ew_tcal_apply(&c, raw_x, raw_y, W, H, &x, &y);
    if (x != want_x || y != want_y) {
        printf("FAIL apply swap=%d fx=%d fy=%d raw=(%d,%d): got (%d,%d) want (%d,%d)\n",
               swap, fx, fy, raw_x, raw_y, x, y, want_x, want_y);
        failures++;
    }
}

static void test_apply_table(void)
{
    /* raw points: centre (5,10), diagonal corners (0,0) and (9,19), out of range (-5,100) and (100,-5) */
    static const struct { int swap, fx, fy; int want[5][2]; } table[8] = {
        {0, 0, 0, {{5, 10}, {0, 0}, {9, 19}, {0, 19}, {9, 0}}},
        {0, 0, 1, {{5, 9}, {0, 19}, {9, 0}, {0, 0}, {9, 19}}},
        {0, 1, 0, {{4, 10}, {9, 0}, {0, 19}, {9, 19}, {0, 0}}},
        {0, 1, 1, {{4, 9}, {9, 19}, {0, 0}, {9, 0}, {0, 19}}},
        {1, 0, 0, {{9, 5}, {0, 0}, {9, 9}, {9, 0}, {0, 19}}},
        {1, 0, 1, {{9, 14}, {0, 19}, {9, 10}, {9, 19}, {0, 0}}},
        {1, 1, 0, {{0, 5}, {9, 0}, {0, 9}, {0, 0}, {9, 19}}},
        {1, 1, 1, {{0, 14}, {9, 19}, {0, 10}, {0, 19}, {9, 0}}},
    };
    static const int raw[5][2] = {{5, 10}, {0, 0}, {9, 19}, {-5, 100}, {100, -5}};
    size_t t, p;
    for (t = 0; t < 8; ++t) {
        for (p = 0; p < 5; ++p) {
            check_apply(table[t].swap, table[t].fx, table[t].fy, raw[p][0], raw[p][1],
                        table[t].want[p][0], table[t].want[p][1]);
        }
    }
}

static void test_clamp(void)
{
    check(ew_tcal_clamp(-3, 0, 9) == 0, "clamp below lo");
    check(ew_tcal_clamp(0, 0, 9) == 0, "clamp at lo");
    check(ew_tcal_clamp(5, 0, 9) == 5, "clamp inside");
    check(ew_tcal_clamp(9, 0, 9) == 9, "clamp at hi");
    check(ew_tcal_clamp(42, 0, 9) == 9, "clamp above hi");
}

static void test_invert_roundtrip(void)
{
    /* screen points in range: invert then apply must come back to the same point, all 8 combos */
    static const int screen[4][2] = {{0, 0}, {9, 19}, {5, 10}, {3, 17}};
    int swap, fx, fy;
    size_t p;
    for (swap = 0; swap <= 1; ++swap) {
        for (fx = 0; fx <= 1; ++fx) {
            for (fy = 0; fy <= 1; ++fy) {
                ew_tcal c;
                c.swap = swap; c.flip_x = fx; c.flip_y = fy;
                for (p = 0; p < 4; ++p) {
                    int rx = -1, ry = -1, x = -1, y = -1;
                    ew_tcal_invert(&c, screen[p][0], screen[p][1], W, H, &rx, &ry);
                    ew_tcal_apply(&c, rx, ry, W, H, &x, &y);
                    if (x != screen[p][0] || y != screen[p][1]) {
                        printf("FAIL invert->apply swap=%d fx=%d fy=%d screen=(%d,%d) raw=(%d,%d) back=(%d,%d)\n",
                               swap, fx, fy, screen[p][0], screen[p][1], rx, ry, x, y);
                        failures++;
                    }
                }
            }
        }
    }
    /* apply -> invert: raw points that need no clamping in apply come back unchanged */
    {
        static const int raw[4][2] = {{2, 3}, {0, 0}, {9, 5}, {5, 9}};
        for (swap = 0; swap <= 1; ++swap) {
            for (fx = 0; fx <= 1; ++fx) {
                for (fy = 0; fy <= 1; ++fy) {
                    ew_tcal c;
                    c.swap = swap; c.flip_x = fx; c.flip_y = fy;
                    for (p = 0; p < 4; ++p) {
                        int x = -1, y = -1, rx = -1, ry = -1;
                        ew_tcal_apply(&c, raw[p][0], raw[p][1], W, H, &x, &y);
                        ew_tcal_invert(&c, x, y, W, H, &rx, &ry);
                        if (rx != raw[p][0] || ry != raw[p][1]) {
                            printf("FAIL apply->invert swap=%d fx=%d fy=%d raw=(%d,%d) back=(%d,%d)\n",
                                   swap, fx, fy, raw[p][0], raw[p][1], rx, ry);
                            failures++;
                        }
                    }
                }
            }
        }
    }
    /* invert clamps its screen input first: a far-away point lands on the clamped corner's raw */
    {
        ew_tcal c;
        int rx = -1, ry = -1;
        c.swap = 0; c.flip_x = 0; c.flip_y = 0;
        ew_tcal_invert(&c, 1000, -1000, W, H, &rx, &ry);
        check(rx == 9 && ry == 0, "invert clamps screen input");
    }
}

static void test_default(void)
{
    ew_tcal d = ew_tcal_default();
    /* the v0.1.9 mapping of touch_cal.h: swap=0, flip_x=1, flip_y=0 */
    check(d.swap == 0 && d.flip_x == 1 && d.flip_y == 0, "default is swap=0 flip_x=1 flip_y=0");
    /* and it behaves as that mapping: sx = 9 - raw_x, sy = raw_y on this screen */
    check_apply(0, 1, 0, 0, 0, 9, 0);
    check_apply(0, 1, 0, 9, 19, 0, 19);
}

static void test_pack_unpack(void)
{
    int swap, fx, fy;
    for (swap = 0; swap <= 1; ++swap) {
        for (fx = 0; fx <= 1; ++fx) {
            for (fy = 0; fy <= 1; ++fy) {
                ew_tcal c, back;
                uint8_t packed[EW_TCAL_STORE_LEN];
                c.swap = swap; c.flip_x = fx; c.flip_y = fy;
                ew_tcal_pack(&c, packed);
                check(packed[0] == EW_TCAL_STORE_VERSION, "pack writes version 1");
                check(packed[1] == (uint8_t)(swap | (fx << 1) | (fy << 2)), "pack writes flag bits");
                back.swap = back.flip_x = back.flip_y = -1;
                check(ew_tcal_unpack(packed, &back) == 0, "unpack accepts packed value");
                check(back.swap == swap && back.flip_x == fx && back.flip_y == fy, "pack/unpack round-trip");
            }
        }
    }
    /* pack treats any nonzero flag as 1 */
    {
        ew_tcal c;
        uint8_t packed[EW_TCAL_STORE_LEN];
        c.swap = 7; c.flip_x = -2; c.flip_y = 0;
        ew_tcal_pack(&c, packed);
        check(packed[1] == 3, "pack normalizes nonzero flags to 1");
    }
}

static void test_unpack_rejects(void)
{
    static const uint8_t bad[][2] = {
        {0, 0},        /* version 0 (includes the cleared store) */
        {2, 0},        /* version from the future */
        {255, 7},      /* version 255 */
        {1, 0x08},     /* reserved bit 3 */
        {1, 0x80},     /* reserved bit 7 */
        {1, 0xff},     /* reserved bits set alongside valid flags */
        {1, 0x0f},     /* bit 3 set */
    };
    ew_tcal c;
    size_t i;
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        c.swap = c.flip_x = c.flip_y = 0;
        check(ew_tcal_unpack(bad[i], &c) == -1, "unpack rejects bad version / reserved bits");
    }
    {
        static const uint8_t good[2] = {1, 5};
        check(ew_tcal_unpack(good, &c) == 0 && c.swap == 1 && c.flip_x == 0 && c.flip_y == 1,
              "unpack accepts version 1 with flag bits");
    }
}

int main(void)
{
    test_apply_table();
    test_clamp();
    test_invert_roundtrip();
    test_default();
    test_pack_unpack();
    test_unpack_rejects();
    if (failures != 0) {
        printf("touch_cal_test FAILED (%d)\n", failures);
        return 1;
    }
    printf("touch_cal_test ok\n");
    return 0;
}
