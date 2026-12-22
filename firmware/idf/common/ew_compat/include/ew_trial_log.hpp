#pragma once
// 試開機的 log 的 ESP-IDF 接線（header-only；可攜的部分是 firmware/ew_system/ew_triallog.c，格式、寫入量、壽命的算法都在那裡的標頭）。
// 只有想留這份證據的板子 include 它，並在 ew_compat_attach 之後、node_init 之前呼叫 ew_trial_log::enable 一次；沒呼叫的板子（和救援映像）什麼都不多：
// node_core 沒有 trial_read／trial_ack 就不把 sys.firmware 的 trial_log／ack_trial_log 宣告給 Hub。
//
// 流程：
//   1. 開機：上一次試開機若沒被標成有效、沒結束過，現在這次開機的重置原因就是它的結局（ew_tl_end_previous）。
//   2. 這次開機是試用（ota_info 的 pending：新映像、還沒被標成有效）：開一份新的（ew_tl_begin），起一個低優先權的背景 task，每 200 ms 把遠端 log（RTC 的 4 KB 環形緩衝，
//      量大時幾百毫秒就被蓋掉）新增的行存進 flash（ew_tl_pump；一次最多寫掉暫存的整頁，受權杖桶限制）。
//   3. 映像被標成有效（ota_mark_valid）：先取消 bootloader 的回滾，成功了才寫「有效」章；之後 task 自己結束，一個位元組都不再寫。寫不成＝還在試用，log 繼續記（它就是退回之後要看的證據）。
//      兩步之間斷電：下一次開機跑的是同一個映像、已經不是試用，ew_tl_running_valid 認得出來、作廢那一份，不會留下看起來像失敗的證據。
//   4. 計畫內的重開機（plat->restart，例如 Hub 要求的 sys.firmware.restart）：先把暫存的 log 寫完（無視額度）。當機、看門狗、斷電不經過這裡：最後不到一個 page 與暫存的行會遺失。
//   5. 沒被標成有效就重開機（連不上 Wi-Fi 或 Hub、斷電、逾時），bootloader 退回的舊版開機讀得到：trial_read／trial_ack 接到 node_core，Hub 存好才 ack。
// 所有對 ew_tl 的存取都在同一把互斥鎖下（背景 task、網路 task 的 RPC、mark_valid）。flash 用 esp_flash 直接讀寫寫那塊區域（分區表上可以沒有它：已出貨裝置的分區表不能 OTA 更新）。
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "esp_app_desc.h"
#include "esp_flash.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

extern "C" {
#include "ew_triallog.h"
#include "ew_triallog_node.h"
#include "node_core.h"
}

namespace ew_trial_log {

constexpr uint32_t kPumpMs = 200;       // 背景 task 的間隔：遠端 log 的環形緩衝只有 4 KB，開機時 Wi-Fi 的行一秒可以有 2 KB 以上
constexpr uint32_t kStackBytes = 3072;  // pump 的最深路徑：ew_tl_node_source_read（40 行的索引 320 B）＋ flush 的 page 暫存 256 B，加 esp_flash 的呼叫

struct State {
  ew_tl tl;
  ew_tl_node_source src;
  SemaphoreHandle_t mu = nullptr;
  uint32_t base = 0;
  void (*prev_restart)(void *) = nullptr;
  int (*prev_mark_valid)(void *) = nullptr;
};

inline State &state() {
  static State s;
  return s;
}

inline uint32_t now_ms() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

inline int fl_read(void *, uint32_t off, void *buf, size_t len) { return esp_flash_read(nullptr, buf, state().base + off, len) == ESP_OK ? 0 : -1; }
inline int fl_write(void *, uint32_t off, const void *buf, size_t len) { return esp_flash_write(nullptr, buf, state().base + off, len) == ESP_OK ? 0 : -1; }
inline int fl_erase(void *, uint32_t off) { return esp_flash_erase_region(nullptr, state().base + off, EW_TL_SECTOR) == ESP_OK ? 0 : -1; }

struct Lock {
  Lock() { xSemaphoreTake(state().mu, portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(state().mu); }
};

inline void task(void *) {
  for (;;) {
    {
      Lock l;
      State &s = state();
      if (!s.tl.active) {
        break;
      }
      ew_tl_pump(&s.tl, now_ms(), ew_tl_node_source_read, &s.src, 0);
    }
    vTaskDelay(pdMS_TO_TICKS(kPumpMs));
  }
  vTaskDelete(nullptr);
}

inline int trial_read(void *, uint32_t offset, char *text, size_t cap, node_trial *out) {
  Lock l;
  return ew_tl_node_read(&state().tl, offset, text, cap, out);
}

inline int trial_ack(void *, uint32_t id) {
  Lock l;
  return ew_tl_node_ack(&state().tl, id);
}

inline int mark_valid(void *ctx) {
  State &s = state();
  const int rc = s.prev_mark_valid(ctx);
  if (rc == 0) {
    Lock l;
    ew_tl_validate(&s.tl);                                      // 留住了才作廢 log（見上面第 3 點）
  }
  return rc;
}

inline void restart(void *ctx) {
  State &s = state();
  {
    Lock l;
    ew_tl_pump(&s.tl, now_ms(), ew_tl_node_source_read, &s.src, 1);   // 計畫內的重開機：剩下的寫完
  }
  if (s.prev_restart != nullptr) {
    s.prev_restart(ctx);
  }
}

// flash 上 [flash_offset, flash_offset + size) 這一塊拿來存（EW_TL_SECTOR 的整數倍、至少 EW_TL_MIN_SECTORS 個 sector、不和任何分區重疊）。
// plat 要已經過 ew_compat_attach（要它的 log_tail、ota_info、boot_info、ota_mark_valid、restart）。回 false＝這塊區域不合規格或 flash 起不來：什麼都沒接，這個板子就不宣告試開機的方法。
inline bool enable(node_platform *plat, uint32_t flash_offset, uint32_t size) {
  static const char *kTag = "triallog";
  State &s = state();
  if (plat == nullptr || plat->log_tail == nullptr || plat->ota_info == nullptr || plat->ota_mark_valid == nullptr || plat->restart == nullptr) {
    return false;
  }
  s.mu = xSemaphoreCreateMutex();
  if (s.mu == nullptr) {
    return false;
  }
  s.base = flash_offset;
  ew_tl_flash fl = {nullptr, fl_read, fl_write, fl_erase, size};
  if (ew_tl_init(&s.tl, &fl) != 0) {
    ESP_LOGW(kTag, "the trial log region is not usable (size %u), not kept", static_cast<unsigned>(size));
    return false;
  }
  const char *reset = "";
  uint32_t boot = 0;
  if (plat->boot_info != nullptr) {
    plat->boot_info(plat->ctx, &reset, &boot);
  }
  char slot[24], image[40], sha[65] = {0}, app[EW_TL_APP] = {0};
  int pending = 0, rejected = 0;
  plat->ota_info(plat->ctx, slot, sizeof(slot), &pending, image, sizeof(image), &rejected);
  esp_app_get_elf_sha256(sha, sizeof(sha));
  snprintf(app, sizeof(app), "%.8s", sha);
  if (pending == 0) {
    (void)ew_tl_running_valid(&s.tl, app);
  }
  const int evidence = ew_tl_end_previous(&s.tl, reset);
  s.src.log_tail = plat->log_tail;
  s.src.ctx = plat->ctx;
  if (pending != 0) {
    const esp_app_desc_t *desc = esp_app_get_description();
    if (ew_tl_begin(&s.tl, desc != nullptr ? desc->version : "", app, now_ms()) == 0) {
      xTaskCreate(task, "trial_log", kStackBytes, nullptr, tskIDLE_PRIORITY + 1, nullptr);
      ESP_LOGI(kTag, "trial boot: this boot's log is kept in flash until the image is marked valid");
    }
  } else if (evidence != 0) {
    ESP_LOGI(kTag, "the log of a trial boot that never became valid is kept until the Hub has saved it");
  }
  s.prev_restart = plat->restart;
  s.prev_mark_valid = plat->ota_mark_valid;
  plat->restart = restart;
  plat->ota_mark_valid = mark_valid;
  plat->trial_read = trial_read;
  plat->trial_ack = trial_ack;
  return true;
}

}  // namespace ew_trial_log
