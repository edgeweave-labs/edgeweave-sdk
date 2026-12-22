/* rt_core：app 執行器的可攜核心（Lua 5.4 沙箱＋ weave 模組）。
 *
 * 核心不碰任何平台：沒有檔案系統、stdin／stdout、poll、時間函式、記憶體配置器、ESP-IDF。這些都由呼叫的平台經 rt_platform 提供：
 *   Linux（runtime/rt_linux.c）  Hub 上跑 app：stdin／stdout 的行式訊息，也就是現在的 weave-rt。
 *   ESP-IDF（firmware/idf/common/ew_runtime）  裝置上跑 app：heap 配在 PSRAM、指令數上限。
 * 所有狀態都在 rt 結構裡（沒有檔案層級的可變變數），同一個行程可以同時有多個實例。
 *
 * 訊息格式（和 Hub 的溝通；CBOR map）：Hub→app：init、data、reply、lost、found、advance、quit；
 * app→Hub：call、subscribe、log、error、store_set。細節見 runtime/lua/weave.lua。
 * 沙箱：不開 io、os、package、debug、utf8；移除 dofile／loadfile／load／collectgarbage，print 改成 weave.log；
 * require 是沙箱自己的版本：weave 之外，點分名稱對應 app 目錄裡的 <a/b>.lua，檔案由平台的 load 提供。
 * 每一輪事件處理有三種上限（任一為 0＝不限）：CPU 時間、指令數、整個 state 的記憶體；超過就丟錯結束這一輪，runtime 繼續活著。
 */
#ifndef EW_RT_CORE_H
#define EW_RT_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct rt rt;

/* 裝置上每輪事件的指令數上限預設：真機量到 instr_per_s＝2,584,386（2026-11-24，Metalio），500 萬條約 2 秒（對齊 Hub 的 2 秒 CPU 時間上限）。
 * 裝置沒有可靠的每 task CPU 時間，所以用指令數；Linux 的 weave-rt 照舊用時間上限。 */
#define RT_DEFAULT_INSTR_LIMIT 5000000ull

/* platform.load 的回傳值 */
enum {
    RT_LOAD_OK = 0,
    RT_LOAD_NOT_FOUND = 1, /* 找不到這個檔案 */
    RT_LOAD_OUTSIDE = 2,   /* 解析後在 app 目錄之外 */
    RT_LOAD_NOT_FILE = 3,  /* 不是一般檔案 */
    RT_LOAD_TOO_LONG = 4,  /* 路徑太長 */
    RT_LOAD_FAIL = 5,      /* 其他失敗，原因（繁體中文）放進 *why */
};

typedef struct {
    void *ctx;
    /* 現在的單調時間（秒）：（非虛擬時鐘時）回給 app 的 weave.now()。可為 NULL（真實時鐘就不能用）。 */
    double (*now)(void *ctx);
    /* 同一件事，給只有 32 位元毫秒時鐘的平台（裝置）；now 是 NULL 時用這個。它每 49.7 天從零重來，核心把它接成不會倒退的時間，平台不用自己換算。 */
    uint32_t (*now_ms)(void *ctx);
    /* 跑這個 app 的執行緒到現在用掉的 CPU 時間（秒）；只給 time_limit_s 用。不是牆上的時間：等輸出送走、等忙碌的主機，都不是 app 花掉的。NULL＝沒有時間上限（裝置：只數單位）。 */
    double (*cpu)(void *ctx);
    /* 送一則 app→Hub 的訊息（CBOR）。buffer 只在呼叫期間有效。 */
    int (*send)(void *ctx, const uint8_t *cbor, size_t n);
    /* 讀 app 目錄裡的檔案（relpath 例如 "main.lua"、"ui/keys.lua"）。成功回 RT_LOAD_OK，*buf／*len 是內容（核心用完呼叫 unload）。 */
    int (*load)(void *ctx, const char *relpath, const char **buf, size_t *len, const char **why);
    void (*unload)(void *ctx, const char *buf);
    /* 底層配置器（realloc 語意：ptr 為 NULL＝配置；n 為 0＝釋放，回 NULL）。裝置版配在 PSRAM。 */
    void *(*raw_alloc)(void *ctx, void *ptr, size_t n);
} rt_platform;

typedef struct {
    size_t mem_limit;       /* Lua state 的記憶體上限（位元組） */
    uint64_t instr_limit;   /* 每一個回呼的上限，單位約一條指令（每 1000 個單位檢查一次；所有 coroutine、函式庫的迴圈、配置的記憶體都算，見 docs/design/app-turn-limits.md）。同一輪的回呼合起來到了上限，剩下的留到下一輪 */
    double time_limit_s;    /* 同上，CPU 時間（秒），要有 platform.cpu */
    size_t send_max;        /* platform.send 一則最多收多少位元組（CBOR）：對面收得下多少由平台知道，由平台說。更大的不送，app 的那一行得到「太大」的錯誤。0＝只看 mem_limit */
} rt_limits;

typedef struct {
    size_t mem_used;           /* 現在 Lua 用掉的位元組 */
    size_t mem_peak;           /* 歷來最高 */
    uint64_t instr_last_turn;  /* 上一輪事件處理用掉的單位數（1000 個為單位的估計） */
    uint64_t instr_max_turn;   /* 歷來最大的一輪 */
    unsigned limit_hits;       /* 被上限或 rt_request_abort 中止的輪數 */
} rt_stats;

/* 建立一個實例；配不到記憶體回 NULL。內建 Lua 檔載入失敗時仍回實例，但 rt_init_error 非 NULL（呼叫端應該丟掉它）。
 * virtual_clock：時間只在 Hub 送 advance 時前進（測試用，不等真的時間）。 */
rt *rt_new(const rt_platform *p, const rt_limits *lim, int virtual_clock);
const char *rt_init_error(const rt *r);
/* 跑這個實例的 task，C 堆疊最低可以用到的位址（要留幾 KB 給最後一次呼叫：log、CBOR 編碼）：遞迴太深的 app 得到 "C stack overflow" 錯誤，不是整台裝置當機。
 * rt_new 之後、第一次 rt_deliver 之前呼叫；沒呼叫＝不檢查（只有 Lua 自己的 200 層上限，那要上百 KB 的堆疊）。 */
void rt_set_stack_end(rt *r, const void *lowest);

/* 處理一則 Hub→app 訊息（CBOR）。解不開回 -1（已經送出一則 error 給 Hub）。
 * 例外是呼叫的回覆：放不進 app 剩下的記憶體、或層數太多時，等它的那個呼叫會得到 {ok = false, error = "result_too_large"} 或 "result_unreadable: ..."，回 0，不送 error。 */
int rt_deliver(rt *r, const uint8_t *cbor, size_t n);
/* 處理到期的睡眠。 */
void rt_tick(rt *r);
/* 下一個睡眠到期還要多久（毫秒）；沒有睡眠或虛擬時鐘回 -1。 */
int rt_timeout_ms(rt *r);
/* 關掉計量器，這個 app 就沒有任何上限。只給 weave-rt --no-meter 用：外層（計量器漏掉時的保證）要這樣才測得到。 */
void rt_disable_meter(rt *r);
/* app 呼叫了 quit。 */
int rt_quit_requested(const rt *r);
/* 任何 task 都可以呼叫：最多 1000 個單位之後就結束這一輪，不管 app 的程式正在哪裡跑（HOME 鍵用；見 rt_core.c 的 meter）。 */
void rt_request_abort(rt *r);
/* 清掉還沒被消耗的中止旗標（app 現在是閒著的，之後要讓它跑一輪，例如 background 事件）。 */
void rt_clear_abort(rt *r);
/* 送一則 error 給 Hub（where：哪裡出的事）。 */
void rt_emit_error(rt *r, const char *where, const char *msg);
void rt_stats_get(const rt *r, rt_stats *out);
void rt_free(rt *r);

#ifdef __cplusplus
}
#endif
#endif
