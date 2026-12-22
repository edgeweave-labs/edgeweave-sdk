/* Lua 值 <-> CBOR（和 contract/cbor.py 同一個子集）。
 * Lua 的字串沒有 text／bytes 之分：一律編成 bytes；Hub 依契約型別轉成 text。
 * 空 table 編成 map；有 1..n 連續整數鍵的編成 array。 */
#ifndef WCBOR_H
#define WCBOR_H

#include <lua.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *p;
    size_t n, cap;
    size_t max;              /* the most it may hold; 0 = no limit. A table that is in another one twice is encoded twice, so what comes out can be any number of times what the app's memory holds */
    int full;                /* that is why the encoding failed */
} wbuf;

void wbuf_free(wbuf *b);
/* 把 idx 處的值編進 b。失敗回傳 NULL（記憶體不足，或 b->full：超過 b->max），成功回傳 ""；錯誤訊息是靜態字串。
 * It tells the meter of its work (lua_meter), so it can raise: call it in a lua_pcall and free b after that. */
const char *wcbor_encode(lua_State *L, int idx, wbuf *b);
/* 解一個值並 push 到堆疊；*used 是消耗的 bytes。失敗回傳錯誤訊息，否則 NULL。 */
const char *wcbor_decode(lua_State *L, const uint8_t *p, size_t n, size_t *used);
/* 這個值是一則 {op = "reply", id = 整數, ...} 嗎：是就回 1，*id 是它的 id。只走過位元組，不碰 Lua、不配置記憶體，所以解不開的回覆也認得出是誰的。 */
int wcbor_reply_id(const uint8_t *p, size_t n, int64_t *id);

#endif
