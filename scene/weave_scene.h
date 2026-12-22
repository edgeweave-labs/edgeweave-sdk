/* EdgeWeave 場景：型別、validate、render。
 *
 * 純函式、無全域可變狀態、不配置 heap（呼叫者給 framebuffer）。
 * 裝置（P3 起）與模擬器編同一份原始碼；Python 透過 ctypes 載入 libweave_scene.so。
 * 規則來源：contract/capabilities.toml 的 Scene／Element 與 display.scene 的 spec。
 */
#ifndef WEAVE_SCENE_H
#define WEAVE_SCENE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 元素種類。數值對應 build/gen/weave_contract.h 的 WEAVE_ELEM_*（ElementKind 列舉的順序）。 */
#define WEAVE_KIND_UNKNOWN 255

/* 元素的哪些整數欄位有提供（has 位元遮罩）。 */
#define WEAVE_HAS_X      0x01u
#define WEAVE_HAS_Y      0x02u
#define WEAVE_HAS_W      0x04u
#define WEAVE_HAS_H      0x08u
#define WEAVE_HAS_STROKE 0x10u
#define WEAVE_HAS_RADIUS 0x20u
#define WEAVE_HAS_BPP    0x40u

#define WEAVE_MAX_RADIUS 8          /* rect 圓角半徑上限（另外不能大於 min(w,h)/2） */

#define WEAVE_MAX_STROKE 16
#define WEAVE_MAX_POINT_INTS 1024   /* 折線最多 512 個點 */

typedef struct {
    uint8_t kind;                  /* WEAVE_ELEM_*；未知寫 WEAVE_KIND_UNKNOWN */
    uint8_t has;
    uint8_t filled;                /* rect */
    int32_t x, y, w, h;
    int32_t stroke;                /* polyline */
    int32_t radius;                /* rect：圓角半徑 0–WEAVE_MAX_RADIUS，有 WEAVE_HAS_RADIUS 才算數 */
    int32_t bpp;                   /* image：每像素位元數 1、2、4，有 WEAVE_HAS_BPP 才算數 */
    const char *color;             /* 色名，必須在 spec.palette 內 */
    const char *text;              /* text：UTF-8，不需 NUL 結尾 */
    uint32_t text_len;
    const char *tier;              /* text：字級名 */
    const int32_t *points;         /* polyline：x0,y0,x1,y1,... */
    uint32_t point_ints;           /* points 的整數個數（點數的兩倍） */
    const uint8_t *bits;           /* mask：1 bpp，每列補齊到整個位元組；image：bpp 位元的 palette 索引，列優先、高位在左，每列補齊到整個位元組 */
    uint32_t bits_len;
} weave_element;

typedef struct {
    const char *background;
    const weave_element *elements;
    uint32_t count;
} weave_scene;

/* display.scene 的 spec（只含渲染需要的欄位）。 */
typedef struct {
    int32_t width, height;
    const char *const *palette;    /* 色名；索引就是 framebuffer 的像素值 */
    uint32_t palette_count;
    const char *const *tiers;      /* spec.font_tiers */
    uint32_t tier_count;
    uint32_t max_elements;
    uint32_t max_mask_bytes;
    uint32_t max_image_bytes;      /* image 的 bits 長度上限；0＝這塊螢幕不收 image（場景含 image 就拒絕） */
} weave_spec;

typedef enum {
    WEAVE_OK = 0,
    WEAVE_E_BAD_SPEC,              /* spec 本身不合理（寬高非正、palette 空…） */
    WEAVE_E_TOO_MANY_ELEMENTS,
    WEAVE_E_BAD_BACKGROUND,        /* 背景不在 palette */
    WEAVE_E_UNKNOWN_KIND,
    WEAVE_E_MISSING_FIELD,         /* 該 kind 必要的欄位沒給 */
    WEAVE_E_UNKNOWN_COLOR,         /* 顏色不在 palette */
    WEAVE_E_UNKNOWN_TIER,          /* 字級不在 spec.font_tiers，或渲染器沒有它的度量表 */
    WEAVE_E_BAD_UTF8,
    WEAVE_E_GLYPH_MISSING,         /* 字符不在該字級的度量表內 */
    WEAVE_E_NON_POSITIVE_SIZE,
    WEAVE_E_OUT_OF_BOUNDS,
    WEAVE_E_TOO_FEW_POINTS,
    WEAVE_E_TOO_MANY_POINTS,
    WEAVE_E_BAD_STROKE,
    WEAVE_E_MASK_TOO_LARGE,
    WEAVE_E_MASK_SIZE_MISMATCH,
    WEAVE_E_FB_TOO_SMALL,
    WEAVE_E_BAD_RADIUS,            /* rect 的圓角半徑：負數、超過上限，或大於 min(w,h)/2 */
    WEAVE_E_IMAGE_UNSUPPORTED,     /* image：這塊螢幕沒宣告 max_image_bytes */
    WEAVE_E_BAD_BPP,               /* image：bpp 不是 1、2、4 */
    WEAVE_E_IMAGE_TOO_LARGE,       /* image：bits 超過 max_image_bytes */
    WEAVE_E_IMAGE_SIZE_MISMATCH,   /* image：bits 長度不是 ceil(w*bpp/8)*h */
    WEAVE_E_BAD_PIXEL_INDEX,       /* image：像素的索引超出 palette 長度 */
    WEAVE_E_COUNT
} weave_code;

typedef struct {
    int32_t code;                  /* weave_code */
    int32_t element;               /* 出錯的元素索引；整份場景層級的錯誤是 -1 */
} weave_status;

/* 渲染器的字級度量表（唯一一份；validate 與 render 都讀它）。找不到回傳 0。 */
int weave_tier_metrics(const char *tier, int32_t *cell_w, int32_t *cell_h);

/* 字符是否在該字級的度量表內（目前三個字級都是 U+0020–U+007E）。 */
int weave_glyph_supported(const char *tier, uint32_t codepoint);

/* 檢查整份場景。任何一項不過就回傳第一個違反的元素與原因，不裁切、不夾限。 */
weave_status weave_validate(const weave_spec *spec, const weave_scene *scene);

/* 先 validate，通過才畫。fb 每像素 1 byte（palette 索引），列優先，需要 width*height bytes。
 * validate 沒過時 fb 完全不動。 */
weave_status weave_render(const weave_spec *spec, const weave_scene *scene, uint8_t *fb, size_t fb_size);

/* The same picture, only rows y0 to y0+rows-1 of it, into fb (rows*width bytes): for a device that has no room for a whole framebuffer and draws and sends the picture in pieces.
 * The scene must have passed weave_validate: it is not checked again for every piece. */
weave_status weave_render_rows(const weave_spec *spec, const weave_scene *scene, int32_t y0, int32_t rows, uint8_t *fb, size_t fb_size);

const char *weave_code_name(int32_t code);

/* ---- 輪廓模式（除錯用）----------------------------------------------------------
 * 場景被拒絕時，把它「畫出來」讓人看出錯在哪：不經 validate 的閘門，每個元素畫成一個框，
 * 通過驗證的元素另外畫淡色的實際內容，出錯的元素用粗框標出。純函式、不配置 heap。 */

typedef struct {
    int32_t x, y, w, h;            /* 元素占的矩形（場景座標；超出螢幕時照實給出） */
    int32_t code;                  /* 這個元素單獨驗證的結果（weave_code；WEAVE_OK＝沒問題） */
    uint8_t has_box;               /* 欄位不夠、畫不出框時是 0 */
} weave_box;

/* 輪廓畫布每像素的值（不是 palette 索引）。 */
enum {
    WEAVE_OUTLINE_OUTSIDE = 0,     /* 螢幕外（留邊） */
    WEAVE_OUTLINE_SCREEN = 1,      /* 螢幕範圍內的底 */
    WEAVE_OUTLINE_SCREEN_EDGE = 2, /* 螢幕邊界 */
    WEAVE_OUTLINE_GHOST = 3,       /* 通過驗證的元素的實際內容 */
    WEAVE_OUTLINE_OK = 4,          /* 元素的框 */
    WEAVE_OUTLINE_BAD = 5          /* 出錯元素的框 */
};

/* 填每個元素的矩形與單獨驗證結果（最多 cap 個）；回傳場景的元素總數。 */
uint32_t weave_element_boxes(const weave_spec *spec, const weave_scene *scene, weave_box *out, uint32_t cap);

/* 畫輪廓。fb 需要 (width+2*margin)*(height+2*margin) bytes，列優先；margin 讓超出螢幕的部分看得到。 */
weave_status weave_render_outline(const weave_spec *spec, const weave_scene *scene, int32_t margin,
                                  uint8_t *fb, size_t fb_size);

#ifdef __cplusplus
}
#endif
#endif
