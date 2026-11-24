/* 假的分區（記憶體）：可以指定分區大小、在第 N 次寫入失敗（模擬寫到一半斷電）、弄壞某個位元組。 */
#include <stdlib.h>
#include <string.h>

#include "esp_partition.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_rom_crc.h"

static esp_partition_t P;
static uint8_t *MEM;
static int fail_after = -1; /* 再寫幾次之後的那一次失敗；-1＝不失敗 */
static int erases, writes, yields, reads;   /* counters: fbstore erases only the sectors it needs, writes sector by sector and yields between sectors */
static uint32_t erased_mask[256];    /* sectors that were erased (sector number < 256*32) */
static uint64_t clock_us;            /* fake esp_timer: an erased sector costs 45 ms, a write 1 ms (the order of magnitude of real flash), nothing else moves it */

void fake_reset(uint32_t size)
{
    free(MEM);
    MEM = malloc(size);
    memset(MEM, 0xff, size);
    P.size = size;
    fail_after = -1;
    erases = writes = yields = reads = 0;
    memset(erased_mask, 0, sizeof(erased_mask));
    clock_us = 0;
}
int fake_erases(void) { return erases; }
int fake_writes(void) { return writes; }
int fake_yields(void) { return yields; }
int fake_reads(void) { return reads; }
int fake_sector_erased(uint32_t sector) { return (erased_mask[sector / 32u] >> (sector % 32u)) & 1u; }
uint64_t esp_timer_get_time(void) { return clock_us; }
void vTaskDelay(unsigned ticks) { (void)ticks; ++yields; }

void fake_fail_write_after(int n) { fail_after = n; }
void fake_corrupt(uint32_t off) { MEM[off] ^= 0x5a; }
uint32_t fake_peek(uint32_t off) { return MEM[off]; }
void fake_poke(uint32_t off, const uint8_t *src, uint32_t n) { memcpy(MEM + off, src, n); }   /* 繞過 flash 規則直接放內容（造舊版寫出來的槽） */

const esp_partition_t *esp_partition_find_first(esp_partition_type_t type, esp_partition_subtype_t subtype, const char *label)
{
    (void)type; (void)subtype;
    return label != NULL && strcmp(label, "fbstore") == 0 && MEM != NULL ? &P : NULL;
}

esp_err_t esp_partition_read(const esp_partition_t *p, size_t off, void *dst, size_t n)
{
    if (off + n > p->size) { return ESP_FAIL; }
    ++reads;
    memcpy(dst, MEM + off, n);
    return ESP_OK;
}

esp_err_t esp_partition_write(const esp_partition_t *p, size_t off, const void *src, size_t n)
{
    size_t i;

    if (off + n > p->size) { return ESP_FAIL; }
    if (fail_after == 0) { return ESP_FAIL; }
    if (fail_after > 0) { --fail_after; }
    ++writes;
    clock_us += 1000u;
    for (i = 0; i < n; ++i) { MEM[off + i] &= ((const uint8_t *)src)[i]; }   /* flash 只能把 1 寫成 0 */
    return ESP_OK;
}

esp_err_t esp_partition_erase_range(const esp_partition_t *p, size_t off, size_t n)
{
    if (off % 4096 != 0 || n % 4096 != 0 || off + n > p->size) { return ESP_FAIL; }   /* 要整個磁區 */
    memset(MEM + off, 0xff, n);
    erases += (int)(n / 4096u);
    clock_us += 45000u * (n / 4096u);
    {
        size_t k;

        for (k = 0; k < n / 4096u; ++k) {
            const size_t sec = off / 4096u + k;
            erased_mask[sec / 32u] |= 1u << (sec % 32u);
        }
    }
    return ESP_OK;
}

uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *buf, uint32_t len)
{
    uint32_t i;
    int b;

    crc = ~crc;
    for (i = 0; i < len; ++i) {
        crc ^= buf[i];
        for (b = 0; b < 8; ++b) { crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : crc >> 1; }
    }
    return ~crc;
}
