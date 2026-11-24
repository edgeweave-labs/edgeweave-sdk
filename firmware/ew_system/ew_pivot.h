/* 首頁三片面板（通知｜首頁｜App）的滑動手勢判斷（可攜純函式，和 ew_swipe 同一層）：一次接觸從起點到現在的位移，
 * 至少 EW_PIVOT_MIN_PX（100 px）而且主軸壓過另一軸 ew_pivot_dominance（2）倍，才算一次滑動。
 * 沒有 ESP-IDF、FreeRTOS、時間來源，狀態全在呼叫端給的 ew_pivot 裡，主機上逐條測（tests/test_ew_pivot.py）；系統層在 ew_system.c 接上。
 *
 * 規則：
 *   1. 一次接觸的起點是系統第一個看到的點：down 或 move（light sleep 被觸控叫醒時第一個 down 可能沒送出來）。
 *   2. 跨過門檻的那一個 move 就觸發（不用等放開：墨水屏的反應要越早越好）；來不及（一次大跳躍）則在 up 判斷。一次接觸只觸發一次。
 *   3. 水平：|dx| >= 100 且 |dx| > 2|dy|；往左（dx < 0）回 EW_PIVOT_LEFT、往右回 EW_PIVOT_RIGHT。垂直：|dy| >= 100 且 |dy| > 2|dx|；
 *      手指往上（dy < 0）回 EW_PIVOT_UP（內容往下翻一頁）、往下回 EW_PIVOT_DOWN。斜的、短的、輕點都回 0。
 *   4. tap（輕點）和不認識的種類把狀態清掉；新的 down 一律重新起算。
 * 只有前景 app 訂閱了 input.touch 的 swipe 資料點時，系統層才餵這個狀態機（其他 app 的觸控照舊，一個事件都不會被吃掉）。 */
#ifndef EW_PIVOT_H
#define EW_PIVOT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EW_PIVOT_MIN_PX 100            /* 位移至少這麼多像素 */

/* 主軸位移要大於另一軸的幾倍（可由測試讀取） */
extern const int ew_pivot_dominance;

enum { EW_PIVOT_NONE = 0, EW_PIVOT_LEFT, EW_PIVOT_RIGHT, EW_PIVOT_UP, EW_PIVOT_DOWN };

typedef struct {
    uint8_t active;                    /* 這一次接觸已經有起點 */
    uint8_t fired;                     /* 這一次接觸已經觸發過（之後的 move、up 不再觸發） */
    int16_t x0, y0;                    /* 起點 */
} ew_pivot;

void ew_pivot_init(ew_pivot *p);
/* 餵一個觸控事件（kind 同契約 TouchKind：1 tap、2 down、3 move、4 up）。回 EW_PIVOT_*：這一下完成了一次滑動就回方向，其餘回 0。 */
int ew_pivot_feed(ew_pivot *p, int kind, int x, int y);
/* 方向的名字（"left"、"right"、"up"、"down"；0 回 ""）：app 收到的 swipe 資料點的 dir */
const char *ew_pivot_name(int dir);

#ifdef __cplusplus
}
#endif

#endif
