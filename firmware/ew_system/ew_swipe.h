/* 待機頁的滑桿解鎖手勢判斷（可攜純函式）：待機頁（鎖定畫面）下方畫一條滑桿，只有「握住左邊的滑塊、往右拖到底」才解鎖；
 * 輕點、短拖、別處的拖、往左或上下的拖都不算（不小心碰到不會解鎖）。檔名沿用 ew_swipe（手勢判斷這一層）。
 * 沒有 ESP-IDF、FreeRTOS、Molt、時間來源，狀態全在呼叫端給的 ew_swipe 裡，主機上逐條測（tests/test_ew_swipe.py）；系統層在 ew_system.c 接上。
 *
 * 滑桿的位置：手勢在這裡（C）判斷，所以滑桿的矩形是一組固定常數，待機 app（firmware/sysapps/standby/main.lua）照同一組數字畫
 * （EW_SLIDER_* 與 main.lua 開頭的 SLIDER 表必須一致，tests/test_ew_swipe.py 會比對）。不做「app 向系統登記矩形」的系統呼叫：
 * 滑桿只有待機頁用、位置是版面的一部分、座標一輩子不變，常數比一個新契約方法簡單，也不會有「登記了舊矩形」的狀態要管。
 *
 * 規則（Metalio 480x800）：
 *   1. 一次接觸的起點是系統第一個「看到」的點：down 或 move 都行。light sleep 被觸控叫醒時，從手指碰到到觸控晶片第一次讀得到座標之間手指已經往右滑了一段
 *      （醒來延遲、晶片自己的自動睡眠要喚醒），第一個看到的點不一定在滑塊上，所以起點的門檻要放寬（規則 2），不能要求一定從滑塊起手。
 *   2. 起點要在滑桿的帶子裡：垂直在滑桿上下各放寬 EW_SLIDER_MARGIN（24 px，手指好按），水平在滑桿最左邊的 70%（EW_SLIDER_START_PCT）。
 *      起點不合規則的接觸整段都不算（之後怎麼拖都不會解鎖）。再往右的點當起點，剩下的路已經不足以構成一次拖動（規則 3 的最小位移）。
 *   3. 往右拖：手指的 x 到達滑桿寬度的 80%（EW_SLIDER_REACH_PCT）、從第一個看到的點起往右至少 EW_SLIDER_MIN_TRAVEL_PX（100 px，輕點和抖動絕不會到），
 *      而且水平要壓過垂直：|dx| > EW_SWIPE_DOMINANCE × |dy|（2 倍），斜斜的拖不算。
 *   4. 跨過門檻的那一個 move 就解鎖（不用等放開）；來不及（一次大跳躍）則在 up 判斷。一次接觸只解鎖一次。沒有中間的畫面更新（墨水屏）。
 *   5. tap（輕點）、起點之前的 up、不合規則的接觸都回 0，狀態清掉；新的 down 一律重新起算。 */
#ifndef EW_SWIPE_H
#define EW_SWIPE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 滑桿的軌道（和待機 app 畫的一致）：左上角 (X, Y)、寬 W、高 H */
#define EW_SLIDER_X 32
#define EW_SLIDER_Y 668
#define EW_SLIDER_W 416
#define EW_SLIDER_H 64
#define EW_SLIDER_MARGIN 24         /* 起點的垂直放寬（px） */
#define EW_SLIDER_START_PCT 70      /* 第一個看到的點要在軌道最左邊這麼多百分比之內 */
#define EW_SLIDER_REACH_PCT 80      /* 要拖到軌道寬度的這個百分比 */
#define EW_SLIDER_MIN_TRAVEL_PX 100 /* 從第一個看到的點起，往右至少這麼遠 */

/* 水平位移要大於垂直位移的幾倍（可由測試讀取） */
extern const int ew_swipe_dominance;

typedef struct {
    uint8_t active;             /* 這一次接觸已經有起點 */
    uint8_t valid;              /* 起點在滑桿的起點區裡（不是就整段不算） */
    uint8_t fired;              /* 這一次接觸已經解鎖過（之後的 move、up 不再觸發） */
    int16_t x0, y0;             /* 起點 */
} ew_swipe;

void ew_swipe_init(ew_swipe *s);
/* 餵一個觸控事件（kind 同契約 TouchKind：1 tap、2 down、3 move、4 up）。回 1＝這一下完成了滑動解鎖，該解鎖；其餘回 0。 */
int ew_swipe_feed(ew_swipe *s, int kind, int x, int y);

#ifdef __cplusplus
}
#endif

#endif
