/* sys.inspect: what is at a point of the screen.
 *
 * Only compiled for a board that declares the capability (CAPGATE.toml). It reads the last scene the foreground app showed (s->lastshow, the app's own, before the system added anything), so the app
 * under it does not have to help; `page` is the optional name the app gave with sys.app.page. When the caller is an overlay the foreground app is the parked one: its block is put back for the
 * time of the call (ew_overlay_with_foreground), so the chrome rectangle and the page are its own. The status bar, the title row and the soft key strip are the system's: a point there is
 * `system`, without an element. Nothing is returned that is not already drawn on the screen. */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"
#include "node_scene.h"

#if EW_CAP_SYS_INSPECT

#define LABEL_MAX 64
#define POOL_BYTES 4096

static const char *const k_kind[] = {"text", "rect", "polyline", "mask", "image"};

typedef struct {
    int has_x, has_y;
    int64_t x, y;
} at_args;

static int parse_at(const uint8_t *args, size_t n, at_args *a)
{
    ncbor_r r;
    uint64_t pairs, i;

    memset(a, 0, sizeof(*a));
    ncbor_r_init(&r, args, n);
    if (n == 0 || ncbor_r_map(&r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;

        if (ew_r_str(&r, &k, &kl) != 0) {
            return -1;
        }
        if (kl == 1 && (k[0] == 'x' || k[0] == 'y')) {
            int64_t v;

            if (ncbor_r_int(&r, &v) != 0) {
                return -1;
            }
            if (k[0] == 'x') {
                a->x = v;
                a->has_x = 1;
            } else {
                a->y = v;
                a->has_y = 1;
            }
        } else if (ncbor_r_skip(&r) != 0) {
            return -1;
        }
    }
    return a->has_x && a->has_y ? 0 : -1;
}

static int inside(const weave_box *b, int x, int y)
{
    return b->has_box && x >= b->x && x < b->x + b->w && y >= b->y && y < b->y + b->h;
}

/* The squared distance from a point to a box (0 inside). */
static int64_t dist2(const weave_box *b, int x, int y)
{
    int64_t dx = 0, dy = 0;

    if (x < b->x) {
        dx = b->x - x;
    } else if (x >= b->x + b->w) {
        dx = x - (b->x + b->w - 1);
    }
    if (y < b->y) {
        dy = b->y - y;
    } else if (y >= b->y + b->h) {
        dy = y - (b->y + b->h - 1);
    }
    return dx * dx + dy * dy;
}

/* The answer for the foreground app's scene (the running fields are its own now). */
static size_t inspect_here(ew_system *s, int x, int y)
{
    const ew_app_def *def = s->fg_def;
    const node_board *board = s->node->cfg.board;
    const uint32_t cap_el = board->scene.max_elements;
    const uint8_t *scene;
    size_t scene_n, pool_off, pts_off, boxes_off, mem_n;
    uint8_t *mem;
    node_scene_ws ws;
    weave_scene sc;
    weave_box *boxes;
    ncbor_r r;
    char derr[64];
    int ix, rx = 0, ry = 0, rw = 0, rh = 0, chrome, hit = -1, near_i = -1;
    int64_t near_d = 0;
    const char *chrome_label = NULL;
    const char *label = NULL;
    size_t label_n = 0;
    ncbor_w w;
    unsigned fields;

    if (s->fg_kind != EW_FG_APP || def == NULL || s->lastshow == NULL || s->lastshow_len == 0) {
        return ew_result_error(s, "no_scene: no app has drawn anything");
    }
    if (ew_cbor_map_find(s->lastshow, s->lastshow_len, "scene", &scene, &scene_n) != 0) {
        return ew_result_error(s, "no_scene: the last picture has no scene");
    }
    ew_chrome_rect(s, &rx, &ry, &rw, &rh);
    chrome = x < rx || x >= rx + rw || y < ry || y >= ry + rh;
    if (chrome) {
        chrome_label = y < (int)EW_CHROME_BAR_H ? "status bar" : (y < ry ? "title" : "soft keys");
    }
    pts_off = ((size_t)cap_el * sizeof(weave_element) + 7u) & ~(size_t)7u;
    pool_off = pts_off + (((size_t)WEAVE_MAX_POINT_INTS * sizeof(int32_t) + 7u) & ~(size_t)7u);
    boxes_off = pool_off + POOL_BYTES;
    mem_n = boxes_off + (size_t)cap_el * sizeof(weave_box);
    mem = (uint8_t *)ew_alloc(s, mem_n);
    if (mem == NULL) {
        return ew_result_error(s, "no_memory");
    }
    ws.els = (weave_element *)mem;
    ws.els_cap = cap_el;
    ws.pts = (int32_t *)(mem + pts_off);
    ws.pts_cap = WEAVE_MAX_POINT_INTS;
    ws.pool = (char *)(mem + pool_off);
    ws.pool_cap = POOL_BYTES;
    boxes = (weave_box *)(mem + boxes_off);
    ncbor_r_init(&r, scene, scene_n);
    if (node_scene_decode_ws(&ws, &r, &sc, derr, sizeof(derr)) != 0) {
        ew_free(s, mem);
        return ew_result_error(s, "no_scene: the last scene cannot be read");
    }
    (void)weave_element_boxes(&board->scene, &sc, boxes, cap_el);
    for (ix = (int)sc.count - 1; ix >= 0 && !chrome; --ix) {          /* the top element first */
        if (inside(&boxes[ix], x, y)) {
            hit = ix;
            break;
        }
    }
    for (ix = 0; ix < (int)sc.count && !chrome; ++ix) {              /* the nearest text (a later one wins a tie: it is on top) */
        const int64_t d = dist2(&boxes[ix], x, y);

        if (sc.elements[ix].kind == 0 && sc.elements[ix].text_len > 0 && boxes[ix].has_box && (near_i < 0 || d <= near_d)) {
            near_i = ix;
            near_d = d;
        }
    }
    if (near_i >= 0) {
        label = sc.elements[near_i].text;
        label_n = sc.elements[near_i].text_len < LABEL_MAX ? sc.elements[near_i].text_len : LABEL_MAX - 1u;
    } else if (chrome) {
        label = chrome_label;
        label_n = strlen(chrome_label);
    }
    fields = 5u + (hit >= 0 ? 1u : 0u) + (label != NULL ? 1u : 0u);      /* ok, app, version, system, page */
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, fields);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "app");
    ncbor_w_text(&w, def->id);
    ncbor_w_text(&w, "version");
    ncbor_w_text(&w, def->version != NULL ? def->version : "");
    ncbor_w_text(&w, "system");
    ncbor_w_bool(&w, def->system || chrome);
    ncbor_w_text(&w, "page");
    ncbor_w_text(&w, s->page);
    if (hit >= 0) {
        const weave_element *e = &sc.elements[hit];

        ncbor_w_text(&w, "element");
        ncbor_w_map(&w, e->kind == 0 && e->text_len > 0 ? 4u : 3u);
        ncbor_w_text(&w, "index");
        ncbor_w_int(&w, hit);
        ncbor_w_text(&w, "kind");
        ncbor_w_text(&w, e->kind < 5 ? k_kind[e->kind] : "text");
        ncbor_w_text(&w, "rect");
        ncbor_w_map(&w, 4);
        ncbor_w_text(&w, "x");
        ncbor_w_int(&w, boxes[hit].x);
        ncbor_w_text(&w, "y");
        ncbor_w_int(&w, boxes[hit].y);
        ncbor_w_text(&w, "w");
        ncbor_w_int(&w, boxes[hit].w);
        ncbor_w_text(&w, "h");
        ncbor_w_int(&w, boxes[hit].h);
        if (e->kind == 0 && e->text_len > 0) {
            ncbor_w_text(&w, "text");
            ncbor_w_textn(&w, e->text, e->text_len < LABEL_MAX ? e->text_len : LABEL_MAX - 1u);
        }
    }
    if (label != NULL) {
        ncbor_w_text(&w, "label");
        ncbor_w_textn(&w, label, label_n);
    }
    ew_free(s, mem);
    return w.overflow ? ew_result_error(s, "too_large") : w.len;
}

size_t ew_prov_inspect(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    const char *gate;
    at_args a;
    size_t rlen;

    if (strcmp(method, "at") != 0) {
        return ew_result_not_supported(s, "sys.inspect", method);
    }
    gate = ew_perm_gate(s, EW_PERM_OVERLAY);
    if (gate != NULL) {
        return ew_result_error(s, gate);
    }
    if (parse_at(args, n, &a) != 0) {
        return ew_result_error(s, "bad_args: need { x = <int>, y = <int> }");
    }
    if (a.x < 0 || a.y < 0 || a.x >= ew_screen_w(s) || a.y >= ew_screen_h(s)) {
        return ew_result_error(s, "bad_args: the point is outside the screen");
    }
    ew_overlay_with_foreground(s, 1);                  /* under an overlay: the foreground app's own fields */
    rlen = inspect_here(s, (int)a.x, (int)a.y);
    ew_overlay_with_foreground(s, 0);
    return rlen;
}

#else
typedef int ew_inspect_not_compiled;        /* the board does not declare sys.inspect (CAPGATE.toml keeps this file out of its build) */
#endif
