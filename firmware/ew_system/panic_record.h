/* 上一次當機的紀錄（可攜純函式）：節點當機之後，ESP-IDF 的 core dump 留在 flash 的 coredump 分區，那裡就是證據的唯一主人：Hub 經契約的 sys.firmware.last_crash 讀走摘要
 * （當機的 task、例外原因、PC、回溯位址），存好之後用 sys.firmware.ack_crash 才清掉（hub/nodehealth.py）；`weave device health` 顯示。開機時也寫一份進遠端 log 給接 USB 的人看，但那不是證據。
 * 這裡只管「摘要 → 文字」「摘要 → 身分」：沒有 ESP-IDF、FreeRTOS，主機上逐條測（tests/test_crash_record.py）；讀 core dump 的接線在板子層。
 * 第一行以 `task=` 開頭、回溯行以 `bt` 開頭；來自外部的名稱只留英數與 _-.（其他換成 ?）；位址用 0x 加 8 位十六進位，可以直接餵工具鏈的 addr2line（Xtensa：xtensa-esp32s3-elf-addr2line；RISC-V：riscv32-esp-elf-addr2line）。
 * 兩種架構共用這一份：RISC-V 的 cause 要用 EW_PANIC_RISCV(mcause) 填，不然數字會被當成 Xtensa 的 EXCCAUSE 而唸錯名字。 */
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

/* A RISC-V crash (ESP32-C2, C3, C5, C6, C61, H2, P4): `cause` is EW_PANIC_RISCV(mcause), `vaddr` is mtval, and `bt` is pc, ra and what ew_panic_scan_stack found
 * (the core dump of these chips has a piece of the stack and no unwound backtrace, so the lines say "(scan)"). A plain number is an Xtensa EXCCAUSE. */
#define EW_PANIC_RISCV_FLAG 0x40000000u
#define EW_PANIC_RISCV(mcause) (EW_PANIC_RISCV_FLAG | ((uint32_t)(mcause) & 0x3fffffffu))

typedef struct {
    const char *task;               /* 當機的 task 名稱；不知道給 NULL */
    uint32_t cause;                 /* Xtensa EXCCAUSE，或 EW_PANIC_RISCV(mcause) */
    uint32_t pc;                    /* 當機時的 PC */
    uint32_t vaddr;                 /* EXCVADDR（存取出錯的位址） */
    uint32_t bt[EW_PANIC_BT_MAX];   /* 回溯（PC 陣列，最近的在前） */
    uint32_t depth;                 /* bt 有幾筆 */
    int corrupted;                  /* 回溯不完整（堆疊壞了） */
    const char *app_sha;            /* 映像的 ELF sha256 的前幾個十六進位字元（對得到建置）；沒有給 NULL */
    const char *reset;              /* 開機的重置原因名稱（panic、int_wdt…）；沒有給 NULL */
} ew_panic_in;

/* 例外原因的名字：Xtensa EXCCAUSE，或 EW_PANIC_RISCV(mcause)（表裡沒有的回 "cause"）。 */
const char *ew_panic_cause_name(uint32_t cause);

/* 把摘要換成幾行文字寫進 lines[i]（每行 EW_PANIC_LINE 個位元組，以 \0 結尾，不會溢位），回傳行數（最多 max 與 EW_PANIC_LINES 的較小者）。
 * 第一行：`task=<名稱> cause=<數字> <名字> pc=0x… vaddr=0x… reset=… app=…`；接著每行最多 EW_PANIC_BT_PER_LINE 個回溯位址：`bt 0x… 0x…`
 * （回溯不完整時第一個 bt 行尾加 `(corrupted)`）；沒有回溯就一行 `bt (none)`。 */
int ew_panic_format(const ew_panic_in *in, char lines[][EW_PANIC_LINE], int max);

/* The words of a piece of stack that can be return addresses: even, and inside one of the `nranges` code ranges (`ranges` is lo, hi, lo, hi, ...; hi is the first address after it). They are added to
 * `bt` behind the `have` addresses that are already there (pc and ra), in the order of the stack, without repeating the one before. Returns how many `bt` holds now (at most `cap`). */
uint32_t ew_panic_scan_stack(const uint8_t *stack, uint32_t size, const uint32_t *ranges, uint32_t nranges, uint32_t *bt, uint32_t have, uint32_t cap);

/* 這一次當機的身分（不為 0）：把 task、cause、pc、vaddr、回溯、app sha 算成一個 32 位元的值（FNV-1a）。ack_crash 帶它回來：節點清掉的只會是 Hub 讀到的那一份，
 * 不會是中間又寫進去的新一次當機。不放 reset 與 corrupted：它們不是這次當機的事實。 */
uint32_t ew_panic_id(const ew_panic_in *in);

/* 兩個映像的 ELF sha256 前綴（十六進位字串）是不是同一個映像：比較到較短的那一個的長度；任何一個是 NULL 或空字串回 -1（不知道），相同回 1，不同回 0。
 * 新版開機就當機、bootloader 退回舊版之後，core dump 是新版的、正在跑的是舊版：用它分辨「這次當機發生在正在跑的映像嗎」。 */
int ew_panic_same_image(const char *crashed_sha, const char *running_sha);

#ifdef __cplusplus
}
#endif

#endif
