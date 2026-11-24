/* The system's additions to a scene (internal to ew_system; included by ew_sys_priv.h).
 *
 * An app draws a scene; before the node sees it the system layer adds what the system owns: the status bar and the title row (chrome.c), the soft key strip (softkeys.c) and the clock block of
 * the lock screen (lockscreen.c), and sets the refresh hint of the update (lockscreen.c decides it). This file is the one place that turns those additions into scene elements and writes the
 * result (scene_compose.c). The additions are collected in an `ew_items` first; the builders only call the `ew_items_*` primitives. */
#ifndef EW_SCENE_H
#define EW_SCENE_H

#include <stddef.h>
#include <stdint.h>

#define EW_ITEMS_MAX 40              /* elements the system adds to one scene */

struct ew_system;

typedef struct {
    uint8_t kind;                    /* 0 rect, 1 mask, 2 polyline (a line between two points) */
    uint8_t filled;
    uint8_t radius;
    const char *color;
    int x, y, w, h;                  /* polyline: x, y = start, w, h = end */
    size_t bits;                     /* mask: offset into the scratch area */
    size_t bits_len;
} ew_item;

typedef struct {
    struct ew_system *s;
    uint8_t *scratch;                /* the bitmaps of the mask items */
    size_t cap;
    size_t used;
    ew_item it[EW_ITEMS_MAX];
    unsigned n;
    int ok;                          /* 0 once something did not fit: nothing is added at all */
    uint32_t chrome_sig;             /* what the chrome built says it drew (chrome.c commits it to the system when the scene goes out) */
    int chrome_built;
} ew_items;

void ew_items_rect(ew_items *c, int x, int y, int w, int h, const char *color, int filled, int radius);
void ew_items_line(ew_items *c, int x0, int y0, int x1, int y1);
/* Text as a mask. align: 0 = x is the left edge, 1 = the right edge, 2 = the centre. Returns the width, 0 when nothing was added. */
int ew_items_text(ew_items *c, int px, const char *str, int x, int y, int max_w, int align, int *out_h);
int ew_items_art(ew_items *c, const char *const *art, int rows, int x, int y);

/* The scene the node gets for one show: `src` (the app's args map) with the chrome and the lock clock block appended to the scene's elements and the refresh hint set.
 * refresh: the caller's explicit choice ("full" for the settings button), or NULL to let the system decide (lockscreen.c: ambient while locked or just after unlocking, otherwise the app's own).
 * Returns the length written to dst, or 0 when nothing needs to change (use `src` as it is) or the result does not fit. */
size_t ew_scene_compose(struct ew_system *s, const uint8_t *src, size_t n, const char *refresh, uint8_t *dst, size_t cap);

#endif
