#include "panic_record.h"

#include <stdio.h>
#include <string.h>

static const struct {
    uint32_t cause;
    const char *name;
} k_causes[] = {
    {0, "IllegalInstruction"}, {1, "Syscall"}, {2, "InstructionFetchError"}, {3, "LoadStoreError"}, {4, "Level1Interrupt"},
    {5, "Alloca"}, {6, "IntegerDivideByZero"}, {8, "Privileged"}, {9, "LoadStoreAlignment"}, {12, "InstrPIFDataError"},
    {13, "LoadStorePIFDataError"}, {14, "InstrPIFAddrError"}, {15, "LoadStorePIFAddrError"}, {16, "InstTLBMiss"},
    {17, "InstTLBMultiHit"}, {18, "InstFetchPrivilege"}, {20, "InstFetchProhibited"}, {24, "LoadStoreTLBMiss"},
    {25, "LoadStoreTLBMultiHit"}, {26, "LoadStorePrivilege"}, {28, "LoadProhibited"}, {29, "StoreProhibited"},
};

const char *ew_panic_cause_name(uint32_t cause)
{
    unsigned i;

    for (i = 0; i < sizeof(k_causes) / sizeof(k_causes[0]); ++i) {
        if (k_causes[i].cause == cause) {
            return k_causes[i].name;
        }
    }
    return "cause";
}

/* 任務名稱、sha 之類來自外部的字串只留安全字元（英數、底線、橫線、點），其他換成 ?：一行 log 不能被它們弄亂 */
static void safe(char *dst, size_t cap, const char *src)
{
    size_t n = 0;

    if (src == NULL) {
        src = "?";
    }
    for (; *src != '\0' && n + 1 < cap; ++src, ++n) {
        const char c = *src;
        dst[n] = ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '-' || c == '.') ? c : '?';
    }
    dst[n] = '\0';
}

int ew_panic_format(const ew_panic_in *in, char lines[][EW_PANIC_LINE], int max)
{
    char task[20], reset[16], sha[12];
    int n = 0;
    uint32_t i, depth;

    if (in == NULL || lines == NULL || max <= 0) {
        return 0;
    }
    if (max > EW_PANIC_LINES) {
        max = EW_PANIC_LINES;
    }
    safe(task, sizeof(task), in->task);
    safe(reset, sizeof(reset), in->reset);
    safe(sha, sizeof(sha), in->app_sha);
    snprintf(lines[n++], EW_PANIC_LINE, "task=%s cause=%u %s pc=0x%08x vaddr=0x%08x reset=%s app=%s", task, (unsigned)in->cause,
             ew_panic_cause_name(in->cause), (unsigned)in->pc, (unsigned)in->vaddr, reset, sha);
    depth = in->depth > EW_PANIC_BT_MAX ? EW_PANIC_BT_MAX : in->depth;
    if (depth == 0u) {
        if (n < max) {
            snprintf(lines[n++], EW_PANIC_LINE, "bt (none)%s", in->corrupted ? " (corrupted)" : "");
        }
        return n;
    }
    for (i = 0; i < depth && n < max; i += EW_PANIC_BT_PER_LINE) {
        char *p = lines[n];
        size_t used = (size_t)snprintf(p, EW_PANIC_LINE, "bt");
        uint32_t j;

        for (j = i; j < depth && j < i + EW_PANIC_BT_PER_LINE; ++j) {
            used += (size_t)snprintf(p + used, EW_PANIC_LINE - used, " 0x%08x", (unsigned)in->bt[j]);
        }
        if (i == 0u && in->corrupted && used + 14u < EW_PANIC_LINE) {
            snprintf(p + used, EW_PANIC_LINE - used, " (corrupted)");
        }
        ++n;
    }
    return n;
}
