#pragma once
/* 面板內容的持久儲存：fbstore 分區切成 5 個輪流寫的槽（平均磨損）。每槽 = 標頭（magic、序號、長度、CRC）＋資料。
 * 槽的大小由分區大小決定（分區大小 ÷ 5，捨去到 4KB）：電子紙 1.54G 的 64KB 分區是 5×12KB，E1002 的 0xEB000 是 5×0x2F000（192,016 bytes 放得下 800×480×4bit）。
 * 板子層元件，沒有 OTA／Molt 的東西；所有 ESP-IDF 節點共用，板子之間只差分區表。 */
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
/* 回傳長度、沒有有效資料或太大回 -1 */
int fbstore_get(void *buf, size_t cap);
/* 0 成功；len 超過一個槽放得下的大小回 -1 */
int fbstore_put(const void *buf, size_t len);
#ifdef __cplusplus
}
#endif
