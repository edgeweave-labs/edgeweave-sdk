/* ew_font：EWF1／EWF2 點陣字型檔的讀取、斷行與點陣化（可攜 C，沒有 heap 配置，沒有平台標頭）。
 *
 * EWF1 的格式與產生工具見平台的 tools/ewfont.py；EWF2 是同一份內容緊排（無損，標準字集約小兩成），由 firmware/tools/ewf_pack.py 從 EWF1 轉出，格式寫在那裡。
 * 字型資料可以放在 flash（mmap 唯讀），這裡一個位元組都不複製；
 * 所有輸出緩衝都由呼叫者提供，放不下就回 EW_FONT_E_TOO_LARGE、不寫越界。
 * 斷行規則和平台 hostnode/raster.py 的 wrap_lines 完全一樣（tests/data/raster_wrap_vectors.json 兩邊共用），不含避頭點（Hub 也沒有）。
 */
#ifndef EW_FONT_H
#define EW_FONT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EW_FONT_OK 0
#define EW_FONT_E_BAD (-1)        /* 檔案不是 EWF1／EWF2、截斷、字表或點陣指出檔外、碼點沒有遞增 */
#define EW_FONT_E_TOO_LARGE (-2)  /* 輸出緩衝放不下 */
#define EW_FONT_E_ARG (-3)

typedef struct {
    const uint8_t *table;    /* 字表起點 */
    const uint8_t *bitmaps;  /* 點陣區起點 */
    uint32_t n;              /* 字數 */
    uint16_t px, ascent, descent;
    uint16_t packed;         /* 1＝EWF2：字表一筆 10 bytes，點陣各列緊接、不補齊到位元組 */
} ew_font;

typedef struct {
    uint32_t cp;
    uint8_t adv, w, h;
    int8_t x_off, y_off;     /* 點陣左上角相對「筆位置、行盒頂端」的位移 */
    const uint8_t *bits;     /* 1 bpp、MSB 在左；每列佔 EWF1 補齊到整個位元組、EWF2 剛好 w 個位元；w＝h＝0 時為 NULL */
} ew_glyph;

/* 驗檔頭、字表與每個字的點陣範圍；通過後 ew_font_find 與 ew_text_* 不會讀到 [data, data+len) 之外。 */
int ew_font_open(ew_font *f, const uint8_t *data, size_t len);

/* 找字（二分搜尋）：找到回 1 並填 g，沒有回 0。 */
int ew_font_find(const ew_font *f, uint32_t cp, ew_glyph *g);

static inline unsigned ew_font_line_height(const ew_font *f) { return (unsigned)f->ascent + f->descent; }

/* 字型集合（依 px 由小到大）。取最接近的字級，平手取小的；空集合回 NULL。 */
typedef struct {
    const ew_font *const *fonts;
    unsigned n;
} ew_font_set;
const ew_font *ew_font_pick(const ew_font_set *s, int px);

/* 字型來源：依序問每個來源要這個字級的字型，第一個回非 NULL 的就用。這一波只有「韌體內嵌」一個來源（ew_font_set_source），
 * SD 卡 /system/fonts/ 的來源只留介面（之後再接）。 */
typedef struct {
    const char *name;
    const ew_font *(*get)(void *ctx, int px);
    void *ctx;
} ew_font_source;
const ew_font *ew_font_lookup(const ew_font_source *srcs, unsigned n, int px);
const ew_font *ew_font_set_get(void *ctx, int px);   /* ctx＝const ew_font_set*；給 ew_font_source.get 用 */

/* 斷行結果。lines／cap 由呼叫者給（可以是 NULL／0）：只記前 cap 行，n 一律是真正的行數。 */
typedef struct {
    uint32_t start, len;     /* 這一行在 utf8 裡的位元組範圍（不含斷行用的空白與 '\n'） */
    int width;               /* 這一行的像素寬（字距總和） */
} ew_line;
typedef struct {
    ew_line *lines;
    unsigned cap;
    unsigned n;              /* 行數（空段落也算一行） */
    int width, height;       /* 最寬那行的寬、n × 行高 */
    unsigned missing;        /* 字型裡沒有的字數（算一次每個出現的字） */
} ew_text_layout;

/* 斷行：逐字放，放不下時在最後一個空白斷、沒有空白就在這個字斷；'\n' 強制換行。壞掉的 UTF-8 位元組當成缺字。 */
int ew_text_measure(const ew_font *f, const char *utf8, size_t len, int max_width, ew_text_layout *out);

/* 點陣化成 1 bpp（每列補齊到整個位元組、1＝墨、行與行之間不留縫：每行高 = ascent + descent）。
 * *w、*h 是結果的像素尺寸；需要 ((*w + 7) / 8) * *h bytes，cap 不夠回 EW_FONT_E_TOO_LARGE（bits 不動）。
 * 缺字畫一個空心方框，*missing（可為 NULL）回報缺字數。 */
int ew_text_render(const ew_font *f, const char *utf8, size_t len, int max_width, uint8_t *bits, size_t cap, int *w, int *h, int *missing);

#ifdef __cplusplus
}
#endif

#endif
