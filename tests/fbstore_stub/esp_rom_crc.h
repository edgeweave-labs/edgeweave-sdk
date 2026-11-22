#ifndef FAKE_ESP_ROM_CRC_H
#define FAKE_ESP_ROM_CRC_H
#include <stdint.h>
#include <stddef.h>
/* 和 ROM 的 esp_rom_crc32_le 同語意：可以分段接續（上一段的結果當下一段的初值） */
uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *buf, uint32_t len);
#endif
