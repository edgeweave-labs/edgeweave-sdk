/* 本機 raster.text：用 ew_font 把文字點陣化成 1 bpp 遮罩（和 Hub 版同一個契約、同樣的斷行向量）。
 * 這一波不宣告給 Hub（Hub 的綁定還沒有「本機優先」規則，宣告出去 Hub 上的 app 可能綁到這個回覆只有 64 KB 的提供者而變慢；M3 加規則時再宣告）。 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

size_t ew_result_error(ew_system *s, const char *error)
{
    ncbor_w w;
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 0);
    ncbor_w_text(&w, "error");
    ncbor_w_text(&w, error);
    return w.overflow ? 0 : w.len;
}

/* 「這個能力種類沒有這個方法」的標準回覆（所有 ew_prov_* 的 default 分支共用；契約有、本機不提供的方法也是這個）。 */
size_t ew_result_not_supported(ew_system *s, const char *kind, const char *method)
{
    char err[80];
    snprintf(err, sizeof(err), "not_supported: %.24s.%.32s", kind, method);
    return ew_result_error(s, err);
}

/* 把 render 的結果（w、h、bits 在 src 裡）包成 result map 放進 outbuf */
static size_t pack_result(ew_system *s, int w, int h, const uint8_t *bits, size_t bits_len)
{
    ncbor_w out;
    ncbor_w_init(&out, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&out, 3);                   /* 契約的 result 只有 w、h、bits（和 Hub 版同形狀；weave.lua 會補 ok） */
    ncbor_w_text(&out, "w");
    ncbor_w_int(&out, w);
    ncbor_w_text(&out, "h");
    ncbor_w_int(&out, h);
    ncbor_w_text(&out, "bits");
    ncbor_w_bytes(&out, bits, bits_len);
    return out.overflow ? ew_result_error(s, "too_large: result does not fit") : out.len;
}

size_t ew_prov_raster(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    ncbor_r r;
    uint64_t pairs, i;
    const char *text = "";
    size_t text_len = 0;
    int64_t px = 16, max_w = 4096;
    const ew_font *f;
    int w = 0, h = 0, missing = 0, rc;
    size_t bits_len;

    if (strcmp(method, "render") != 0) {
        return ew_result_not_supported(s, "raster.text", method);
    }
    ncbor_r_init(&r, args, n);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return ew_result_error(s, "bad_args: need a map");
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ew_r_str(&r, &k, &kl) != 0) {
            return ew_result_error(s, "bad_args");
        }
        if (kl == 4 && memcmp(k, "text", 4) == 0) {
            if (ew_r_str(&r, &text, &text_len) != 0) {
                return ew_result_error(s, "bad_args: text");
            }
        } else if (kl == 2 && memcmp(k, "px", 2) == 0) {
            if (ncbor_r_int(&r, &px) != 0) {
                return ew_result_error(s, "bad_args: px");
            }
        } else if (kl == 9 && memcmp(k, "max_width", 9) == 0) {
            if (ncbor_r_int(&r, &max_w) != 0) {
                return ew_result_error(s, "bad_args: max_width");
            }
        } else if (ncbor_r_skip(&r) != 0) {
            return ew_result_error(s, "bad_args");
        }
    }
    if (px < 8 || px > 160) {
        return ew_result_error(s, "bad_args: px out of range");
    }
    if (max_w <= 0 || max_w > 4096) {
        max_w = 4096;
    }
    f = s->p.font_for_px != NULL ? s->p.font_for_px(s->p.ctx, (int)px) : NULL;
    if (f == NULL) {
        return ew_result_error(s, "no_font: this device has no font for that size");
    }
    rc = ew_text_render(f, text, text_len, (int)max_w, s->msgbuf, EW_OUT_MAX - 64u, &w, &h, &missing);
    if (rc == EW_FONT_E_TOO_LARGE) {
        return ew_result_error(s, "too_large: text does not fit in one reply");
    }
    if (rc != EW_FONT_OK) {
        return ew_result_error(s, "raster_failed");
    }
    bits_len = (size_t)((w + 7) / 8) * (size_t)h;
    return pack_result(s, w, h, s->msgbuf, bits_len);
}

/* ---- 備援畫面：app 全部停掉、首頁也出錯時，用 C 畫一張「哪裡壞了」的整頁畫面（只用 mask 與 rect，不靠任何 app） */

static void put_mask(ncbor_w *w, int x, int y, int mw, int mh, const uint8_t *bits, size_t n)
{
    ncbor_w_map(w, 7);
    ncbor_w_text(w, "kind");
    ncbor_w_text(w, "mask");
    ncbor_w_text(w, "x");
    ncbor_w_int(w, x);
    ncbor_w_text(w, "y");
    ncbor_w_int(w, y);
    ncbor_w_text(w, "w");
    ncbor_w_int(w, mw);
    ncbor_w_text(w, "h");
    ncbor_w_int(w, mh);
    ncbor_w_text(w, "color");
    ncbor_w_text(w, "black");
    ncbor_w_text(w, "bits");
    ncbor_w_bytes(w, bits, n);
}

int ew_show_text(ew_system *s, const char *title, const char *line)
{
    const ew_font *f28 = s->p.font_for_px != NULL ? s->p.font_for_px(s->p.ctx, 28) : NULL;
    const ew_font *f16 = s->p.font_for_px != NULL ? s->p.font_for_px(s->p.ctx, 16) : NULL;
    ncbor_w w;
    uint8_t *tmp = s->argbuf;                 /* 暫存放 bits：argbuf 在這個時候沒人用 */
    size_t out_len = 0;
    int mw, mh, miss;
    int y = 160;
    unsigned nel = 0;

    if (f28 == NULL || f16 == NULL) {
        return -1;
    }
    /* 場景最多三個元素：標題、說明、一條線；先數好個數才能寫 map 標頭，所以三個固定都寫 */
    ncbor_w_init(&w, s->msgbuf, EW_MSG_MAX);
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "scene");
    ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "background");
    ncbor_w_text(&w, "white");
    ncbor_w_text(&w, "elements");
    ncbor_w_array(&w, 3);
    if (ew_text_render(f28, title, strlen(title), 420, tmp, 60000, &mw, &mh, &miss) != EW_FONT_OK) {
        return -1;
    }
    put_mask(&w, 30, y, mw, mh, tmp, (size_t)((mw + 7) / 8) * (size_t)mh);
    ++nel;
    y += mh + 24;
    ncbor_w_map(&w, 7);                       /* 一條粗線 */
    ncbor_w_text(&w, "kind");
    ncbor_w_text(&w, "rect");
    ncbor_w_text(&w, "x");
    ncbor_w_int(&w, 30);
    ncbor_w_text(&w, "y");
    ncbor_w_int(&w, y - 12);
    ncbor_w_text(&w, "w");
    ncbor_w_int(&w, 420);
    ncbor_w_text(&w, "h");
    ncbor_w_int(&w, 3);
    ncbor_w_text(&w, "color");
    ncbor_w_text(&w, "black");
    ncbor_w_text(&w, "filled");
    ncbor_w_bool(&w, 1);
    ++nel;
    if (ew_text_render(f16, line, strlen(line), 420, tmp, 60000, &mw, &mh, &miss) != EW_FONT_OK) {
        return -1;
    }
    put_mask(&w, 30, y + 12, mw, mh, tmp, (size_t)((mw + 7) / 8) * (size_t)mh);
    ++nel;
    if (w.overflow) {
        return -1;
    }
    (void)nel;
    if (node_local_call(s->node, "screen", "show", s->msgbuf, w.len, s->outbuf, EW_OUT_MAX, &out_len) != 0) {
        return -1;
    }
    {
        const uint8_t *v;
        size_t vn;
        ncbor_r rr;
        int ok = 0;
        if (ew_cbor_map_find(s->outbuf, out_len, "ok", &v, &vn) == 0) {
            ncbor_r_init(&rr, v, vn);
            (void)ncbor_r_bool(&rr, &ok);
        }
        return ok ? 0 : -1;
    }
}
