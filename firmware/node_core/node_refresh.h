#ifndef NODE_REFRESH_H
#define NODE_REFRESH_H
/*
 * 電子紙的「沒變就不刷新」、局部刷新與清殘影的決策：純函式，沒有狀態、不配置 heap、不認識任何板子。
 * 節點核心（node_core.c）與平台測試用的假裝置（tests/fake_device/refresh.py，經 build/libnode_refresh.so 的 ctypes）呼叫同一份，所以兩邊的決定一定一樣。
 *
 * 殘影債（ghost debt）：把畫面切成 16x16 像素的格子，每格記一個「殘影債」。每次局部刷新，格子裡有幾個像素黑白互換，債就加幾（最多一次 256）；
 * 整頁（含快速整頁）刷新把它覆蓋的格子的債歸零。清殘影不再數「連續局部幾次」，而是看債有多少、這一次更新碰到哪幾格。
 * 債的帳本（node_ghost）和它的加減都在這個檔案（純函式，有測試）；帳本放在 node_core（刷新層）唯一一份，系統層不另記。
 *
 * 規則（依序，第一條成立就停）：
 *   1. refresh="full"：整頁（一般整頁），債歸零；就算畫面沒變也刷（夜間洗白就是靠這個）。
 *   2. 沒有可信的舊畫面（沒存過、讀不回來、上次刷新失敗）：整頁（沒辦法比，也不知道面板上是什麼）。
 *   3. 沒有任何像素變了：跳過（不刷新、呼叫端也不寫存檔）。
 *      例外（板子宣告 partial_clean）：全螢幕的最大債已經到 ghost_low，這一次就算沒變也整頁一次（why＝clean），洗完債歸零；沒宣告的板子完全不受影響。
 *      這是給「醒來才刷新、不會在使用者眼前更新」的板子；互動式的板子不宣告，清殘影只搭真正的更新。
 *   4. 板子不支援局部（ghost_hard＝0）：整頁。
 *   5. refresh="partial"：局部，不看債也不看面積（實驗用）。
 *   6. 改變的外框面積超過 partial_area_pct（預設 50）％的整頁：整頁。
 *   6a. refresh="ambient" (a screen nobody is operating: the lock screen and the updates that enter and leave it; the system layer adds it, an app does not choose it):
 *      only the debt counts, nothing rides along. The highest debt among the touched tiles >= ghost_hard: full (why = debt); otherwise: partial.
 *      This is the one place where the hint becomes a mode; rule 7 below does not apply to it, and no code decides this from an app's name.
 *   7. 大更新（改變的外框 ≥ big_pct％的整頁，預設 40）而且全螢幕最大的債 ≥ ghost_low：整頁（why＝piggyback，板子宣告 clean_fast 就用快速整頁）。
 *      清殘影搭這一次使用者本來就在看的內容更換（切面板、翻頁、開 app、進鎖定畫面）一起做，不另外閃一次。
 *   8. 小更新，但它碰到的格子裡最大的債 ≥ ghost_hard：整頁（why＝debt，同樣可用快速整頁）。這是唯一在小更新上整頁的情況：
 *      SSD1677 的整頁刷新一定驅動整片面板（原廠驅動沒有只刷一個視窗的整頁波形），所以沒有區域整頁可用，只能整頁。
 *   9. 其他：局部（why＝partial）。
 * 沒有獨立的清殘影刷新：沒有計時器、沒有閒置後補洗。待機（鎖定畫面）本身就是大更新，債在 ghost_low 以上時它自然搭到第 7 條。
 * 門檻（ghost_low、ghost_hard）是板子的初值；使用者設定「殘影清除 少／平衡／多」用 node_ghost_limit 按比例放大縮小（見 node_core 的 node_set_ghost_scale）。
 */
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int x, y, w, h;                   /* w 或 h 為 0＝空的 */
} node_rect;

/* show 的 refresh 參數（契約 RefreshMode 同順序：auto、full、partial、ambient） */
enum { NODE_REFRESH_AUTO = 0, NODE_REFRESH_FULL = 1, NODE_REFRESH_PARTIAL = 2, NODE_REFRESH_AMBIENT = 3 };
/* 這一輪面板怎麼處理（也是 node_result.present_mode）：NONE＝沒有東西要畫；SKIP＝畫面沒變，沒刷新 */
enum { NODE_PRESENT_NONE = 0, NODE_PRESENT_SKIP = 1, NODE_PRESENT_FULL = 2, NODE_PRESENT_PARTIAL = 3 };
/* 為什麼（log 與測試看的；順序不要改，Python 端依數字對名字）：piggyback＝清殘影搭大更新、debt＝小更新碰到的格子債太高 */
enum {
    NODE_WHY_FORCED_FULL = 0, NODE_WHY_NO_BASELINE = 1, NODE_WHY_UNCHANGED = 2, NODE_WHY_NO_PARTIAL = 3,
    NODE_WHY_FORCED_PARTIAL = 4, NODE_WHY_OVER_HALF = 5, NODE_WHY_PARTIAL = 6, NODE_WHY_CLEAN = 7,
    NODE_WHY_PIGGYBACK = 8, NODE_WHY_DEBT = 9
};

#define NODE_GHOST_TILE 16                 /* 殘影債的格子邊長（像素） */
#define NODE_GHOST_BIG_PCT 40u             /* 「大更新」：改變的外框佔整頁 40％以上 */
#ifndef NODE_GHOST_MAX_TILES
#define NODE_GHOST_MAX_TILES 1500          /* 帳本最多幾格：480x800 與 800x480 都是 30x50＝1500 格，每格 2 bytes＝3000 bytes RAM */
#endif

typedef struct {
    int req;                          /* NODE_REFRESH_* */
    int have_baseline;                /* 1＝舊畫面可信：存的畫面讀得回來、就是面板上現在的內容 */
    node_rect changed;                /* 新舊畫面差異的外框（呼叫端若有離線標記要擦，已經併進來）；空的＝沒有變 */
    int width, height;
    unsigned ghost_low;               /* 低門檻：大更新時，全螢幕最大的債到這裡就搭便車整頁（已套用使用者的「殘影清除」比例）；0 當 1（沒有債不整頁） */
    unsigned ghost_hard;              /* 高門檻：小更新碰到的格子債到這裡就整頁；0＝這塊板子不支援局部刷新 */
    unsigned ghost_max;               /* 全螢幕最大的格子債（node_ghost_summary） */
    unsigned ghost_touched;           /* 這一次更新的外框碰到的格子裡最大的債 */
    unsigned big_pct;                 /* 大更新的面積門檻（％）；0＝NODE_GHOST_BIG_PCT */
    int partial_clean;                /* 1＝沒變但全螢幕最大的債 ≥ ghost_low 時整頁一次洗掉（板子 toml 的 spec.partial_clean）；0＝沒變就跳過 */
    unsigned partial_area_pct;        /* 單次局部的改變外框最多佔整頁幾％（spec.partial_area_pct）；0＝預設 50；100 以上＝不限（改變再大也走第 7、8 條） */
    int clean_fast;                   /* 1＝清殘影的整頁（piggyback、debt、clean）用快速整頁（spec.clean_fast） */
} node_refresh_in;

typedef struct {
    int mode;                         /* NODE_PRESENT_SKIP／FULL／PARTIAL */
    node_rect rect;                   /* 局部時是要驅動的外框；整頁時是整頁；跳過時是空的 */
    int why;                          /* NODE_WHY_* */
    int fast;                         /* 整頁時：1＝清殘影用快速整頁（板子宣告 clean_fast 而且原因是 piggyback、debt、clean）；局部、跳過時是 0 */
    unsigned area_pct;                /* 改變的外框佔整頁幾％（log 用） */
    unsigned ghost_max;               /* 決策當下全螢幕最大的債（log 用） */
} node_refresh_plan;

node_refresh_plan node_refresh_decide(const node_refresh_in *in);
const char *node_refresh_why_name(int why);

int node_rect_is_empty(const node_rect *r);
node_rect node_rect_union(const node_rect *a, const node_rect *b);
long node_rect_area(const node_rect *r);

/* 兩張同大小的畫面（每像素 1 byte）差在哪：回傳不同的像素數，*bbox 是它們的外框（沒有差異＝空的）。 */
size_t node_fb_diff(const uint8_t *old_px, const uint8_t *new_px, int width, int height, node_rect *bbox);
/* 同上，但舊畫面是存檔的打包格式（bpp 位元一個像素，第 i 個像素在第 i*bpp 個位元、低位在前；node_core 的 fb_save 同一個排法）。 */
size_t node_fb_diff_packed(const uint8_t *old_packed, unsigned bpp, const uint8_t *new_px, int width, int height, node_rect *bbox);

/* ---- 殘影債的帳本：每格 uint16（飽和），格子 NODE_GHOST_TILE 見方，由左到右、由上到下。 */
typedef struct {
    int width, height, cols, rows;
    uint16_t debt[NODE_GHOST_MAX_TILES];
} node_ghost;

/* 依螢幕大小設定格數並歸零；螢幕大到帳本放不下回 -1（呼叫端當板子不支援局部）。 */
int node_ghost_init(node_ghost *g, int width, int height);
size_t node_ghost_bytes(const node_ghost *g);                         /* 序列化的長度（每格 2 bytes，低位在前） */
void node_ghost_pack(const node_ghost *g, uint8_t *out);
int node_ghost_unpack(node_ghost *g, const uint8_t *in, size_t len);   /* 長度不對回 -1，帳本不動 */
void node_ghost_fill(node_ghost *g, unsigned debt);                    /* 全部設成 debt（還原不到存檔時，當作「不知道」用高債） */
void node_ghost_clear_rect(node_ghost *g, const node_rect *r);         /* 整頁刷新覆蓋的區域：碰到的格子歸零（整頁就是整片） */
/* 局部刷新的記帳：box 之內新舊畫面不同的像素，每個算在它的格子上加 1（box 外面沒變，不用看）。舊畫面是 1 byte／像素或打包格式。 */
void node_ghost_add_diff(node_ghost *g, const uint8_t *old_px, const uint8_t *new_px, const node_rect *box);
void node_ghost_add_diff_packed(node_ghost *g, const uint8_t *old_packed, unsigned bpp, const uint8_t *new_px, const node_rect *box);
void node_ghost_add_rect(node_ghost *g, const node_rect *r);           /* 沒有舊畫面可比（離線標記）：r 裡每個像素都算改變 */
/* 全螢幕最大的債，以及 touched 外框碰到的格子裡最大的債。 */
void node_ghost_summary(const node_ghost *g, const node_rect *touched, unsigned *max_all, unsigned *max_touched);
/* 門檻的比例縮放（「殘影清除」少／平衡／多＝200／100／50）：base × pct ÷ 100，四捨五入；base 不是 0 的話結果至少 1；base＝0 還是 0。 */
unsigned node_ghost_limit(unsigned base, unsigned pct);

#ifdef __cplusplus
}
#endif
#endif
