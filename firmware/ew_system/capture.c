/* sys.capture: the picture of the foreground scene as a 1 bit bitmap, kept as a blob (blob.c).
 *
 * Only compiled for a board that declares the capability (CAPGATE.toml). The picture is made when asked for, from the foreground app's last scene with the chrome of the system (the same compose
 * that put it on the screen) and without the overlay; it is drawn by the same renderer the node uses (scene/weave_scene.c), into a buffer that is freed before the call returns. The bits go into a
 * blob in PSRAM (a whole 480x800 screen is 48,000 bytes) and the app gets the handle, never the bytes: it passes the handle on as an argument of a call to the host (docs/design/blob.md). */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"
#include "node_scene.h"

#if EW_CAP_SYS_CAPTURE

#define POOL_BYTES 4096

typedef struct {
    int has;
    int64_t x, y, w, h;
} rect_args;

static int parse_rect(const uint8_t *args, size_t n, rect_args *a)
{
    ncbor_r r;
    uint64_t pairs, i;

    memset(a, 0, sizeof(*a));
    if (n == 0) {
        return 0;
    }
    ncbor_r_init(&r, args, n);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;

        if (ew_r_str(&r, &k, &kl) != 0) {
            return -1;
        }
        if (kl == 4 && memcmp(k, "rect", 4) == 0) {
            uint64_t rp, j;

            if (ncbor_r_map(&r, &rp) != 0) {
                if (ncbor_r_skip(&r) != 0) {                /* not a map (nil): the whole screen */
                    return -1;
                }
                continue;
            }
            for (j = 0; j < rp; ++j) {
                const char *rk;
                size_t rkl;
                int64_t v;

                if (ew_r_str(&r, &rk, &rkl) != 0) {
                    return -1;
                }
                if (rkl == 1 && (rk[0] == 'x' || rk[0] == 'y' || rk[0] == 'w' || rk[0] == 'h')) {
                    if (ncbor_r_int(&r, &v) != 0) {
                        return -1;
                    }
                    *(rk[0] == 'x' ? &a->x : (rk[0] == 'y' ? &a->y : (rk[0] == 'w' ? &a->w : &a->h))) = v;
                } else if (ncbor_r_skip(&r) != 0) {
                    return -1;
                }
            }
            a->has = 1;
        } else if (ncbor_r_skip(&r) != 0) {
            return -1;
        }
    }
    return 0;
}

static int palette_index(const weave_spec *spec, const char *name)
{
    uint32_t i;

    for (i = 0; name != NULL && i < spec->palette_count; ++i) {
        if (strcmp(spec->palette[i], name) == 0) {
            return (int)i;
        }
    }
    return 0;
}

/* The foreground app's picture (the running fields are its own now), cropped to the rect, as the result map. */
static size_t capture_here(ew_system *s, const rect_args *ra)
{
    const node_board *board = s->node->cfg.board;
    const weave_spec *spec = &board->scene;
    const uint32_t cap_el = board->scene.max_elements;
    const int sw = spec->width, sh = spec->height;
    const uint8_t *src = s->lastshow, *scene;
    size_t alen = s->lastshow_len, scene_n, clen, pts_off, pool_off, fb_off, mem_n, stride, bits_n;
    uint8_t *mem, *fb, *out;
    ew_blob *blob;
    const char *why = "";
    node_scene_ws ws;
    weave_scene sc;
    weave_status st;
    ncbor_r r;
    ncbor_w w;
    char derr[64];
    int x0 = 0, y0 = 0, cw = sw, ch = sh, bg, row, col;

    if (s->fg_kind != EW_FG_APP || s->fg_def == NULL || s->lastshow == NULL || s->lastshow_len == 0) {
        return ew_result_error(s, "no_scene: no app has drawn anything");
    }
    if (ra->has) {
        const int64_t x1 = ra->x + ra->w, y1 = ra->y + ra->h;

        x0 = (int)(ra->x < 0 ? 0 : (ra->x > sw ? sw : ra->x));
        y0 = (int)(ra->y < 0 ? 0 : (ra->y > sh ? sh : ra->y));
        cw = (int)((x1 > sw ? sw : x1) - x0);
        ch = (int)((y1 > sh ? sh : y1) - y0);
        if (ra->w <= 0 || ra->h <= 0 || cw <= 0 || ch <= 0) {
            return ew_result_error(s, "bad_args: the rect is empty or outside the screen");
        }
    }
    stride = ((size_t)cw + 7u) / 8u;
    bits_n = stride * (size_t)ch;
#if EW_CAP_SYS_OVERLAY
    {   /* the picture is the foreground without the overlay */
        const unsigned saved_n = s->ovl.n;

        s->ovl.n = 0;
        s->banner_hold = 1;                                /* and without the one-time line of a closed overlay: that is not part of the app's screen */
        clen = ew_scene_compose(s, src, alen, NULL, s->msgbuf, EW_MSG_MAX);
        s->banner_hold = 0;
        s->ovl.n = saved_n;
    }
#else
    s->banner_hold = 1;
    clen = ew_scene_compose(s, src, alen, NULL, s->msgbuf, EW_MSG_MAX);
    s->banner_hold = 0;
#endif
    if (clen > 0 && clen <= EW_ARG_MAX) {
        src = s->msgbuf;
        alen = clen;
    }
    if (ew_cbor_map_find(src, alen, "scene", &scene, &scene_n) != 0) {
        return ew_result_error(s, "no_scene: the last picture has no scene");
    }
    pts_off = ((size_t)cap_el * sizeof(weave_element) + 7u) & ~(size_t)7u;
    pool_off = pts_off + (((size_t)WEAVE_MAX_POINT_INTS * sizeof(int32_t) + 7u) & ~(size_t)7u);
    fb_off = pool_off + POOL_BYTES;
    mem_n = fb_off + (size_t)sw * (size_t)sh;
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
    fb = mem + fb_off;
    ncbor_r_init(&r, scene, scene_n);
    if (node_scene_decode_ws(&ws, &r, &sc, derr, sizeof(derr)) != 0) {
        ew_free(s, mem);
        return ew_result_error(s, "no_scene: the last scene cannot be read");
    }
    st = weave_render(spec, &sc, fb, (size_t)sw * (size_t)sh);
    if (st.code != WEAVE_OK) {
        ew_free(s, mem);
        return ew_result_error(s, "no_scene: the last scene cannot be drawn");
    }
    bg = palette_index(spec, sc.background);
    blob = ew_blob_new(s, (uint32_t)bits_n, "image/1bpp", &why);
    if (blob == NULL) {
        ew_free(s, mem);
        return ew_result_error(s, why);
    }
    out = blob->data;
    memset(out, 0, bits_n);
    for (row = 0; row < ch; ++row) {                   /* the top row first, each row padded to a byte, the high bit on the left; a set bit is a pixel that is not the background */
        for (col = 0; col < cw; ++col) {
            if (fb[(size_t)(y0 + row) * (size_t)sw + (size_t)(x0 + col)] != (uint8_t)bg) {
                out[(size_t)row * stride + (size_t)(col / 8)] |= (uint8_t)(0x80u >> (col % 8));
            }
        }
    }
    ew_blob_seal(s, blob, (uint32_t)bits_n);
    ew_free(s, mem);
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, 4);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "w");
    ncbor_w_int(&w, cw);
    ncbor_w_text(&w, "h");
    ncbor_w_int(&w, ch);
    ncbor_w_text(&w, "blob");
    (void)ew_blob_put_handle(&w, blob);
    return w.overflow ? ew_result_error(s, "internal: the result did not fit") : w.len;
}

size_t ew_prov_capture(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    const char *gate;
    rect_args ra;
    size_t rlen;

    if (strcmp(method, "discard") == 0) {
        return ew_blob_discard(s, args, n);
    }
    if (strcmp(method, "screen") != 0) {
        return ew_result_not_supported(s, "sys.capture", method);
    }
    gate = ew_perm_gate(s, EW_PERM_OVERLAY);
    if (gate != NULL) {
        return ew_result_error(s, gate);
    }
    if (parse_rect(args, n, &ra) != 0) {
        return ew_result_error(s, "bad_args: rect is { x, y, w, h }");
    }
    ew_overlay_with_foreground(s, 1);                  /* under an overlay: the foreground app's own fields */
    rlen = capture_here(s, &ra);
    ew_overlay_with_foreground(s, 0);
    return rlen;
}

#else
typedef int ew_capture_not_compiled;        /* the board does not declare sys.capture (CAPGATE.toml keeps this file out of its build) */
#endif
