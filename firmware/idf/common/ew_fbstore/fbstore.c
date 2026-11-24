#include "fbstore.h"

#include <string.h>

#include "esp_log.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define SLOTS 5u
#define SECTOR 0x1000u
#define MAGIC 0x45574642u /* "EWFB" */
#define CHUNK 256u        /* the CRC is checked in chunks: a slot can be as big as 192 KB, it does not go through RAM in one piece */

typedef struct {
    uint32_t magic;
    uint32_t seq;
    uint32_t len;
    uint32_t crc;
} slot_head;

/* What is known about the partition after the first scan; every put keeps it up to date, so a put never has to read the partition. */
static struct {
    int known;              /* 0: the next call scans */
    int newest;             /* slot of the newest valid picture, -1 = none */
    slot_head head;         /* its header */
    uint32_t next_free;     /* the slot the next put writes */
} K;
static fbstore_put_info LAST;

static const esp_partition_t *part(void)
{
    static const esp_partition_t *p;
    if (p == NULL) {
        p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "fbstore");
    }
    return p;
}

/* Size of a slot: the partition / 5, rounded down to a sector (4 KB) */
static uint32_t slot_bytes(const esp_partition_t *p) { return (p->size / SLOTS) & ~(SECTOR - 1u); }

unsigned fbstore_sectors_for(size_t len)
{
    return (unsigned)((len + sizeof(slot_head) + SECTOR - 1u) / SECTOR);
}

void fbstore_rescan(void) { K.known = 0; }

void fbstore_last_put(fbstore_put_info *out) { *out = LAST; }

/* Is the data CRC of slot i right (read in chunks, no big RAM block) */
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

/* Find the valid slot with the highest sequence and fill K. */
static void scan(const esp_partition_t *p)
{
    slot_head heads[SLOTS];
    uint32_t cand = 0, i;

    K.newest = -1;
    K.next_free = 0;
    memset(&K.head, 0, sizeof(K.head));
    for (i = 0; i < SLOTS; ++i) {
        slot_head *h = &heads[i];

        if (esp_partition_read(p, i * slot_bytes(p), h, sizeof(*h)) == ESP_OK && h->magic == MAGIC &&
            h->len <= slot_bytes(p) - sizeof(*h)) {
            cand |= 1u << i;
        }
    }
    while (cand != 0u) {   /* from the newest to the oldest: when the newest has bad data (power lost in the middle of a write) fall back to the one before */
        int pick = -1;

        for (i = 0; i < SLOTS; ++i) {
            if ((cand & (1u << i)) && (pick < 0 || (int32_t)(heads[i].seq - heads[pick].seq) > 0)) {
                pick = (int)i;
            }
        }
        if (crc_ok(p, (uint32_t)pick, &heads[pick])) {
            K.newest = pick;
            K.head = heads[pick];
            break;
        }
        cand &= ~(1u << (uint32_t)pick);
    }
    K.next_free = K.newest < 0 ? 0u : ((uint32_t)K.newest + 1u) % SLOTS;
    K.known = 1;
}

int fbstore_get(void *buf, size_t cap)
{
    const esp_partition_t *p = part();
    int attempt;

    if (p == NULL) {
        return -1;
    }
    for (attempt = 0; attempt < 2; ++attempt) {
        if (!K.known) {
            scan(p);
        }
        if (K.newest < 0 || K.head.len > cap) {
            return -1;
        }
        if (esp_partition_read(p, (uint32_t)K.newest * slot_bytes(p) + sizeof(slot_head), buf, K.head.len) != ESP_OK) {
            return -1;
        }
        if (esp_rom_crc32_le(0, (const uint8_t *)buf, K.head.len) == K.head.crc) {
            return (int)K.head.len;
        }
        K.known = 0;   /* what the scan trusted does not match any more (a bit rotted since): scan again, which falls back to the previous slot */
    }
    return -1;
}

int fbstore_put(const void *buf, size_t len)
{
    const esp_partition_t *p = part();
    const uint8_t *src = (const uint8_t *)buf;
    slot_head h;
    uint32_t base, sector, sectors, done = 0;
    uint64_t t0;

    if (p == NULL || len > slot_bytes(p) - sizeof(h)) {
        return -1;
    }
    if (!K.known) {
        scan(p);
    }
    h.magic = 0xffffffffu;               /* the header is written last: when the power fails in the middle, this slot is never taken for a valid one */
    h.seq = K.head.seq + 1u;
    h.len = (uint32_t)len;
    h.crc = esp_rom_crc32_le(0, src, len);
    base = K.next_free * slot_bytes(p);
    sectors = fbstore_sectors_for(len);
    memset(&LAST, 0, sizeof(LAST));
    for (sector = 0; sector < sectors; ++sector) {
        /* sector 0 starts with the header, the data follows it; every later sector is data only */
        const uint32_t room = sector == 0u ? SECTOR - (uint32_t)sizeof(h) : SECTOR;
        const uint32_t n = len - done < room ? (uint32_t)(len - done) : room;
        const uint32_t at = base + sector * SECTOR + (sector == 0u ? (uint32_t)sizeof(h) : 0u);

        t0 = (uint64_t)esp_timer_get_time();
        if (esp_partition_erase_range(p, base + sector * SECTOR, SECTOR) != ESP_OK) {
            return -1;
        }
        LAST.erase_us += (uint32_t)((uint64_t)esp_timer_get_time() - t0);
        if (n != 0u) {
            t0 = (uint64_t)esp_timer_get_time();
            if (esp_partition_write(p, at, src + done, n) != ESP_OK) {
                return -1;
            }
            LAST.write_us += (uint32_t)((uint64_t)esp_timer_get_time() - t0);
        }
        done += n;
        vTaskDelay(1);                   /* one sector at a time: the flash cache is stalled for one sector erase, not for the whole slot */
    }
    t0 = (uint64_t)esp_timer_get_time();
    h.magic = MAGIC;
    if (esp_partition_write(p, base, &h, sizeof(h)) != ESP_OK) {
        return -1;
    }
    LAST.write_us += (uint32_t)((uint64_t)esp_timer_get_time() - t0);
    LAST.sectors = sectors;
    ESP_LOGI("fbstore", "put %u bytes: %u sectors, erase %u ms, write %u ms", (unsigned)len, sectors, (unsigned)(LAST.erase_us / 1000u), (unsigned)(LAST.write_us / 1000u));
    K.newest = (int)K.next_free;         /* the new picture is the newest; a failed put above leaves this untouched: the previous picture is still the newest one */
    K.head = h;
    K.next_free = (K.next_free + 1u) % SLOTS;
    return 0;
}
