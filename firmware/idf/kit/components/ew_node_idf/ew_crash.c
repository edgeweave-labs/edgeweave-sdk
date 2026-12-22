/* The core dump in flash as sys.firmware.last_crash and ack_crash, on both architectures (firmware/ew_system/panic_record.h: what the lines look like). The partition is the only owner of the evidence: nothing is
 * erased before the Hub said that it has it. */
#include "ew_node_priv.h"

#include "sdkconfig.h"

#if EW_BOARD_OTA && CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH && CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF
#include <stdio.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_core_dump.h"
#include "esp_heap_caps.h"
#include "panic_record.h"
#include "soc/soc.h"

typedef struct {
    esp_core_dump_summary_t sum;                 /* too large for a stack */
    ew_panic_in in;                              /* points into sum and sha */
    char sha[12];
} dump;

/* 1: *d is filled; 0: there is no usable dump; -1: there is one and it cannot be read. */
static int read_dump(dump *d)
{
    size_t addr = 0u, size = 0u;

    if (esp_core_dump_image_get(&addr, &size) != ESP_OK || esp_core_dump_image_check() != ESP_OK) {
        return 0;
    }
    if (esp_core_dump_get_summary(&d->sum) != ESP_OK) {
        return -1;
    }
    memset(&d->in, 0, sizeof(d->in));
    d->in.task = d->sum.exc_task;
    d->in.pc = d->sum.exc_pc;
#if CONFIG_IDF_TARGET_ARCH_XTENSA
    d->in.cause = d->sum.ex_info.exc_cause;
    d->in.vaddr = d->sum.ex_info.exc_vaddr;
    d->in.corrupted = d->sum.exc_bt_info.corrupted ? 1 : 0;
    for (d->in.depth = 0u; d->in.depth < d->sum.exc_bt_info.depth && d->in.depth < EW_PANIC_BT_MAX; ++d->in.depth) {
        d->in.bt[d->in.depth] = d->sum.exc_bt_info.bt[d->in.depth];
    }
#else
    {   /* no unwound backtrace in this dump: the pc, the return address, and the words of the stack that point into code. The regions of the chip, not of this image: the dump may be another image's */
        const uint32_t code[] = {SOC_IROM_LOW, SOC_IROM_HIGH, SOC_IRAM_LOW, SOC_IRAM_HIGH};

        d->in.cause = EW_PANIC_RISCV(d->sum.ex_info.mcause);
        d->in.vaddr = d->sum.ex_info.mtval;
        d->in.bt[0] = d->sum.exc_pc;
        d->in.bt[1] = d->sum.ex_info.ra;
        d->in.depth = ew_panic_scan_stack(d->sum.exc_bt_info.stackdump, d->sum.exc_bt_info.dump_size, code, 2u, d->in.bt, 2u, EW_PANIC_BT_MAX);
    }
#endif
    snprintf(d->sha, sizeof(d->sha), "%.8s", (const char *)d->sum.app_elf_sha256);
    d->in.app_sha = d->sha;
    return 1;
}

static dump *take(void)
{
    dump *d = heap_caps_malloc(sizeof(*d), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    return d != NULL ? d : heap_caps_malloc(sizeof(*d), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

static int crash_last(void *ctx, node_crash *out)
{
    dump *d = take();
    int rc;

    (void)ctx;
    if (d == NULL) {
        return -1;
    }
    rc = read_dump(d);
    if (rc == 1) {
        char running[12];

        esp_app_get_elf_sha256(running, sizeof(running));
        running[8] = '\0';
        out->id = ew_panic_id(&d->in);
        out->same_image = ew_panic_same_image(d->sha, running);
        out->count = (uint32_t)ew_panic_format(&d->in, out->lines, NODE_CRASH_LINES);
    }
    heap_caps_free(d);
    return rc;
}

static int crash_ack(void *ctx, uint32_t id)
{
    dump *d = take();
    int rc;

    (void)ctx;
    if (d == NULL) {
        return -1;
    }
    rc = read_dump(d);
    if (rc == 1) {
        rc = ew_panic_id(&d->in) != id ? 0 : esp_core_dump_image_erase() == ESP_OK ? 1 : -1;       /* another id: the device crashed again since the Hub read it */
    }
    heap_caps_free(d);
    return rc;
}

_Static_assert(NODE_CRASH_LINES == EW_PANIC_LINES && NODE_CRASH_LINE == EW_PANIC_LINE, "node_crash holds what ew_panic_format writes");

void ew_crash_attach(node_platform *plat)
{
    plat->crash_last = crash_last;
    plat->crash_ack = crash_ack;
}
#else
void ew_crash_attach(node_platform *plat) { (void)plat; }
#endif
