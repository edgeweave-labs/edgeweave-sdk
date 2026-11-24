/* 上滑解鎖的手勢判斷（可攜純函式）：待機頁（鎖定畫面）只有「一下往上滑」才解鎖，輕點、短拖、橫拖、往下拖都不算（不小心碰到不會解鎖）。
 * 沒有 ESP-IDF、FreeRTOS、Molt、時間來源，狀態全在呼叫端給的 ew_swipe 裡，主機上逐條測（tests/test_ew_swipe.py）；系統層在 ew_system.c 接上。
 *
 * 規則（Metalio 480x800，y 往下遞增，所以「往上」是 y 變小）：
 *   1. 一次接觸的起點是系統第一個看到的點：down 或 move 都行。light sleep 被觸控叫醒時，第一個 down 可能沒送出來，起點就是第一個 move。
 *   2. 從起點算，往上至少 EW_SWIPE_UP_PX（150 px，約螢幕高的 19%、手指一次輕鬆的滑動；比 tap 的 8 px、拿著機器時的抖動大得多），
 *      而且垂直要壓過水平：|dy| > EW_SWIPE_DOMINANCE × |dx|（2 倍，約 27 度以內），斜斜的拖不算。
 *   3. 跨過門檻的那一個 move 就解鎖（不用等放開）；來不及（一次大跳躍）則在 up 判斷。一次接觸只解鎖一次。
 *   4. tap（輕點）、起點之前的 up、不合規則的接觸都回 0，狀態清掉；新的 down 一律重新起算。 */
#ifndef EW_SWIPE_H
#define EW_SWIPE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 往上要滑多少像素才算（可由測試讀取） */
extern const int ew_swipe_up_px;
/* 垂直位移要大於水平位移的幾倍 */
extern const int ew_swipe_dominance;

typedef struct {
    uint8_t active;             /* 這一次接觸已經有起點 */
    uint8_t fired;              /* 這一次接觸已經解鎖過（之後的 move、up 不再觸發） */
    int16_t x0, y0;             /* 起點 */
} ew_swipe;

void ew_swipe_init(ew_swipe *s);
/* 餵一個觸控事件（kind 同契約 TouchKind：1 tap、2 down、3 move、4 up）。回 1＝這一下完成了上滑，該解鎖；其餘回 0。 */
int ew_swipe_feed(ew_swipe *s, int kind, int x, int y);

#ifdef __cplusplus
}
#endif

#endif
