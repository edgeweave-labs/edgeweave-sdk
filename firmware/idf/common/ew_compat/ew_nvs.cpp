#include "ew_nvs.h"

#include "esp_err.h"
#include "esp_log.h"
#include "nvs_flash.h"

void ew_nvs_start() {
  esp_err_t e = nvs_flash_init();
  if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {      // this version of ESP-IDF cannot read the partition: start with an empty one (what node_core keeps there is rebuilt)
    ESP_LOGW("ew_nvs", "the store is not readable (%s), it starts empty", esp_err_to_name(e));
    e = nvs_flash_erase();
    e = e == ESP_OK ? nvs_flash_init() : e;
  }
  if (e != ESP_OK) {
    ESP_LOGE("ew_nvs", "no store (%s): nothing is remembered, not even what became of the last update", esp_err_to_name(e));
  }
}
