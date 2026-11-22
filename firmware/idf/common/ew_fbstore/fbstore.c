#include "fbstore.h"

#include <string.h>

#include "esp_partition.h"
#include "esp_rom_crc.h"

#define SLOTS 5u
#define SECTOR 0x1000u
#define MAGIC 0x45574642u /* "EWFB" */
#define CHUNK 256u        /* 驗 CRC 時分塊讀：槽可以大到 192KB，不能整個讀進 RAM */

typedef struct {
    uint32_t magic;
    uint32_t seq;
    uint32_t len;
    uint32_t crc;
} slot_head;

static const esp_partition_t *part(void)
{
    static const esp_partition_t *p;
    if (p == NULL) {
        p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "fbstore");
    }
    return p;
}

/* 一個槽的大小：分區 ÷ 5，捨去到磁區（4KB）的倍數 */
static uint32_t slot_bytes(const esp_partition_t *p) { return (p->size / SLOTS) & ~(SECTOR - 1u); }

/* 槽 i 的資料 CRC 對不對（分塊讀，不佔大塊 RAM） */
static int crc_ok(const esp_partition_t *p, uint32_t i, const slot_head *h)
{
    uint8_t tmp[CHUNK];
    uint32_t crc = 0, done = 0;

    while (done < h->len) {
        uint32_t n = h->len - done < CHUNK ? h->len - done : CHUNK;

        if (esp_partition_read(p, i * slot_bytes(p) + sizeof(*h) + done, tmp, n) != ESP_OK) {
            return 0;
        }
        crc = esp_rom_crc32_le(crc, tmp, n);
        done += n;
    }
    return crc == h->crc;
}

/* 找序號最大而且資料完整的槽；回傳槽號或 -1，並回傳它的序號與標頭。next_free＝下一個要寫的槽。 */
static int newest(const esp_partition_t *p, uint32_t *seq_out, slot_head *head_out, uint32_t *next_free)
{
    slot_head heads[SLOTS];
    uint32_t cand = 0, i;
    int best = -1;
    uint32_t best_seq = 0;

    *next_free = 0;
    for (i = 0; i < SLOTS; ++i) {
        slot_head *h = &heads[i];

        if (esp_partition_read(p, i * slot_bytes(p), h, sizeof(*h)) == ESP_OK && h->magic == MAGIC &&
            h->len <= slot_bytes(p) - sizeof(*h)) {
            cand |= 1u << i;
        }
    }
    while (cand != 0u) {   /* 由新到舊試：最新的那個資料壞了（寫到一半斷電）就退回前一個 */
        int pick = -1;

        for (i = 0; i < SLOTS; ++i) {
            if ((cand & (1u << i)) && (pick < 0 || (int32_t)(heads[i].seq - heads[pick].seq) > 0)) {
                pick = (int)i;
            }
        }
        if (crc_ok(p, (uint32_t)pick, &heads[pick])) {
            best = pick;
            best_seq = heads[pick].seq;
            *head_out = heads[pick];
            break;
        }
        cand &= ~(1u << (uint32_t)pick);
    }
    *seq_out = best_seq;
    *next_free = best < 0 ? 0u : ((uint32_t)best + 1u) % SLOTS;
    return best;
}

int fbstore_get(void *buf, size_t cap)
{
    const esp_partition_t *p = part();
    slot_head h;
    uint32_t seq, nx;
    int slot;

    if (p == NULL) {
        return -1;
    }
    slot = newest(p, &seq, &h, &nx);
    if (slot < 0 || h.len > cap) {
        return -1;
    }
    if (esp_partition_read(p, (uint32_t)slot * slot_bytes(p) + sizeof(h), buf, h.len) != ESP_OK) {
        return -1;
    }
    return (int)h.len;
}

int fbstore_put(const void *buf, size_t len)
{
    const esp_partition_t *p = part();
    slot_head h, old;
    uint32_t seq, slot;

    if (p == NULL || len > slot_bytes(p) - sizeof(h)) {
        return -1;
    }
    (void)newest(p, &seq, &old, &slot);
    h.magic = 0xffffffffu;               /* 標頭最後才寫：寫到一半斷電，這個槽不會被當成有效 */
    h.seq = seq + 1u;
    h.len = (uint32_t)len;
    h.crc = esp_rom_crc32_le(0, (const uint8_t *)buf, len);
    if (esp_partition_erase_range(p, slot * slot_bytes(p), slot_bytes(p)) != ESP_OK ||
        esp_partition_write(p, slot * slot_bytes(p) + sizeof(h), buf, len) != ESP_OK) {
        return -1;
    }
    h.magic = MAGIC;
    return esp_partition_write(p, slot * slot_bytes(p), &h, sizeof(h)) == ESP_OK ? 0 : -1;
}
