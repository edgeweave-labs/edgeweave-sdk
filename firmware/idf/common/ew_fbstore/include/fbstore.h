#pragma once
/* Persistent store of the panel content: the fbstore partition is cut into 5 slots that are written in turn (wear levelling). A slot = header (magic, sequence, length, CRC) + data.
 * The size of a slot comes from the partition (partition size / 5, rounded down to 4 KB): the 64 KB partition of the 1.54" e-paper board is 5 x 12 KB, the 0xEB000 partition of the
 * E1002 is 5 x 0x2F000 (192,016 bytes hold 800x480x4bit), the 0x78000 partition of the Metalio is 5 x 96 KB.
 * Board layer component, no OTA / Molt in it; all ESP-IDF nodes share it, boards differ only in the partition table.
 *
 * What a put costs (the owner of this is the writer, not the reader of the frame): it erases and writes only the sectors the data needs (ceil((16 + len) / 4096)), one sector at a time with a yield
 * after each, so a put never stalls the flash cache for longer than one sector erase and the touch and display tasks keep running. The newest slot and its sequence are known after the first scan and
 * kept in RAM: a put does not read the partition at all. Whoever calls put should call it from a task that is allowed to take its time (the persistence flush of node_core), never from the
 * path that waits for the panel. */
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
#define FBSTORE_HEADER_BYTES 16u
/* Returns the length; -1 when there is no valid data or it does not fit in cap. The CRC of what is returned is checked as it is read; a slot that fails falls back to the previous one. */
int fbstore_get(void *buf, size_t cap);
/* 0 on success; -1 when len does not fit in a slot or the partition fails (the previous picture is then still the newest one). */
int fbstore_put(const void *buf, size_t len);
/* How many 4 KB sectors a put of len bytes erases and writes: the header and the data, rounded up. Pure. */
unsigned fbstore_sectors_for(size_t len);
/* Forget what is known about the partition (the newest slot and its sequence): the next call scans it again. For code that changed the partition behind this component's back (a factory
 * erase) and for tests. */
void fbstore_rescan(void);
/* The cost of the last successful put, for a debug log line. */
typedef struct {
    unsigned sectors;       /* sectors erased and written */
    uint32_t erase_us;      /* time spent in erase calls */
    uint32_t write_us;      /* time spent in write calls (data and header) */
} fbstore_put_info;
void fbstore_last_put(fbstore_put_info *out);
#ifdef __cplusplus
}
#endif
