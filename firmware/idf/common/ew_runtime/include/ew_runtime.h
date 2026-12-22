/* ew_runtime：裝置端 Lua runtime（ESP-IDF 平台）。可攜核心在 runtime/rt_core.c；這裡只有平台的事：
 * heap 配在 PSRAM（沒有 PSRAM 的建置：內部 RAM）、單調時鐘（esp_timer）、把「app 從哪裡來、訊息送去哪」交給呼叫端的 ew_rt_app_source。
 *
 * 裝置上沒有可靠的每 task CPU 時間，所以用指令數上限（核心兩種上限都支援；Linux 的 weave-rt 照舊用時間上限）。
 * 不認識 Lua 的內部、不認識 OTA、Molt、node_core、板子層。 */
#ifndef EW_RUNTIME_H
#define EW_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#include "rt_core.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

/* app 的來源與訊息出口（呼叫端提供）；ew_runtime_new 之後要一直活到 rt_free。 */
typedef struct {
    void *ctx;
    /* 讀 app 目錄裡的檔案：relpath 是 "main.lua" 或 "ui/keys.lua"。回 RT_LOAD_*（見 rt_core.h）；成功時核心用完會呼叫 unload。 */
    int (*load)(void *ctx, const char *relpath, const char **buf, size_t *len, const char **why);
    void (*unload)(void *ctx, const char *buf);
    /* app→系統的一則 CBOR 訊息（call、subscribe、log、error、store_set） */
    int (*send)(void *ctx, const uint8_t *cbor, size_t n);
} ew_rt_app_source;

/* 建立一個 app runtime：Lua heap 從 PSRAM 配（沒有 PSRAM 的建置：內部 RAM），上限 heap_limit 位元組；每一輪事件最多 instr_limit 條指令（0＝不限）。
 * 失敗（沒有記憶體、內建 Lua 檔載入失敗）回 NULL。預設值見 EW_RT_DEFAULT_*。 */
rt *ew_runtime_new(const ew_rt_app_source *src, size_t heap_limit, uint64_t instr_limit);

#if defined(CONFIG_SPIRAM)
#define EW_RT_DEFAULT_HEAP_LIMIT (2u * 1024u * 1024u)       /* SPEC §4.1-5 */
#define EW_RT_MAX_HEAP_LIMIT (4u * 1024u * 1024u)           /* 系統允許的最大值 */
#else                                                       /* 內部 RAM：firmware/ew_solo 自己量還剩多少（docs/design/small-devices.md），這裡只是沒說時的值 */
#define EW_RT_DEFAULT_HEAP_LIMIT (64u * 1024u)
#define EW_RT_MAX_HEAP_LIMIT (256u * 1024u)
#endif
#define EW_RT_DEFAULT_INSTR_LIMIT RT_DEFAULT_INSTR_LIMIT    /* 每輪事件（約 2 秒；見 rt_core.h） */

typedef struct {
    uint64_t instr_per_s;     /* 純 Lua 迴圈每秒執行的指令數（校正每輪指令上限用） */
    size_t heap_peak;         /* 自我測試期間 Lua heap 最高用量 */
    int loop_stopped;         /* 無窮迴圈被指令上限中止，而且 runtime 之後還活著 */
    int bomb_stopped;         /* 記憶體炸彈被上限中止，而且 runtime 之後還活著 */
    const char *failed;       /* 失敗的步驟（成功時為 NULL；靜態字串） */
} ew_rt_selftest_report;

/* 跑四段嵌入的小 Lua（協程＋weave.sleep(0)、算術、無窮迴圈、記憶體炸彈）。全過回 0。需要夠大的 task 堆疊（建議 ≥ 16 KB）。 */
int ew_runtime_selftest(ew_rt_selftest_report *out);

#ifdef __cplusplus
}
#endif
#endif
