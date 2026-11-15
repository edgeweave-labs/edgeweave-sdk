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

_Static_assert(WEAVE_ELEM__COUNT == 4, "元素種類變了：validate／render 要一起改");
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
        "mask_size_mismatch", "fb_too_small",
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
    if (palette_index(spec, e->color) < 0) {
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
} canvas;

static void put(canvas *c, int64_t x, int64_t y, uint8_t v)
{
    if (x >= 0 && y >= 0 && x < c->w && y < c->h) {
        c->fb[(size_t)y * (size_t)c->w + (size_t)x] = v;
    }
}

static void fill_rect(canvas *c, int64_t x, int64_t y, int64_t w, int64_t h, uint8_t v)
{
    int64_t i, j;
    for (j = 0; j < h; ++j) {
        for (i = 0; i < w; ++i) {
            put(c, x + i, y + j, v);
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
    int32_t gy, gx;

    while (i < e->text_len) {
        const uint8_t *g;
        used = utf8_next((const uint8_t *)e->text + i, e->text_len - i, &cp);
        i += used;
        g = t->glyphs + (size_t)(cp - GLYPH_FIRST) * t->glyph_bytes;
        for (gy = 0; gy < t->cell_h; ++gy) {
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
    int64_t stride = mask_stride(e->w);
    int32_t y, x;
    for (y = 0; y < e->h; ++y) {
        for (x = 0; x < e->w; ++x) {
            if (e->bits[y * stride + x / 8] & (0x80u >> (x % 8))) {
                put(c, (int64_t)e->x + x, (int64_t)e->y + y, v);
            }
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
    int64_t err = dx + dy, e2;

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
    canvas c;
    uint32_t i, p;

    if (st.code != WEAVE_OK) {
        return st;
    }
    if (fb == NULL || fb_size < (size_t)spec->width * (size_t)spec->height) {
        return status(WEAVE_E_FB_TOO_SMALL, -1);
    }
    c.fb = fb;
    c.w = spec->width;
    c.h = spec->height;
    memset(fb, (int)palette_index(spec, scene->background), (size_t)spec->width * (size_t)spec->height);

    for (i = 0; i < scene->count; ++i) {
        const weave_element *e = &scene->elements[i];
        uint8_t v = (uint8_t)palette_index(spec, e->color);
        switch (e->kind) {
        case WEAVE_ELEM_TEXT:
            draw_text(&c, e, v);
            break;
        case WEAVE_ELEM_RECT:
            if (e->filled) {
                fill_rect(&c, e->x, e->y, e->w, e->h, v);
            } else {
                fill_rect(&c, e->x, e->y, e->w, 1, v);
                fill_rect(&c, e->x, (int64_t)e->y + e->h - 1, e->w, 1, v);
                fill_rect(&c, e->x, e->y, 1, e->h, v);
                fill_rect(&c, (int64_t)e->x + e->w - 1, e->y, 1, e->h, v);
            }
            break;
        case WEAVE_ELEM_POLYLINE:
            for (p = 0; p + 3u < e->point_ints; p += 2u) {
                draw_line(&c, e->points[p], e->points[p + 1], e->points[p + 2], e->points[p + 3], e->stroke, v);
            }
            break;
        default:
            draw_mask(&c, e, v);
            break;
        }
    }
    return status(WEAVE_OK, -1);
}
