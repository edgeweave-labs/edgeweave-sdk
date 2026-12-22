#pragma once
// Debug Mode（sys.debug）的 ESP-IDF 接線（header-only；額度算法在 firmware/ew_system/ew_debugmode.h，
// flash 引擎共用試開機 log 的 ew_triallog）。只有想支援除錯模式的板子 include 它，並在 ew_compat_attach 之後、
// node_init 之前呼叫 ew_debug_log::enable 一次；沒呼叫的板子（和救援映像）不宣告 sys.debug。
//
// 持久化交給板子：Callbacks::load／save 讀寫一包 Persist{ew_db_state, boots, session_boot}（板子自己決定放 NVS 還是別處）；
// 現在時間、接電源與否、電量 percentage 由 Callbacks 給（板子層的電源判定，偵測不到電源給 0＝當用電池）。
// on_applied(enabled) 在開／關後通知板子（例如調 log 等級）：板子自己決定怎麼套用。
//
// 流程：開機先 ew_tl_end_previous 收尾上一段（Hub 下次連上讀得到）；狀態還記得開著就先套用（apply）並繼續記。
// 上一段還沒被 Hub ack 時不開新的一段（開了會取代它——證據先收走，見 kb 規格「已收走就可蓋掉」）；
// 背景 task 每 200 ms tick 額度（接電源暫停、用電池扣）並把遠端 log 的新行泵進 flash（受每小時 sector 上限的閘限制）。
// 計畫內的重開機先把暫存的寫完（包住 plat->restart，和試開機 log 同一個做法）。
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "esp_flash.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

extern "C" {
#include "ew_debugmode.h"
#include "ew_triallog.h"
#include "ew_triallog_node.h"
#include "node_core.h"
}

namespace ew_debug_log {

constexpr uint32_t kPumpMs = 200;
constexpr uint32_t kStackBytes = 3072;

struct Persist {
  ew_db_state db;
  uint32_t boots;
  uint32_t session_boot;
};

struct Callbacks {
  void *ctx = nullptr;
  bool (*load)(void *ctx, Persist *out) = nullptr;        // 回 false＝沒有存過（當全新的）
  void (*save)(void *ctx, const Persist *in) = nullptr;   // 可為 nullptr（不持久化，只活在這次開機）
  int (*on_power)(void *ctx) = nullptr;                   // 1＝判定接電源；nullptr 或回 0＝當用電池（判錯只會提早關）
  int (*batt_pct)(void *ctx) = nullptr;                   // -1＝讀不到；nullptr＝-1
  void (*applied)(void *ctx, int enabled) = nullptr;      // 開／關套用到板子（log 等級等）；可為 nullptr。鎖著時呼叫：只可以問 usb_state、叫醒別的 task
  uint32_t boots = 0;                                     // 這次開機的序號（enable 時板子給，來自 boot_info；0＝不知道）
};

struct State {
  ew_tl tl;
  ew_tl_node_source src;
  SemaphoreHandle_t mu = nullptr;
  uint32_t base = 0;
  ew_db_state db;
  Callbacks cb;
  uint32_t boots = 0;
  uint32_t session_boot = 0;
  int active = 0;            // 這次開機的 ew_tl session 已 begin（還在寫；read 回 present=false）
  uint32_t last_ms = 0;      // 上次 tick 的毫秒
  void (*prev_restart)(void *) = nullptr;
  std::atomic<int> now{-1};  // 給別的 task 看的開關（usb_state）：不必等鎖（抹 flash 時會拿著鎖好幾十毫秒）
};

inline State &state() {
  static State s;
  return s;
}

inline uint32_t now_ms() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }
inline uint32_t now_s() { return now_ms() / 1000u; }

inline int fl_read(void *, uint32_t off, void *buf, size_t len) { return esp_flash_read(nullptr, buf, state().base + off, len) == ESP_OK ? 0 : -1; }
inline int fl_write(void *, uint32_t off, const void *buf, size_t len) { return esp_flash_write(nullptr, buf, state().base + off, len) == ESP_OK ? 0 : -1; }
inline int fl_erase(void *, uint32_t off) { return esp_flash_erase_region(nullptr, state().base + off, EW_TL_SECTOR) == ESP_OK ? 0 : -1; }

// 每小時上限的閘：flush 要抹一個內容 sector 之前問（在 ew_tl 的鎖內呼叫；ew_db_flash_take 顺便記帳，跨重開機靠 persist 的桶）。
inline int erase_gate(void *) {
  State &s = state();
  return ew_db_flash_take(&s.db, now_s());
}

struct Lock {
  Lock() { xSemaphoreTake(state().mu, portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(state().mu); }
};

inline void persist_locked() {
  State &s = state();
  if (s.cb.save != nullptr) {
    Persist p{s.db, s.boots, s.session_boot};
    s.cb.save(s.cb.ctx, &p);
  }
  s.db.dirty = 0;
}

// 開關變了（或開機讀回來）：先公布，再套用到板子
inline void apply_locked() {
  State &s = state();
  s.now.store(!s.db.enabled ? -1 : (s.db.usb ? 1 : 0));
  if (s.cb.applied != nullptr) {
    s.cb.applied(s.cb.ctx, s.db.enabled);
  }
}

inline int batt_pct_locked() {
  State &s = state();
  return s.cb.batt_pct != nullptr ? s.cb.batt_pct(s.cb.ctx) : -1;
}

inline void tick_locked() {
  State &s = state();
  const uint32_t now = now_ms();
  const uint32_t dt_s = (now - s.last_ms) / 1000u;
  if (dt_s == 0u) {
    return;
  }
  s.last_ms += dt_s * 1000u;
  const int ev = ew_db_tick(&s.db, dt_s, s.cb.on_power != nullptr && s.cb.on_power(s.cb.ctx) != 0, batt_pct_locked());
  if (ev == EW_DB_EXPIRED_BUDGET || ev == EW_DB_EXPIRED_LOW_BATTERY) {
    apply_locked();
    ESP_LOGI("debugmode", "debug mode closed itself (%s)", ev == EW_DB_EXPIRED_LOW_BATTERY ? "battery_budget low_battery" : "battery_budget");
  }
  if (s.db.dirty) {
    persist_locked();
  }
}

inline void begin_if_needed_locked() {
  State &s = state();
  ew_tl_page pg;
  char scratch[64];
  if (!s.db.enabled || s.active) {
    return;
  }
  if (ew_tl_read(&s.tl, 0, scratch, sizeof(scratch), &pg) == 1) {
    return;                                    // 上一段還在等 Hub 收走：先不開新的把它蓋掉
  }
  if (ew_tl_begin(&s.tl, "debug", "debuglog", now_ms()) == 0) {
    s.active = 1;
    s.session_boot = s.boots;
    persist_locked();
  }
}

inline void task(void *) {
  for (;;) {
    {
      Lock l;
      State &s = state();
      tick_locked();
      begin_if_needed_locked();
      if (s.db.enabled && s.active) {
        ew_tl_pump(&s.tl, now_ms(), ew_tl_node_source_read, &s.src, 0);
      }
    }
    vTaskDelay(pdMS_TO_TICKS(kPumpMs));
  }
}

inline int debug_status(void *, node_debug_status *out) {
  Lock l;
  State &s = state();
  tick_locked();
  memset(out, 0, sizeof(*out));
  out->enabled = s.db.enabled;
  out->usb = s.db.usb;
  out->on_power = s.cb.on_power != nullptr && s.cb.on_power(s.cb.ctx) != 0;
  out->budget_left_min = ew_db_left_minutes(&s.db);
  if (s.db.have_opener) {
    out->have_opener = 1;
    memcpy(out->by, s.db.by, sizeof(out->by));
    memcpy(out->from, s.db.from, sizeof(out->from));
    out->at = s.db.opened_at_s;
  }
  return 0;
}

inline int debug_enable(void *, int32_t minutes, const char *by, const char *from, uint32_t *left_min) {
  Lock l;
  State &s = state();
  tick_locked();
  if (ew_db_enable(&s.db, minutes, by, from, now_s()) == 0u) {
    return -1;
  }
  *left_min = ew_db_left_minutes(&s.db);
  begin_if_needed_locked();
  persist_locked();
  apply_locked();
  ESP_LOGI("debugmode", "debug mode on by %s via %s, battery budget %u min", by, from, static_cast<unsigned>(*left_min));
  return 0;
}

inline int debug_disable(void *, const char *by, const char *from) {
  Lock l;
  State &s = state();
  tick_locked();
  (void)ew_db_disable(&s.db, by, from, now_s());
  persist_locked();
  apply_locked();
  ESP_LOGI("debugmode", "debug mode off by %s via %s", by, from);
  return 0;
}

inline int debug_read(void *, uint32_t offset, char *text, size_t cap, node_debug_log *out) {
  Lock l;
  State &s = state();
  tick_locked();
  ew_tl_page pg;
  const int rc = ew_tl_read(&s.tl, offset, text, cap, &pg);
  if (rc != 1) {
    return rc;
  }
  memset(out, 0, sizeof(*out));
  out->id = pg.id;
  out->boot = s.session_boot;
  out->size = pg.size;
  out->omitted = pg.omitted;
  out->len = pg.len;
  out->next = pg.next;
  out->more = pg.more;
  return 1;
}

inline int debug_ack(void *, uint32_t id) {
  Lock l;
  return ew_tl_ack(&state().tl, id);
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

// 電源政策讀的「除錯中」：板子在組 ew_power_input 時問這裡（和 keep_awake 同一層的輸入）。
inline int debug_active() {
  Lock l;
  return state().db.enabled;
}

// 除錯模式現在的開關，任何 task 都可以問、不等鎖：-1＝關著、0＝開著但只有紀錄（從主機打開的）、1＝USB 線上的電腦也可以控制這台（在裝置上打開的；ew_debugmode.h）。
inline int usb_state() { return state().now.load(); }

// flash 上 [flash_offset, flash_offset + size) 這一塊拿來存除錯 log。plat 要已經過 ew_compat_attach（要它的 log_tail、restart）。
// 回 false＝這塊區域不合規格或 flash 起不來：什麼都沒接，這個板子就不宣告 sys.debug。
inline bool enable(node_platform *plat, uint32_t flash_offset, uint32_t size, const Callbacks &cb) {
  State &s = state();
  if (plat == nullptr || plat->log_tail == nullptr || plat->restart == nullptr) {
    return false;
  }
  s.mu = xSemaphoreCreateMutex();
  if (s.mu == nullptr) {
    return false;
  }
  s.base = flash_offset;
  s.cb = cb;
  ew_tl_flash fl = {nullptr, fl_read, fl_write, fl_erase, size, erase_gate};
  if (ew_tl_init(&s.tl, &fl) != 0) {
    ESP_LOGW("debugmode", "the debug log region is not usable (size %u), not kept", static_cast<unsigned>(size));
    return false;
  }
  Persist saved{};
  ew_db_init(&s.db, nullptr);
  s.boots = cb.boots;
  s.session_boot = 0;
  if (cb.load != nullptr && cb.load(cb.ctx, &saved)) {
    ew_db_init(&s.db, &saved.db);
    s.session_boot = saved.session_boot;
    if (s.boots == 0u) {
      s.boots = saved.boots + 1u;              // 板子沒給這次的 boots 就用上次存的＋1（只給 log 段落編號用）
    }
  }
  const char *reset = "";
  uint32_t boot = 0;
  if (plat->boot_info != nullptr) {
    plat->boot_info(plat->ctx, &reset, &boot);
    if (s.boots == 0u && boot != 0u) {
      s.boots = boot;
    }
  }
  (void)ew_tl_end_previous(&s.tl, reset);      // 上一段在這次開機收尾，Hub 下次連上讀得到
  s.src.log_tail = plat->log_tail;
  s.src.ctx = plat->ctx;
  s.last_ms = now_ms();
  s.prev_restart = plat->restart;
  plat->restart = restart;
  plat->debug_status = debug_status;
  plat->debug_enable = debug_enable;
  plat->debug_disable = debug_disable;
  plat->debug_read = debug_read;
  plat->debug_ack = debug_ack;
  xTaskCreate(task, "debug_log", kStackBytes, nullptr, tskIDLE_PRIORITY + 1, nullptr);
  if (s.db.enabled) {
    begin_if_needed_locked();
    apply_locked();                            // 重開機後還記得開著：套用到板子（例如 log 等級）
    ESP_LOGI("debugmode", "debug mode resumed after reboot (by %s via %s)", s.db.by, s.db.from);
  }
  return true;
}

}  // namespace ew_debug_log
