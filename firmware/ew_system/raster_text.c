/* raster.text on the device: the arguments of `render`, and its result {w, h, bits} written straight into the buffer of the reply. Pure functions, used by the device system layer (prov_raster.c) and by the host of one
 * app on a chip without PSRAM (firmware/ew_solo), which first asks how large the reply will be. The same contract, the same line breaking (ew_font.c) as the Hub's provider. */
#include <string.h>

#include "ew_sys_priv.h"

const char *ew_raster_plan(ew_raster_job *j, const ew_font *(*font_for_px)(void *, int), void *ctx, const uint8_t *args, size_t n)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t px = 16, max_w = 4096;
    int rc;

    memset(j, 0, sizeof(*j));
    j->text = "";
    j->w = -1;
    ncbor_r_init(&r, args, n);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return "bad_args: need a map";
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ew_r_str(&r, &k, &kl) != 0) {
            return "bad_args";
        }
        if (kl == 4 && memcmp(k, "text", 4) == 0) {
            if (ew_r_str(&r, &j->text, &j->len) != 0) {
                return "bad_args: text";
            }
        } else if (kl == 2 && memcmp(k, "px", 2) == 0) {
            if (ncbor_r_int(&r, &px) != 0) {
                return "bad_args: px";
            }
        } else if (kl == 9 && memcmp(k, "max_width", 9) == 0) {
            if (ncbor_r_int(&r, &max_w) != 0) {
                return "bad_args: max_width";
            }
        } else if (ncbor_r_skip(&r) != 0) {
            return "bad_args";
        }
    }
    if (px < 8 || px > 160) {
        return "bad_args: px out of range";
    }
    j->max_w = max_w <= 0 || max_w > 4096 ? 4096 : (int)max_w;
    j->font = font_for_px != NULL ? font_for_px(ctx, (int)px) : NULL;
    if (j->font == NULL) {
        return "no_font: this device has no font for that size";
    }
    rc = ew_text_render(j->font, j->text, j->len, j->max_w, NULL, 0, &j->w, &j->h, NULL);      /* no room is given: it only says how large the picture is */
    if (j->w < 0) {
        return rc == EW_FONT_E_TOO_LARGE ? "too_large: text does not fit in one reply" : "raster_failed";
    }
    j->room = (size_t)((j->w + 7) / 8) * (size_t)j->h + EW_RASTER_HEAD;
    return NULL;
}

const char *ew_raster_result(const ew_raster_job *j, uint8_t *out, size_t cap, size_t *len)
{
    const size_t bits = j->room - EW_RASTER_HEAD;
    ncbor_w w;
    int pw, ph;

    if (j->room > cap) {
        return "too_large: text does not fit in one reply";
    }
    ncbor_w_init(&w, out, cap);
    ncbor_w_map(&w, 3);                     /* 契約的 result 只有 w、h、bits（和 Hub 版同形狀；weave.lua 會補 ok） */
    ncbor_w_text(&w, "w");
    ncbor_w_int(&w, j->w);
    ncbor_w_text(&w, "h");
    ncbor_w_int(&w, j->h);
    ncbor_w_text(&w, "bits");
    ncbor_w_bytes_head(&w, bits);
    if (w.overflow || w.len + bits > cap || ew_text_render(j->font, j->text, j->len, j->max_w, out + w.len, bits, &pw, &ph, NULL) != EW_FONT_OK) {
        return "raster_failed";
    }
    *len = w.len + bits;
    return NULL;
}
