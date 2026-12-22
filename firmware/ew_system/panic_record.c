#include "panic_record.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    uint32_t cause;
    const char *name;
} cause_name;

static const cause_name k_causes[] = {
    {0, "IllegalInstruction"}, {1, "Syscall"}, {2, "InstructionFetchError"}, {3, "LoadStoreError"}, {4, "Level1Interrupt"},
    {5, "Alloca"}, {6, "IntegerDivideByZero"}, {8, "Privileged"}, {9, "LoadStoreAlignment"}, {12, "InstrPIFDataError"},
    {13, "LoadStorePIFDataError"}, {14, "InstrPIFAddrError"}, {15, "LoadStorePIFAddrError"}, {16, "InstTLBMiss"},
    {17, "InstTLBMultiHit"}, {18, "InstFetchPrivilege"}, {20, "InstFetchProhibited"}, {24, "LoadStoreTLBMiss"},
    {25, "LoadStoreTLBMultiHit"}, {26, "LoadStorePrivilege"}, {28, "LoadProhibited"}, {29, "StoreProhibited"},
};

/* mcause of a synchronous exception (RISC-V privileged architecture, table of machine cause values) */
static const cause_name k_mcauses[] = {
    {0, "InstrAddrMisaligned"}, {1, "InstrAccessFault"}, {2, "IllegalInstruction"}, {3, "Breakpoint"}, {4, "LoadAddrMisaligned"}, {5, "LoadAccessFault"},
    {6, "StoreAddrMisaligned"}, {7, "StoreAccessFault"}, {8, "EcallU"}, {9, "EcallS"}, {11, "EcallM"},
};

const char *ew_panic_cause_name(uint32_t cause)
{
    const int riscv = (cause & EW_PANIC_RISCV_FLAG) != 0u;
    const cause_name *t = riscv ? k_mcauses : k_causes;
    const unsigned n = riscv ? (unsigned)(sizeof(k_mcauses) / sizeof(k_mcauses[0])) : (unsigned)(sizeof(k_causes) / sizeof(k_causes[0]));
    unsigned i;

    for (i = 0; i < n; ++i) {
        if (t[i].cause == (cause & ~EW_PANIC_RISCV_FLAG)) {
            return t[i].name;
        }
    }
    return "cause";
}

uint32_t ew_panic_scan_stack(const uint8_t *stack, uint32_t size, const uint32_t *ranges, uint32_t nranges, uint32_t *bt, uint32_t have, uint32_t cap)
{
    uint32_t i, r;

    if (stack == NULL || ranges == NULL || bt == NULL) {
        return have;
    }
    for (i = 0; i + 4u <= size && have < cap; i += 4u) {
        const uint32_t w = (uint32_t)stack[i] | ((uint32_t)stack[i + 1u] << 8) | ((uint32_t)stack[i + 2u] << 16) | ((uint32_t)stack[i + 3u] << 24);

        if ((w & 1u) != 0u || (have != 0u && bt[have - 1u] == w)) {
            continue;
        }
        for (r = 0; r < nranges; ++r) {
            if (w >= ranges[2u * r] && w < ranges[2u * r + 1u]) {
                bt[have++] = w;
                break;
            }
        }
    }
    return have;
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
    snprintf(lines[n++], EW_PANIC_LINE, "task=%s cause=%u %s pc=0x%08x vaddr=0x%08x reset=%s app=%s", task, (unsigned)(in->cause & ~EW_PANIC_RISCV_FLAG),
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
        if (i == 0u && (in->cause & EW_PANIC_RISCV_FLAG) != 0u && used + 8u < EW_PANIC_LINE) {
            used += (size_t)snprintf(p + used, EW_PANIC_LINE - used, " (scan)");
        }
        if (i == 0u && in->corrupted && used + 14u < EW_PANIC_LINE) {
            snprintf(p + used, EW_PANIC_LINE - used, " (corrupted)");
        }
        ++n;
    }
    return n;
}

uint32_t ew_panic_id(const ew_panic_in *in)
{
    uint32_t h = 2166136261u, i;
    const char *s;
    uint32_t words[4];

    if (in == NULL) {
        return 1u;
    }
    words[0] = in->cause;
    words[1] = in->pc;
    words[2] = in->vaddr;
    words[3] = in->depth > EW_PANIC_BT_MAX ? EW_PANIC_BT_MAX : in->depth;
#define EW_FNV_BYTE(b) (h = (h ^ (uint32_t)(unsigned char)(b)) * 16777619u)
    for (s = in->task; s != NULL && *s != '\0'; ++s) {
        EW_FNV_BYTE(*s);
    }
    EW_FNV_BYTE(0);
    for (i = 0; i < 4u; ++i) {
        EW_FNV_BYTE(words[i]);
        EW_FNV_BYTE(words[i] >> 8);
        EW_FNV_BYTE(words[i] >> 16);
        EW_FNV_BYTE(words[i] >> 24);
    }
    for (i = 0; i < words[3]; ++i) {
        EW_FNV_BYTE(in->bt[i]);
        EW_FNV_BYTE(in->bt[i] >> 8);
        EW_FNV_BYTE(in->bt[i] >> 16);
        EW_FNV_BYTE(in->bt[i] >> 24);
    }
    EW_FNV_BYTE(0);
    for (s = in->app_sha; s != NULL && *s != '\0'; ++s) {
        EW_FNV_BYTE(*s);
    }
#undef EW_FNV_BYTE
    return h != 0u ? h : 1u;
}

int ew_panic_same_image(const char *crashed_sha, const char *running_sha)
{
    size_t i;

    if (crashed_sha == NULL || running_sha == NULL || crashed_sha[0] == '\0' || running_sha[0] == '\0') {
        return -1;
    }
    for (i = 0; crashed_sha[i] != '\0' && running_sha[i] != '\0'; ++i) {
        if (crashed_sha[i] != running_sha[i]) {
            return 0;
        }
    }
    return 1;
}
