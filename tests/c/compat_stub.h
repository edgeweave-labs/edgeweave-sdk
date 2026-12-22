/* What firmware/idf/common/ew_compat (ew_compat.cpp, ew_nvs.cpp) and the headers of Molt use of ESP-IDF, for tests/c/compat_test.cpp. Every header they include is this one (the Makefile makes a file of each name). */
#pragma once
#include <cstddef>
#include <cstdint>

typedef int esp_err_t;
typedef uint32_t esp_ota_handle_t;
typedef struct esp_partition_t esp_partition_t;
#define ESP_OK 0
#define ESP_FAIL (-1)
#define ESP_ERR_NVS_NO_FREE_PAGES 0x110d
#define ESP_ERR_NVS_NEW_VERSION_FOUND 0x1110
#define RTC_NOINIT_ATTR
#define SOC_RTC_MEM_SUPPORTED 1
void stub_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define ESP_LOGE(tag, ...) stub_log(__VA_ARGS__)
#define ESP_LOGW(tag, ...) stub_log(__VA_ARGS__)
const char *esp_err_to_name(esp_err_t e);
esp_err_t nvs_flash_init();
esp_err_t nvs_flash_erase();
void esp_restart();
