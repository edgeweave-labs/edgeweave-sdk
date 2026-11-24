#ifndef FAKE_ESP_TIMER_H
#define FAKE_ESP_TIMER_H
#include <stdint.h>
/* Fake microsecond timer: fake_partition.c makes erasing and writing "take time" (45 ms per erased sector, 1 ms per write), so tests can check erase_us and write_us. */
uint64_t esp_timer_get_time(void);
#endif
