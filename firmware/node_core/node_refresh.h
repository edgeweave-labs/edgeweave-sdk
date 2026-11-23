#ifndef NODE_REFRESH_H
#define NODE_REFRESH_H
/*
 * 電子紙的「沒變就不刷新」與「局部刷新」的決策：純函式，沒有狀態、不配置 heap、不認識任何板子。
 * 節點核心（node_core.c）與模擬節點（sim/node.py，經 build/libnode_refresh.so 的 ctypes）呼叫同一份，所以兩邊的決定一定一樣。
 *
 * 規則（依序，第一條成立就停）：
 *   1. refresh="full"：整頁，連續局部次數歸零；就算畫面沒變也刷（夜間洗白就是靠這個）。
 *   2. 沒有可信的舊畫面（沒存過、讀不回來、上次刷新失敗）：整頁（沒辦法比，也不知道面板上是什麼）。
 *   3. 沒有任何像素變了：跳過（不刷新、呼叫端也不寫存檔），連續局部次數不變。
 *      例外（板子宣告 partial_clean）：上一次刷新是局部（partial_n > 0），這一次就算沒變也整頁一次（why＝clean），把局部刷新留下的殘色洗掉，
 *      連續局部次數歸零；洗完之後再沒變就照常跳過。沒宣告 partial_clean 的板子完全不受影響。
 *   4. 板子不支援局部（partial_max＝0）：整頁。
 *   5. refresh="partial"：局部，不看上限也不看面積（實驗用）。
 *   6. 改變的外框面積超過整頁的一半：整頁，歸零。
 *   7. 連續局部次數已到 partial_max：整頁，歸零。
 *   8. 其他：局部，次數加一。
 * 連續局部刷新會讓白色逐次偏藍（Spectra 6 沒有快速波形、局部刷新只是只驅動一個視窗），所以要靠 6、7 和每天一次的 full 洗掉。
 */
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int x, y, w, h;                   /* w 或 h 為 0＝空的 */
} node_rect;

/* show 的 refresh 參數（契約 RefreshMode 同順序：auto、full、partial） */
enum { NODE_REFRESH_AUTO = 0, NODE_REFRESH_FULL = 1, NODE_REFRESH_PARTIAL = 2 };
/* 這一輪面板怎麼處理（也是 node_result.present_mode）：NONE＝沒有東西要畫；SKIP＝畫面沒變，沒刷新 */
enum { NODE_PRESENT_NONE = 0, NODE_PRESENT_SKIP = 1, NODE_PRESENT_FULL = 2, NODE_PRESENT_PARTIAL = 3 };
/* 為什麼（log 與測試看的；順序不要改，Python 端依數字對名字） */
enum {
    NODE_WHY_FORCED_FULL = 0, NODE_WHY_NO_BASELINE = 1, NODE_WHY_UNCHANGED = 2, NODE_WHY_NO_PARTIAL = 3,
    NODE_WHY_FORCED_PARTIAL = 4, NODE_WHY_OVER_HALF = 5, NODE_WHY_CAP = 6, NODE_WHY_PARTIAL = 7, NODE_WHY_CLEAN = 8
};

typedef struct {
    int req;                          /* NODE_REFRESH_* */
    int have_baseline;                /* 1＝舊畫面可信：存的畫面讀得回來、就是面板上現在的內容 */
    node_rect changed;                /* 新舊畫面差異的外框（呼叫端若有離線標記要擦，已經併進來）；空的＝沒有變 */
    int width, height;
    unsigned partial_max;             /* 0＝這塊板子不支援局部刷新 */
    unsigned partial_n;               /* 目前連續局部次數（跨深睡保存） */
    int partial_clean;                /* 1＝上一次是局部（partial_n > 0）時，內容沒變也整頁一次洗掉殘色（板子 toml 的 spec.partial_clean）；0＝沒變就跳過 */
} node_refresh_in;

typedef struct {
    int mode;                         /* NODE_PRESENT_SKIP／FULL／PARTIAL */
    node_rect rect;                   /* 局部時是要驅動的外框；整頁時是整頁；跳過時是空的 */
    unsigned partial_n;               /* 這一次之後的連續局部次數（整頁歸零、跳過不變） */
    int why;                          /* NODE_WHY_* */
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

#ifdef __cplusplus
}
#endif
#endif
