/* ew_font：見 ew_font.h。可攜 C11，不 include 任何平台標頭、不配置 heap。 */
#include "ew_font.h"

#include <string.h>

#define HDR_SIZE 16u
#define ENT_SIZE 13u          /* EWF1：cp u32、偏移 u32、adv w h x_off y_off */
#define ENT_SIZE_PACKED 10u   /* EWF2：cp u16、偏移 u24、adv w h x_off y_off */

static uint32_t rd16(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return rd16(p) | (rd16(p + 2) << 16); }

static size_t ent_size(const ew_font *f) { return f->packed ? ENT_SIZE_PACKED : ENT_SIZE; }

/* 字表一筆：回傳點陣偏移，*cp 填碼點，*m 指到 adv w h x_off y_off（兩種格式最後五個位元組相同）。 */
static uint32_t entry(const ew_font *f, uint32_t i, uint32_t *cp, const uint8_t **m)
{
    const uint8_t *e = f->table + (size_t)i * ent_size(f);
    *m = e + ent_size(f) - 5u;
    if (f->packed) {
        *cp = rd16(e);
        return rd16(e + 2) | ((uint32_t)e[4] << 16);
    }
    *cp = rd32(e);
    return rd32(e + 4);
}

/* 點陣一列佔幾個位元：EWF1 補齊到整個位元組，EWF2 就是字寬。 */
static uint32_t row_bits(const ew_font *f, unsigned w) { return f->packed ? w : (w + 7u) / 8u * 8u; }

int ew_font_open(ew_font *f, const uint8_t *data, size_t len)
{
    if (f == NULL || data == NULL || len < HDR_SIZE || rd16(data + 4) != 1u) {
        return EW_FONT_E_BAD;
    }
    ew_font t = {0};
    if (memcmp(data, "EWF2", 4) == 0) {
        t.packed = 1;
    } else if (memcmp(data, "EWF1", 4) != 0) {
        return EW_FONT_E_BAD;
    }
    t.n = rd32(data + 12);
    if (t.n > (len - HDR_SIZE) / ent_size(&t)) {
        return EW_FONT_E_BAD;
    }
    t.table = data + HDR_SIZE;
    t.bitmaps = t.table + (size_t)t.n * ent_size(&t);
    const size_t bitmap_len = len - HDR_SIZE - (size_t)t.n * ent_size(&t);
    uint32_t prev = 0;
    for (uint32_t i = 0; i < t.n; i++) {
        uint32_t cp;
        const uint8_t *m;
        const uint32_t off = entry(&t, i, &cp, &m);
        if (i > 0 && cp <= prev) {
            return EW_FONT_E_BAD;
        }
        prev = cp;
        const uint64_t need = ((uint64_t)row_bits(&t, m[1]) * m[2] + 7u) / 8u;
        if ((uint64_t)off + need > bitmap_len) {
            return EW_FONT_E_BAD;
        }
    }
    *f = t;
    f->px = (uint16_t)rd16(data + 6);
    f->ascent = (uint16_t)rd16(data + 8);
    f->descent = (uint16_t)rd16(data + 10);
    return EW_FONT_OK;
}

int ew_font_find(const ew_font *f, uint32_t cp, ew_glyph *g)
{
    uint32_t lo = 0, hi = f->n;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        const uint8_t *m;
        uint32_t c;
        const uint32_t off = entry(f, mid, &c, &m);
        if (c == cp) {
            g->cp = cp;
            g->adv = m[0];
            g->w = m[1];
            g->h = m[2];
            g->x_off = (int8_t)m[3];
            g->y_off = (int8_t)m[4];
            g->bits = (m[1] != 0u && m[2] != 0u) ? f->bitmaps + off : NULL;
            return 1;
        }
        if (c < cp) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return 0;
}

const ew_font *ew_font_pick(const ew_font_set *s, int px)
{
    const ew_font *best = NULL;
    int best_d = 0;
    if (s == NULL) {
        return NULL;
    }
    for (unsigned i = 0; i < s->n; i++) {
        int d = (int)s->fonts[i]->px - px;
        if (d < 0) {
            d = -d;
        }
        if (best == NULL || d < best_d) {   /* 由小到大排：平手時先看到的（小的）留下 */
            best = s->fonts[i];
            best_d = d;
        }
    }
    return best;
}

const ew_font *ew_font_set_get(void *ctx, int px) { return ew_font_pick((const ew_font_set *)ctx, px); }

const ew_font *ew_font_lookup(const ew_font_source *srcs, unsigned n, int px)
{
    for (unsigned i = 0; i < n; i++) {
        const ew_font *f = srcs[i].get != NULL ? srcs[i].get(srcs[i].ctx, px) : NULL;
        if (f != NULL) {
            return f;
        }
    }
    return NULL;
}

/* ---- UTF-8 與字距 */

/* 下一個碼點；壞掉的序列吃一個位元組、回 0xFFFD。 */
static unsigned utf8_next(const uint8_t *s, size_t n, uint32_t *cp)
{
    const uint8_t c = s[0];
    unsigned need;
    uint32_t v, min;
    if (c < 0x80u) {
        *cp = c;
        return 1;
    }
    if (c >= 0xC2u && c <= 0xDFu) {
        need = 1; v = c & 0x1Fu; min = 0x80u;
    } else if (c >= 0xE0u && c <= 0xEFu) {
        need = 2; v = c & 0x0Fu; min = 0x800u;
    } else if (c >= 0xF0u && c <= 0xF4u) {
        need = 3; v = c & 0x07u; min = 0x10000u;
    } else {
        *cp = 0xFFFDu;
        return 1;
    }
    if (n < need + 1u) {
        *cp = 0xFFFDu;
        return 1;
    }
    for (unsigned i = 1; i <= need; i++) {
        if ((s[i] & 0xC0u) != 0x80u) {
            *cp = 0xFFFDu;
            return 1;
        }
        v = (v << 6) | (s[i] & 0x3Fu);
    }
    if (v < min || v > 0x10FFFFu || (v >= 0xD800u && v <= 0xDFFFu)) {
        *cp = 0xFFFDu;
        return 1;
    }
    *cp = v;
    return need + 1u;
}

/* 缺字的字距：全形（CJK 與全形標點，碼點 ≥ U+2E80）＝px，其餘半形＝px/2。 */
static int advance_of(const ew_font *f, uint32_t cp, unsigned *missing)
{
    ew_glyph g;
    if (ew_font_find(f, cp, &g)) {
        return g.adv;
    }
    if (missing != NULL) {
        (*missing)++;
    }
    return cp >= 0x2E80u ? (int)f->px : (int)f->px / 2;
}

/* ---- 斷行（和平台 hostnode/raster.py 的 wrap_lines 同一套規則；寬度用字距相加） */

typedef struct {
    ew_line *lines;
    unsigned cap, n;
    int width_max;
    unsigned missing;
} lay;

static void emit(lay *l, size_t start, size_t end, int w)
{
    if (l->lines != NULL && l->n < l->cap) {
        l->lines[l->n].start = (uint32_t)start;
        l->lines[l->n].len = (uint32_t)(end - start);
        l->lines[l->n].width = w;
    }
    l->n++;
    if (w > l->width_max) {
        l->width_max = w;
    }
}

static void layout_run(const ew_font *f, const uint8_t *s, size_t len, int max_width, lay *l)
{
    size_t p = 0;
    size_t cur_start = 0, cur_end = 0;     /* 目前這一行（位元組範圍） */
    int cur_w = 0;
    unsigned cur_chars = 0;
    long sp = -1;                          /* 目前這行最後一個「不在行首」的空白的位置；沒有＝-1 */
    int w_before_sp = 0, w_thru_sp = 0;    /* 到那個空白之前、到那個空白（含）為止的寬度 */

    for (;;) {
        uint32_t cp = 0;
        unsigned used = 0;
        const int at_end = p >= len;
        if (!at_end) {
            used = utf8_next(s + p, len - p, &cp);
        }
        if (at_end || cp == '\n') {         /* 段落結束：目前這行一定要收（空段落也是一行） */
            emit(l, cur_start, cur_end, cur_w);
            if (at_end) {
                return;
            }
            p += used;
            cur_start = cur_end = p;
            cur_w = 0;
            cur_chars = 0;
            sp = -1;
            continue;
        }
        const int a = advance_of(f, cp, &l->missing);
        if (cur_chars == 0u || cur_w + a <= max_width) {
            /* 放得下（或這一行還是空的：再寬也要放一個） */
        } else if (sp >= 0 && cp != ' ') {
            emit(l, cur_start, (size_t)sp, w_before_sp);
            cur_start = (size_t)sp + 1u;
            cur_w -= w_thru_sp;
            cur_chars = 0;
            for (size_t q = cur_start; q < p;) {   /* 剩下的字數（至少要知道是不是空的） */
                uint32_t c2;
                q += utf8_next(s + q, p - q, &c2);
                cur_chars++;
            }
            sp = -1;
        } else {
            emit(l, cur_start, cur_end, cur_w);
            cur_chars = 0;
            cur_w = 0;
            sp = -1;
            if (cp == ' ') {                  /* 放不下的空白就地丟掉（lstrip） */
                cur_start = cur_end = p + used;
                p += used;
                continue;
            }
            cur_start = p;
        }
        if (cp == ' ' && cur_chars > 0u) {
            sp = (long)p;
            w_before_sp = cur_w;
            w_thru_sp = cur_w + a;
        } else if (cp == ' ') {
            sp = -1;
        }
        cur_w += a;
        cur_chars++;
        p += used;
        cur_end = p;
    }
}

int ew_text_measure(const ew_font *f, const char *utf8, size_t len, int max_width, ew_text_layout *out)
{
    if (f == NULL || out == NULL || (utf8 == NULL && len > 0u)) {
        return EW_FONT_E_ARG;
    }
    lay l = {out->lines, out->lines != NULL ? out->cap : 0u, 0, 0, 0};
    layout_run(f, (const uint8_t *)(utf8 != NULL ? utf8 : ""), len, max_width, &l);
    out->n = l.n;
    out->width = l.width_max;
    out->height = (int)(l.n * ew_font_line_height(f));
    out->missing = l.missing;
    return EW_FONT_OK;
}

/* ---- 點陣化 */

typedef struct {
    uint8_t *bits;
    int w, h, stride;
} canvas;

static void put_px(canvas *c, int x, int y)
{
    if (x >= 0 && x < c->w && y >= 0 && y < c->h) {
        c->bits[(size_t)y * (size_t)c->stride + (size_t)(x >> 3)] |= (uint8_t)(0x80u >> (x & 7));
    }
}

static void blit(canvas *c, const ew_font *f, const ew_glyph *g, int x0, int y0)
{
    const uint32_t stride = row_bits(f, g->w);
    for (int y = 0; y < g->h; y++) {
        for (int x = 0; x < g->w; x++) {
            const uint32_t b = (uint32_t)y * stride + (uint32_t)x;
            if (g->bits[b >> 3] & (0x80u >> (b & 7u))) {
                put_px(c, x0 + x, y0 + y);
            }
        }
    }
}

/* 缺字：空心方框，左右各留 1 px，底在基線上、高約 3/4 字級。 */
static void draw_box(canvas *c, const ew_font *f, int x, int line_y, int adv)
{
    const int x0 = x + 1, x1 = x + adv - 2;
    const int y1 = line_y + (int)f->ascent - 1;
    const int y0 = y1 - ((int)f->px * 3) / 4;
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    for (int i = x0; i <= x1; i++) {
        put_px(c, i, y0);
        put_px(c, i, y1);
    }
    for (int j = y0; j <= y1; j++) {
        put_px(c, x0, j);
        put_px(c, x1, j);
    }
}

#define RENDER_LINES 64u   /* 一次最多排幾行（堆疊上的暫存；多的行不畫，但 h 照實回報前會先檢查 cap） */

int ew_text_render(const ew_font *f, const char *utf8, size_t len, int max_width, uint8_t *bits, size_t cap, int *w, int *h, int *missing)
{
    ew_line lines[RENDER_LINES];
    ew_text_layout lay_out = {lines, RENDER_LINES, 0, 0, 0, 0};
    if (f == NULL || w == NULL || h == NULL || (bits == NULL && cap > 0u)) {
        return EW_FONT_E_ARG;
    }
    int rc = ew_text_measure(f, utf8, len, max_width, &lay_out);
    if (rc != EW_FONT_OK) {
        return rc;
    }
    if (lay_out.n > RENDER_LINES) {
        return EW_FONT_E_TOO_LARGE;
    }
    const int stride = (lay_out.width + 7) / 8;
    const size_t need = (size_t)stride * (size_t)lay_out.height;
    *w = lay_out.width;
    *h = lay_out.height;
    if (missing != NULL) {
        *missing = (int)lay_out.missing;
    }
    if (need > cap) {
        return EW_FONT_E_TOO_LARGE;
    }
    memset(bits, 0, need);
    canvas c = {bits, lay_out.width, lay_out.height, stride};
    const unsigned lh = ew_font_line_height(f);
    for (unsigned li = 0; li < lay_out.n; li++) {
        const uint8_t *s = (const uint8_t *)utf8 + lines[li].start;
        const size_t n = lines[li].len;
        const int line_y = (int)(li * lh);
        int pen = 0;
        for (size_t p = 0; p < n;) {
            uint32_t cp;
            ew_glyph g;
            p += utf8_next(s + p, n - p, &cp);
            if (ew_font_find(f, cp, &g)) {
                if (g.bits != NULL) {
                    blit(&c, f, &g, pen + g.x_off, line_y + g.y_off);
                }
                pen += g.adv;
            } else {
                const int a = advance_of(f, cp, NULL);
                draw_box(&c, f, pen, line_y, a);
                pen += a;
            }
        }
    }
    return EW_FONT_OK;
}
