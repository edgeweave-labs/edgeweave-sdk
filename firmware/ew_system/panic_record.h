/* 上一次當機的紀錄（可攜純函式）：節點當機之後，ESP-IDF 的 core dump 留在 flash 的 coredump 分區；下一次開機，裝置端把它的摘要
 * （當機的 task、例外原因、PC、回溯位址）換成幾行文字寫進遠端 log，Hub 的 nodehealth 在「異常開機」那一刻讀走（hub/nodehealth.py），`weave device health` 顯示。
 * 這裡只管「摘要 → 文字」：沒有 ESP-IDF、FreeRTOS，主機上逐條測（tests/test_ew_panic.py）；讀 core dump 的接線在 firmware/idf/metalio/main/panic_main.cpp。
 * 第一行以 `task=` 開頭、回溯行以 `bt` 開頭；來自外部的名稱只留英數與 _-.（其他換成 ?）；位址用 0x 加 8 位十六進位，可以直接餵 xtensa-esp32s3-elf-addr2line。 */
#ifndef EW_PANIC_RECORD_H
#define EW_PANIC_RECORD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EW_PANIC_BT_MAX 16          /* esp_core_dump_bt_info_t 的上限 */
#define EW_PANIC_LINE 120           /* 一行的緩衝（含結尾）；遠端 log 一行最多 200，加上 log 前綴還放得下 */
#define EW_PANIC_LINES 6            /* 最多幾行：1 行摘要、最多 3 行回溯、1 行提示、1 行備用 */
#define EW_PANIC_BT_PER_LINE 6

typedef struct {
    const char *task;               /* 當機的 task 名稱；不知道給 NULL */
    uint32_t cause;                 /* Xtensa EXCCAUSE */
    uint32_t pc;                    /* 當機時的 PC */
    uint32_t vaddr;                 /* EXCVADDR（存取出錯的位址） */
    uint32_t bt[EW_PANIC_BT_MAX];   /* 回溯（PC 陣列，最近的在前） */
    uint32_t depth;                 /* bt 有幾筆 */
    int corrupted;                  /* 回溯不完整（堆疊壞了） */
    const char *app_sha;            /* 映像的 ELF sha256 的前幾個十六進位字元（對得到建置）；沒有給 NULL */
    const char *reset;              /* 開機的重置原因名稱（panic、int_wdt…）；沒有給 NULL */
} ew_panic_in;

/* Xtensa EXCCAUSE 的名字（表裡沒有的回 "cause"）。 */
const char *ew_panic_cause_name(uint32_t cause);

/* 把摘要換成幾行文字寫進 lines[i]（每行 EW_PANIC_LINE 個位元組，以 \0 結尾，不會溢位），回傳行數（最多 max 與 EW_PANIC_LINES 的較小者）。
 * 第一行：`task=<名稱> cause=<數字> <名字> pc=0x… vaddr=0x… reset=… app=…`；接著每行最多 EW_PANIC_BT_PER_LINE 個回溯位址：`bt 0x… 0x…`
 * （回溯不完整時第一個 bt 行尾加 `(corrupted)`）；沒有回溯就一行 `bt (none)`。 */
int ew_panic_format(const ew_panic_in *in, char lines[][EW_PANIC_LINE], int max);

#ifdef __cplusplus
}
#endif

#endif
