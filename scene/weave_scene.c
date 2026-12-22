#include "weave_scene.h"
#include "weave_contract.h" /* 由契約產生：WEAVE_ELEM_*（元素種類的編號） */

#include <string.h>

/* ---- 字級度量表：validate 和 render 共用這一份 ------------------------------ */

extern const uint8_t weave_font_small[95][12];
extern const uint8_t weave_font_medium[95][48];
extern const uint8_t weave_font_large[95][192];

typedef struct {
    const char *name;
    int32_t cell_w, cell_h;
    const uint8_t *glyphs;       /* 95 個字，每個 stride*cell_h bytes */
    size_t glyph_bytes;
} tier_def;

_Static_assert(WEAVE_ELEM__COUNT == 5, "元素種類變了：validate／render 要一起改");
_Static_assert(WEAVE_TIER__COUNT == 3, "字級變了：度量表要一起改");

static const tier_def TIERS[] = {
    {"small",  7, 12, &weave_font_small[0][0],  sizeof(weave_font_small[0])},
    {"medium", 14, 24, &weave_font_medium[0][0], sizeof(weave_font_medium[0])},
    {"large",  28, 48, &weave_font_large[0][0],  sizeof(weave_font_large[0])},
};
#define TIER_COUNT (sizeof(TIERS) / sizeof(TIERS[0]))
#define GLYPH_FIRST 0x20u
#define GLYPH_LAST 0x7Eu

static const tier_def *find_tier(const char *name)
{
    size_t i;
    if (name == NULL) {
        return NULL;
    }
    for (i = 0; i < TIER_COUNT; ++i) {
        if (strcmp(TIERS[i].name, name) == 0) {
            return &TIERS[i];
        }
    }
    return NULL;
}

int weave_tier_metrics(const char *tier, int32_t *cell_w, int32_t *cell_h)
{
    const tier_def *t = find_tier(tier);
    if (t == NULL) {
        return 0;
    }
    if (cell_w != NULL) {
        *cell_w = t->cell_w;
    }
    if (cell_h != NULL) {
        *cell_h = t->cell_h;
    }
    return 1;
}

int weave_glyph_supported(const char *tier, uint32_t cp)
{
    return find_tier(tier) != NULL && cp >= GLYPH_FIRST && cp <= GLYPH_LAST;
}

const char *weave_code_name(int32_t code)
{
    static const char *const names[WEAVE_E_COUNT] = {
        "ok", "bad_spec", "too_many_elements", "bad_background", "unknown_kind", "missing_field",
        "unknown_color", "unknown_tier", "bad_utf8", "glyph_missing", "non_positive_size",
        "out_of_bounds", "too_few_points", "too_many_points", "bad_stroke", "mask_too_large",
        "mask_size_mismatch", "fb_too_small", "bad_radius", "image_unsupported", "bad_bpp",
        "image_too_large", "image_size_mismatch", "bad_pixel_index",
    };
    if (code < 0 || code >= WEAVE_E_COUNT) {
        return "unknown";
    }
    return names[code];
}

/* ---- 小工具 --------------------------------------------------------------- */

static weave_status status(weave_code code, int32_t element)
{
    weave_status s;
    s.code = code;
    s.element = element;
    return s;
}

/* 回傳 palette 索引，找不到 -1。 */
static int32_t palette_index(const weave_spec *spec, const char *name)
{
    uint32_t i;
    if (name == NULL) {
        return -1;
    }
    for (i = 0; i < spec->palette_count; ++i) {
        if (spec->palette[i] != NULL && strcmp(spec->palette[i], name) == 0) {
            return (int32_t)i;
        }
    }
    return -1;
}

static int tier_allowed(const weave_spec *spec, const char *name)
{
    uint32_t i;
    if (name == NULL || find_tier(name) == NULL) {
        return 0;
    }
    for (i = 0; i < spec->tier_count; ++i) {
        if (spec->tiers[i] != NULL && strcmp(spec->tiers[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

/* 解一個 UTF-8 碼點。成功回傳消耗的 bytes，失敗 0（含過長編碼、代理區、超出範圍）。 */
static size_t utf8_next(const uint8_t *s, size_t n, uint32_t *cp)
{
    uint8_t b0;
    if (n == 0) {
        return 0;
    }
    b0 = s[0];
    if (b0 < 0x80u) {
        *cp = b0;
        return 1;
    }
    if (b0 >= 0xC2u && b0 <= 0xDFu && n >= 2 && (s[1] & 0xC0u) == 0x80u) {
        *cp = ((uint32_t)(b0 & 0x1Fu) << 6) | (s[1] & 0x3Fu);
        return 2;
    }
    if (b0 >= 0xE0u && b0 <= 0xEFu && n >= 3 && (s[1] & 0xC0u) == 0x80u && (s[2] & 0xC0u) == 0x80u) {
        uint32_t c = ((uint32_t)(b0 & 0x0Fu) << 12) | ((uint32_t)(s[1] & 0x3Fu) << 6) | (s[2] & 0x3Fu);
        if (c < 0x800u || (c >= 0xD800u && c <= 0xDFFFu)) {
            return 0;
        }
        *cp = c;
        return 3;
    }
    if (b0 >= 0xF0u && b0 <= 0xF4u && n >= 4 && (s[1] & 0xC0u) == 0x80u && (s[2] & 0xC0u) == 0x80u &&
        (s[3] & 0xC0u) == 0x80u) {
        uint32_t c = ((uint32_t)(b0 & 0x07u) << 18) | ((uint32_t)(s[1] & 0x3Fu) << 12) |
                     ((uint32_t)(s[2] & 0x3Fu) << 6) | (s[3] & 0x3Fu);
        if (c < 0x10000u || c > 0x10FFFFu) {
            return 0;
        }
        *cp = c;
        return 4;
    }
    return 0;
}

static int64_t mask_stride(int64_t w)
{
    return (w + 7) / 8;
}

static int64_t image_stride(int64_t w, int64_t bpp)
{
    return (w * bpp + 7) / 8;
}

/* image 第 (x, y) 個像素的 palette 索引（bits 長度已由 validate 檢查過）。 */
static uint32_t image_pixel(const weave_element *e, int64_t x, int64_t y)
{
    int64_t bit = x * e->bpp;
    uint8_t byte = e->bits[y * image_stride(e->w, e->bpp) + bit / 8];
    return (uint32_t)((byte >> (8 - e->bpp - (int)(bit % 8))) & ((1u << e->bpp) - 1u));
}

/* ---- validate -------------------------------------------------------------- */

static int in_bounds(const weave_spec *spec, int64_t x, int64_t y, int64_t w, int64_t h)
{
    return x >= 0 && y >= 0 && w > 0 && h > 0 && x + w <= spec->width && y + h <= spec->height;
}

static weave_status validate_element(const weave_spec *spec, const weave_element *e, int32_t idx)
{
    size_t i, n;
    uint32_t cp;
    size_t used;
    const tier_def *tier;
    int64_t tw;

    if (e->kind >= WEAVE_ELEM__COUNT) {
        return status(WEAVE_E_UNKNOWN_KIND, idx);
    }
    if (e->kind != WEAVE_ELEM_IMAGE && palette_index(spec, e->color) < 0) {   /* image 的顏色來自像素索引，不用 color */
        return status(WEAVE_E_UNKNOWN_COLOR, idx);
    }

    switch (e->kind) {
    case WEAVE_ELEM_TEXT:
        if ((e->has & (WEAVE_HAS_X | WEAVE_HAS_Y)) != (WEAVE_HAS_X | WEAVE_HAS_Y) || e->tier == NULL ||
            (e->text == NULL && e->text_len != 0u)) {
            return status(WEAVE_E_MISSING_FIELD, idx);
        }
        if (!tier_allowed(spec, e->tier)) {
            return status(WEAVE_E_UNKNOWN_TIER, idx);
        }
        tier = find_tier(e->tier);
        n = 0;
        for (i = 0; i < e->text_len;) {
            used = utf8_next((const uint8_t *)e->text + i, e->text_len - i, &cp);
            if (used == 0) {
                return status(WEAVE_E_BAD_UTF8, idx);
            }
            if (!weave_glyph_supported(tier->name, cp)) {
                return status(WEAVE_E_GLYPH_MISSING, idx);
            }
            i += used;
            ++n;
        }
        if (n == 0) {
            return status(WEAVE_E_NON_POSITIVE_SIZE, idx);
        }
        tw = (int64_t)n * tier->cell_w;
        if (!in_bounds(spec, e->x, e->y, tw, tier->cell_h)) {
            return status(WEAVE_E_OUT_OF_BOUNDS, idx);
        }
        return status(WEAVE_OK, idx);

    case WEAVE_ELEM_RECT:
        if ((e->has & (WEAVE_HAS_X | WEAVE_HAS_Y | WEAVE_HAS_W | WEAVE_HAS_H)) !=
            (WEAVE_HAS_X | WEAVE_HAS_Y | WEAVE_HAS_W | WEAVE_HAS_H)) {
            return status(WEAVE_E_MISSING_FIELD, idx);
        }
        if (e->w <= 0 || e->h <= 0) {
            return status(WEAVE_E_NON_POSITIVE_SIZE, idx);
        }
        if (!in_bounds(spec, e->x, e->y, e->w, e->h)) {
            return status(WEAVE_E_OUT_OF_BOUNDS, idx);
        }
        if ((e->has & WEAVE_HAS_RADIUS) != 0u &&
            (e->radius < 0 || e->radius > WEAVE_MAX_RADIUS || (int64_t)e->radius * 2 > (e->w < e->h ? e->w : e->h))) {
            return status(WEAVE_E_BAD_RADIUS, idx);
        }
        return status(WEAVE_OK, idx);

    case WEAVE_ELEM_POLYLINE: { /* 畫筆是 stroke×stroke 的方塊，點是它的左上角 */
        if ((e->has & WEAVE_HAS_STROKE) == 0u || e->points == NULL) {
            return status(WEAVE_E_MISSING_FIELD, idx);
        }
        if (e->stroke < 1 || e->stroke > WEAVE_MAX_STROKE) {
            return status(WEAVE_E_BAD_STROKE, idx);
        }
        if (e->point_ints > WEAVE_MAX_POINT_INTS) {
            return status(WEAVE_E_TOO_MANY_POINTS, idx);
        }
        if (e->point_ints < 4u || (e->point_ints & 1u) != 0u) {
            return status(WEAVE_E_TOO_FEW_POINTS, idx);
        }
        for (i = 0; i < e->point_ints; i += 2) {
            if (!in_bounds(spec, e->points[i], e->points[i + 1], e->stroke, e->stroke)) {
                return status(WEAVE_E_OUT_OF_BOUNDS, idx);
            }
        }
        return status(WEAVE_OK, idx);
    }

    case WEAVE_ELEM_IMAGE: {
        int64_t need, x, y;
        if ((e->has & (WEAVE_HAS_X | WEAVE_HAS_Y | WEAVE_HAS_W | WEAVE_HAS_H | WEAVE_HAS_BPP)) !=
                (WEAVE_HAS_X | WEAVE_HAS_Y | WEAVE_HAS_W | WEAVE_HAS_H | WEAVE_HAS_BPP) ||
            (e->bits == NULL && e->bits_len != 0u)) {
            return status(WEAVE_E_MISSING_FIELD, idx);
        }
        if (spec->max_image_bytes == 0u) {
            return status(WEAVE_E_IMAGE_UNSUPPORTED, idx);
        }
        if (e->bpp != 1 && e->bpp != 2 && e->bpp != 4) {
            return status(WEAVE_E_BAD_BPP, idx);
        }
        if (e->w <= 0 || e->h <= 0) {
            return status(WEAVE_E_NON_POSITIVE_SIZE, idx);
        }
        /* 信任檢查先於邊界檢查：它們限制 render 會讀多少外部記憶體 */
        need = image_stride(e->w, e->bpp) * (int64_t)e->h;
        if (need > (int64_t)spec->max_image_bytes || (int64_t)e->bits_len > (int64_t)spec->max_image_bytes) {
            return status(WEAVE_E_IMAGE_TOO_LARGE, idx);
        }
        if ((int64_t)e->bits_len != need) {
            return status(WEAVE_E_IMAGE_SIZE_MISMATCH, idx);
        }
        if (!in_bounds(spec, e->x, e->y, e->w, e->h)) {
            return status(WEAVE_E_OUT_OF_BOUNDS, idx);
        }
        for (y = 0; y < e->h; ++y) {
            for (x = 0; x < e->w; ++x) {
                if (image_pixel(e, x, y) >= spec->palette_count) {
                    return status(WEAVE_E_BAD_PIXEL_INDEX, idx);
                }
            }
        }
        return status(WEAVE_OK, idx);
    }

    default: { /* WEAVE_ELEM_MASK */
        int64_t need;
        if ((e->has & (WEAVE_HAS_X | WEAVE_HAS_Y | WEAVE_HAS_W | WEAVE_HAS_H)) !=
                (WEAVE_HAS_X | WEAVE_HAS_Y | WEAVE_HAS_W | WEAVE_HAS_H) ||
            (e->bits == NULL && e->bits_len != 0u)) {
            return status(WEAVE_E_MISSING_FIELD, idx);
        }
        if (e->w <= 0 || e->h <= 0) {
            return status(WEAVE_E_NON_POSITIVE_SIZE, idx);
        }
        /* 信任檢查先於邊界檢查：它們限制 render 會讀多少外部記憶體 */
        need = mask_stride(e->w) * (int64_t)e->h;
        if (need > (int64_t)spec->max_mask_bytes || (int64_t)e->bits_len > (int64_t)spec->max_mask_bytes) {
            return status(WEAVE_E_MASK_TOO_LARGE, idx);
        }
        if ((int64_t)e->bits_len != need) {
            return status(WEAVE_E_MASK_SIZE_MISMATCH, idx);
        }
        if (!in_bounds(spec, e->x, e->y, e->w, e->h)) {
            return status(WEAVE_E_OUT_OF_BOUNDS, idx);
        }
        return status(WEAVE_OK, idx);
    }
    }
}

weave_status weave_validate(const weave_spec *spec, const weave_scene *scene)
{
    uint32_t i;
    weave_status st;

    if (spec == NULL || scene == NULL || spec->width <= 0 || spec->height <= 0 || spec->palette == NULL ||
        spec->palette_count == 0u || spec->palette_count > 255u || spec->width > 4096 || spec->height > 4096) {
        return status(WEAVE_E_BAD_SPEC, -1);
    }
    if (palette_index(spec, scene->background) < 0) {
        return status(WEAVE_E_BAD_BACKGROUND, -1);
    }
    if (scene->count > spec->max_elements) {
        return status(WEAVE_E_TOO_MANY_ELEMENTS, -1);
    }
    if (scene->count != 0u && scene->elements == NULL) {
        return status(WEAVE_E_MISSING_FIELD, -1);
    }
    for (i = 0; i < scene->count; ++i) {
        st = validate_element(spec, &scene->elements[i], (int32_t)i);
        if (st.code != WEAVE_OK) {
            return st;
        }
    }
    return status(WEAVE_OK, -1);
}

/* ---- render ---------------------------------------------------------------- */

typedef struct {
    uint8_t *fb;
    int32_t w, h;
    int32_t ox, oy;              /* 場景座標到畫布座標的位移（輪廓模式留邊用；一般渲染是 0） */
} canvas;

static void put(canvas *c, int64_t x, int64_t y, uint8_t v)
{
    x += c->ox;
    y += c->oy;
    if (x >= 0 && y >= 0 && x < c->w && y < c->h) {
        c->fb[(size_t)y * (size_t)c->w + (size_t)x] = v;
    }
}

/* Which rows of a shape at y, h rows high, are on the canvas: *from up to (not including) the value returned. A canvas can be a slice of the picture (weave_render_rows): without this every slice
 * would walk every pixel of every element. */
static int64_t rows_on(const canvas *c, int64_t y, int64_t h, int64_t *from)
{
    const int64_t top = y + c->oy;

    *from = top < 0 ? -top : 0;
    return h < c->h - top ? h : c->h - top;
}

static void fill_rect(canvas *c, int64_t x, int64_t y, int64_t w, int64_t h, uint8_t v)
{
    int64_t i, j;
    const int64_t end = rows_on(c, y, h, &j);
    for (; j < end; ++j) {
        for (i = 0; i < w; ++i) {
            put(c, x + i, y + j, v);
        }
    }
}

/* 圓角矩形的「這格在不在形狀裡」：(i, j) 是矩形內的相對座標。四個角各是一個整數四分之一圓，
 * 圓心離兩邊各 r、半徑 r-½（用 2 倍座標算，全是整數）；不反鋸齒，只用調色盤色。r=0 就是直角矩形。 */
static int in_rounded(int64_t i, int64_t j, int64_t w, int64_t h, int64_t r)
{
    int64_t ex, ey, lim;

    if (r <= 0) {
        return 1;
    }
    ex = i < r ? 2 * i + 1 - 2 * r : (i >= w - r ? 2 * i + 1 - 2 * (w - r) : 0);
    ey = j < r ? 2 * j + 1 - 2 * r : (j >= h - r ? 2 * j + 1 - 2 * (h - r) : 0);
    if (ex == 0 || ey == 0) {
        return 1;                    /* 不在角落的區塊 */
    }
    lim = 2 * r - 1;
    return ex * ex + ey * ey <= lim * lim;
}

/* rect：filled＝整塊；否則 1 px 外框（圓角時＝外形減掉內縮 1 px、半徑少 1 的外形，厚度恆為 1）。 */
static void draw_rect(canvas *c, const weave_element *e, uint8_t v)
{
    int64_t r = (e->has & WEAVE_HAS_RADIUS) != 0u ? e->radius : 0;
    int64_t i, j, end;

    if (r == 0) {                    /* 沒有圓角：維持原本的畫法，舊場景逐像素不變 */
        if (e->filled) {
            fill_rect(c, e->x, e->y, e->w, e->h, v);
        } else {
            fill_rect(c, e->x, e->y, e->w, 1, v);
            fill_rect(c, e->x, (int64_t)e->y + e->h - 1, e->w, 1, v);
            fill_rect(c, e->x, e->y, 1, e->h, v);
            fill_rect(c, (int64_t)e->x + e->w - 1, e->y, 1, e->h, v);
        }
        return;
    }
    end = rows_on(c, e->y, e->h, &j);
    for (; j < end; ++j) {
        for (i = 0; i < e->w; ++i) {
            if (!in_rounded(i, j, e->w, e->h, r)) {
                continue;
            }
            if (!e->filled && i >= 1 && i <= (int64_t)e->w - 2 && j >= 1 && j <= (int64_t)e->h - 2 &&
                in_rounded(i - 1, j - 1, (int64_t)e->w - 2, (int64_t)e->h - 2, r - 1)) {
                continue;            /* 內縮的形狀裡面：外框不塗 */
            }
            put(c, (int64_t)e->x + i, (int64_t)e->y + j, v);
        }
    }
}

static void draw_text(canvas *c, const weave_element *e, uint8_t v)
{
    const tier_def *t = find_tier(e->tier);
    int64_t pen = e->x;
    size_t i = 0;
    uint32_t cp;
    size_t used;
    int32_t stride = (t->cell_w + 7) / 8;
    int64_t from, gy;
    int32_t gx;
    const int64_t end = rows_on(c, e->y, t->cell_h, &from);

    while (i < e->text_len) {
        const uint8_t *g;
        used = utf8_next((const uint8_t *)e->text + i, e->text_len - i, &cp);
        i += used;
        g = t->glyphs + (size_t)(cp - GLYPH_FIRST) * t->glyph_bytes;
        for (gy = from; gy < end; ++gy) {
            for (gx = 0; gx < t->cell_w; ++gx) {
                if (g[gy * stride + gx / 8] & (0x80u >> (gx % 8))) {
                    put(c, pen + gx, e->y + gy, v);
                }
            }
        }
        pen += t->cell_w;
    }
}

static void draw_mask(canvas *c, const weave_element *e, uint8_t v)
{
    int64_t stride = mask_stride(e->w), y;
    int32_t x;
    const int64_t end = rows_on(c, e->y, e->h, &y);
    for (; y < end; ++y) {
        for (x = 0; x < e->w; ++x) {
            if (e->bits[y * stride + x / 8] & (0x80u >> (x % 8))) {
                put(c, (int64_t)e->x + x, (int64_t)e->y + y, v);
            }
        }
    }
}

/* image：整塊蓋掉底下的內容；像素值就是 palette 索引（validate 已檢查過索引在範圍內）。 */
static void draw_image(canvas *c, const weave_element *e)
{
    int64_t y;
    int32_t x;
    const int64_t end = rows_on(c, e->y, e->h, &y);
    for (; y < end; ++y) {
        for (x = 0; x < e->w; ++x) {
            put(c, (int64_t)e->x + x, (int64_t)e->y + y, (uint8_t)image_pixel(e, x, (int32_t)y));
        }
    }
}

static int64_t iabs64(int64_t a)
{
    return a < 0 ? -a : a;
}

static void stamp(canvas *c, int64_t x, int64_t y, int32_t s, uint8_t v)
{
    fill_rect(c, x, y, s, s, v);
}

static void draw_line(canvas *c, int64_t x0, int64_t y0, int64_t x1, int64_t y1, int32_t s, uint8_t v)
{
    int64_t dx = iabs64(x1 - x0), dy = -iabs64(y1 - y0);
    int64_t sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1;
    int64_t err = dx + dy, e2, from;
    const int64_t top = y0 < y1 ? y0 : y1;

    if (rows_on(c, top, iabs64(y1 - y0) + s, &from) <= from) {
        return;                      /* no row of it is on the canvas */
    }
    for (;;) {
        stamp(c, x0, y0, s, v);
        if (x0 == x1 && y0 == y1) {
            break;
        }
        e2 = 2 * err;
        if (e2 >= dy) {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y0 += sy;
        }
    }
}

weave_status weave_render(const weave_spec *spec, const weave_scene *scene, uint8_t *fb, size_t fb_size)
{
    weave_status st = weave_validate(spec, scene);

    return st.code != WEAVE_OK ? st : weave_render_rows(spec, scene, 0, spec->height, fb, fb_size);
}

weave_status weave_render_rows(const weave_spec *spec, const weave_scene *scene, int32_t y0, int32_t rows, uint8_t *fb, size_t fb_size)
{
    canvas c;
    uint32_t i, p;

    if (y0 < 0 || rows <= 0 || y0 > spec->height - rows) {
        return status(WEAVE_E_BAD_SPEC, -1);
    }
    if (fb == NULL || fb_size < (size_t)spec->width * (size_t)rows) {
        return status(WEAVE_E_FB_TOO_SMALL, -1);
    }
    c.fb = fb;
    c.w = spec->width;
    c.h = rows;
    c.ox = 0;
    c.oy = -y0;
    memset(fb, (int)palette_index(spec, scene->background), (size_t)spec->width * (size_t)rows);

    for (i = 0; i < scene->count; ++i) {
        const weave_element *e = &scene->elements[i];
        uint8_t v = e->kind == WEAVE_ELEM_IMAGE ? 0u : (uint8_t)palette_index(spec, e->color);
        switch (e->kind) {
        case WEAVE_ELEM_TEXT:
            draw_text(&c, e, v);
            break;
        case WEAVE_ELEM_RECT:
            draw_rect(&c, e, v);
            break;
        case WEAVE_ELEM_POLYLINE:
            for (p = 0; p + 3u < e->point_ints; p += 2u) {
                draw_line(&c, e->points[p], e->points[p + 1], e->points[p + 2], e->points[p + 3], e->stroke, v);
            }
            break;
        case WEAVE_ELEM_IMAGE:
            draw_image(&c, e);
            break;
        default:
            draw_mask(&c, e, v);
            break;
        }
    }
    return status(WEAVE_OK, -1);
}

/* ---- 輪廓模式：不經 validate 的閘門，把場景的每個元素畫成框 ---------------------- */

static int32_t sat32(int64_t v)
{
    return v > INT32_MAX ? INT32_MAX : (v < INT32_MIN ? INT32_MIN : (int32_t)v);
}

/* 元素占的矩形（場景座標，可能超出螢幕）。欄位缺到畫不出框時回傳 0。 */
static int element_box(const weave_element *e, int64_t *bx, int64_t *by, int64_t *bw, int64_t *bh)
{
    size_t i, n;
    uint32_t cp;
    size_t used;
    const tier_def *tier;

    if (e->kind >= WEAVE_ELEM__COUNT) {
        return 0;
    }
    switch (e->kind) {
    case WEAVE_ELEM_TEXT:
        tier = find_tier(e->tier);
        if (tier == NULL || (e->has & (WEAVE_HAS_X | WEAVE_HAS_Y)) != (WEAVE_HAS_X | WEAVE_HAS_Y) ||
            (e->text == NULL && e->text_len != 0u)) {
            return 0;
        }
        n = 0;
        for (i = 0; i < e->text_len; ++n) {
            used = utf8_next((const uint8_t *)e->text + i, e->text_len - i, &cp);
            i += used == 0 ? 1 : used;       /* 壞掉的 UTF-8 每個 byte 算一格，框仍然畫得出來 */
        }
        *bx = e->x;
        *by = e->y;
        *bw = (int64_t)(n == 0 ? 1 : n) * tier->cell_w;
        *bh = tier->cell_h;
        return 1;
    case WEAVE_ELEM_RECT:
    case WEAVE_ELEM_MASK:
    case WEAVE_ELEM_IMAGE:
        if ((e->has & (WEAVE_HAS_X | WEAVE_HAS_Y | WEAVE_HAS_W | WEAVE_HAS_H)) !=
                (WEAVE_HAS_X | WEAVE_HAS_Y | WEAVE_HAS_W | WEAVE_HAS_H) || e->w <= 0 || e->h <= 0) {
            return 0;
        }
        *bx = e->x;
        *by = e->y;
        *bw = e->w;
        *bh = e->h;
        return 1;
    default: { /* polyline */
        int64_t x0, y0, x1, y1, s;
        if (e->points == NULL || e->point_ints < 2u) {
            return 0;
        }
        s = (e->has & WEAVE_HAS_STROKE) && e->stroke >= 1 ? (e->stroke > WEAVE_MAX_STROKE ? WEAVE_MAX_STROKE : e->stroke) : 1;
        x0 = x1 = e->points[0];
        y0 = y1 = e->points[1];
        for (i = 0; i + 1u < e->point_ints && i < WEAVE_MAX_POINT_INTS; i += 2) {
            if (e->points[i] < x0) x0 = e->points[i];
            if (e->points[i] > x1) x1 = e->points[i];
            if (e->points[i + 1] < y0) y0 = e->points[i + 1];
            if (e->points[i + 1] > y1) y1 = e->points[i + 1];
        }
        *bx = x0;
        *by = y0;
        *bw = x1 - x0 + s;
        *bh = y1 - y0 + s;
        return 1;
    }
    }
}

uint32_t weave_element_boxes(const weave_spec *spec, const weave_scene *scene, weave_box *out, uint32_t cap)
{
    uint32_t i;
    if (spec == NULL || scene == NULL || scene->elements == NULL) {
        return 0;
    }
    for (i = 0; i < scene->count && i < cap; ++i) {
        const weave_element *e = &scene->elements[i];
        int64_t x = 0, y = 0, w = 0, h = 0;
        weave_box *b = &out[i];
        b->has_box = (uint8_t)element_box(e, &x, &y, &w, &h);
        b->x = sat32(x);
        b->y = sat32(y);
        b->w = sat32(w);
        b->h = sat32(h);
        b->code = validate_element(spec, e, (int32_t)i).code;
    }
    return scene->count;
}

/* 在畫布上畫一圈 thick 粗的框（場景座標；只碰得到畫布內的格子，框再大也不會多花時間）。 */
static void frame(canvas *c, int64_t x, int64_t y, int64_t w, int64_t h, int32_t thick, uint8_t v)
{
    int32_t t;
    int64_t i;
    int64_t lo_x = -(int64_t)c->ox, hi_x = (int64_t)c->w - c->ox;
    int64_t lo_y = -(int64_t)c->oy, hi_y = (int64_t)c->h - c->oy;
    for (t = 0; t < thick && t * 2 < w && t * 2 < h; ++t) {
        int64_t x0 = x + t, y0 = y + t, x1 = x + w - 1 - t, y1 = y + h - 1 - t;
        int64_t a = x0 < lo_x ? lo_x : x0, b = x1 > hi_x ? hi_x : x1;
        for (i = a; i <= b; ++i) {
            put(c, i, y0, v);
            put(c, i, y1, v);
        }
        a = y0 < lo_y ? lo_y : y0;
        b = y1 > hi_y ? hi_y : y1;
        for (i = a; i <= b; ++i) {
            put(c, x0, i, v);
            put(c, x1, i, v);
        }
    }
}

weave_status weave_render_outline(const weave_spec *spec, const weave_scene *scene, int32_t margin,
                                  uint8_t *fb, size_t fb_size)
{
    canvas c;
    int64_t cw, ch;
    uint32_t i, p;
    int64_t sy;

    if (spec == NULL || scene == NULL || spec->width <= 0 || spec->height <= 0 || spec->width > 4096 ||
        spec->height > 4096 || margin < 0 || margin > 1024 || (scene->count != 0u && scene->elements == NULL)) {
        return status(WEAVE_E_BAD_SPEC, -1);
    }
    cw = (int64_t)spec->width + 2 * (int64_t)margin;
    ch = (int64_t)spec->height + 2 * (int64_t)margin;
    if (fb == NULL || fb_size < (size_t)(cw * ch)) {
        return status(WEAVE_E_FB_TOO_SMALL, -1);
    }
    c.fb = fb;
    c.w = (int32_t)cw;
    c.h = (int32_t)ch;
    c.ox = margin;
    c.oy = margin;
    memset(fb, WEAVE_OUTLINE_OUTSIDE, (size_t)(cw * ch));
    for (sy = 0; sy < spec->height; ++sy) {
        memset(fb + (size_t)(sy + margin) * (size_t)cw + (size_t)margin, WEAVE_OUTLINE_SCREEN, (size_t)spec->width);
    }
    /* 先畫「通過驗證」的元素的實際內容（淡色），再畫所有框；出錯的框最後畫，才不會被蓋住 */
    for (i = 0; i < scene->count; ++i) {
        const weave_element *e = &scene->elements[i];
        if (validate_element(spec, e, (int32_t)i).code != WEAVE_OK) {
            continue;
        }
        switch (e->kind) {
        case WEAVE_ELEM_TEXT:
            draw_text(&c, e, WEAVE_OUTLINE_GHOST);
            break;
        case WEAVE_ELEM_RECT:
            if (e->filled) {
                draw_rect(&c, e, WEAVE_OUTLINE_GHOST);
            }
            break;
        case WEAVE_ELEM_POLYLINE:
            for (p = 0; p + 3u < e->point_ints; p += 2u) {
                draw_line(&c, e->points[p], e->points[p + 1], e->points[p + 2], e->points[p + 3], e->stroke,
                          WEAVE_OUTLINE_GHOST);
            }
            break;
        case WEAVE_ELEM_IMAGE:
            fill_rect(&c, e->x, e->y, e->w, e->h, WEAVE_OUTLINE_GHOST);
            break;
        default:
            draw_mask(&c, e, WEAVE_OUTLINE_GHOST);
            break;
        }
    }
    frame(&c, 0, 0, spec->width, spec->height, 1, WEAVE_OUTLINE_SCREEN_EDGE);
    for (p = 0; p < 2u; ++p) {     /* 第一輪好的、第二輪壞的 */
        for (i = 0; i < scene->count; ++i) {
            const weave_element *e = &scene->elements[i];
            int64_t x, y, w, h;
            int bad = validate_element(spec, e, (int32_t)i).code != WEAVE_OK;
            if (bad != (p == 1u) || !element_box(e, &x, &y, &w, &h)) {
                continue;
            }
            frame(&c, x, y, w, h, bad ? 2 : 1, bad ? WEAVE_OUTLINE_BAD : WEAVE_OUTLINE_OK);
        }
    }
    return status(WEAVE_OK, -1);
}
