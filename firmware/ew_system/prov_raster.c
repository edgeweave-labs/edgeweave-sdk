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

size_t ew_prov_raster(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    ew_raster_job job;
    const char *err;
    size_t len = 0;

    if (strcmp(method, "render") != 0) {
        return ew_result_not_supported(s, "raster.text", method);
    }
    err = ew_raster_plan(&job, s->p.font_for_px, s->p.ctx, args, n);
    if (err == NULL) {
        err = ew_raster_result(&job, s->outbuf, EW_OUT_MAX, &len);
    }
    return err != NULL ? ew_result_error(s, err) : len;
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
    node_show_mark(s->node, s->pic_no = ++s->marks);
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
