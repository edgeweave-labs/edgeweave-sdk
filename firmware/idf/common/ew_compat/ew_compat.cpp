// 兼容層：node_core 的 platform hook → Molt API，一個 hook 對一個呼叫。沒有 OTA 或 log 的邏輯在這裡：
// 判頭、抹槽、寫入、驗證、切換、回滾、環形緩衝、序號、溢位全在 Molt。
#include "ew_compat.h"

#include <cstddef>
#include <cstdio>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "molt/ota.hpp"
#include "molt/ota_push.hpp"
#include "molt/remote_log.hpp"
#include "molt/reset_reason.hpp"

namespace {

ota::PushUpdate g_push;
int (*g_ota_gate)(void *ctx, char *why, size_t cap) = nullptr;
int (*g_ota_ask)(void *ctx, const char *version, uint32_t size, int confirmed) = nullptr;
// 遠端 log 緩衝放 RTC 記憶體（RTC_NOINIT：重開機、當機、看門狗、深睡都不清；斷電才會丟），所以重開之後 weave device log
// 還讀得到上一次開機的最後幾行。是否採用這塊記憶體（魔術字＋檢查碼）、開機分隔行都是 Molt 的事。
EW_LOG_RING_NO_RTC RTC_NOINIT_ATTR remote_log::PersistentStore<kEwLogRingBytes> g_log_store;

int ota_begin(void *, uint32_t size) { return g_push.begin(size) == ESP_OK ? 0 : -1; }
int ota_write(void *, uint32_t, const uint8_t *data, size_t len) { return g_push.write(data, len) == ESP_OK ? 0 : -1; }
int ota_finish(void *) { return g_push.finish() == ESP_OK ? 0 : -1; }
void ota_abort(void *) { g_push.abort(); }
// 留住了沒有，看 bootloader 的紀錄還是不是「等確認」：這一版 Molt 的 confirm() 不回結果（換成會回結果的版本時，直接用它）。
int ota_mark_valid(void *) {
  ota::PushUpdate::confirm();
  return ota::PushUpdate::status().pending ? -1 : 0;
}
void restart(void *) { esp_restart(); }
int ota_gate(void *ctx, char *why, size_t cap) { return g_ota_gate != nullptr ? g_ota_gate(ctx, why, cap) : 0; }
int ota_ask(void *ctx, const char *version, uint32_t size, int confirmed) { return g_ota_ask != nullptr ? g_ota_ask(ctx, version, size, confirmed) : 0; }
int ota_boot_factory(void *) { return ota::boot_factory() == ESP_OK ? 0 : -1; }
void boot_info(void *, const char **reset, uint32_t *boot) {
  *reset = reset_reason::name();
  *boot = remote_log::boot_count();
}

void ota_info(void *, char *slot, size_t slot_cap, int *pending, char *image, size_t image_cap, int *rejected) {
  const ota::PushUpdate::Status s = ota::PushUpdate::status();
  snprintf(slot, slot_cap, "%s", s.slot.c_str());
  snprintf(image, image_cap, "%s", s.image.empty() ? "unknown" : s.image.c_str());
  *pending = s.pending ? 1 : 0;
  *rejected = s.rejected ? 1 : 0;
}

// node_core 的讀取結果型別和 Molt 的逐欄位同形，這裡只是把指標對過去。
static_assert(sizeof(node_logline) == sizeof(molt_logline) && offsetof(node_logline, seq) == offsetof(molt_logline, seq) &&
                  offsetof(node_logline, off) == offsetof(molt_logline, off) &&
                  offsetof(node_logline, len) == offsetof(molt_logline, len),
              "node_logline must match molt_logline");
static_assert(sizeof(node_logread) == sizeof(molt_logread) && offsetof(node_logread, count) == offsetof(molt_logread, count) &&
                  offsetof(node_logread, epoch) == offsetof(molt_logread, epoch) &&
                  offsetof(node_logread, next) == offsetof(molt_logread, next) &&
                  offsetof(node_logread, dropped) == offsetof(molt_logread, dropped) &&
                  offsetof(node_logread, more) == offsetof(molt_logread, more) &&
                  offsetof(node_logread, reset) == offsetof(molt_logread, reset),
              "node_logread must match molt_logread");

int log_tail(void *, int has_after, uint32_t after, uint32_t epoch, uint32_t max_lines, char *text, size_t text_cap,
             node_logline *lines, uint32_t lines_cap, node_logread *res) {
  return remote_log::read(has_after != 0, after, epoch, max_lines, text, text_cap, reinterpret_cast<molt_logline *>(lines),
                          lines_cap, reinterpret_cast<molt_logread *>(res))
             ? 0
             : -1;
}

}  // namespace

void ew_compat_init() {
  remote_log::install_persistent(g_log_store);
  ota::PushUpdate::report_boot();
}

bool ew_compat_on_trial() { return ota::PushUpdate::status().pending; }

void ew_compat_give_up(const node_platform *plat, const char *why) {
  if (!ew_compat_on_trial()) {
    return;
  }
  ESP_LOGE("ew_compat", "trial: this image cannot start (%s), restarting into the one before it", why);
  if (plat != nullptr && plat->restart != nullptr) {
    plat->restart(plat->ctx);
  } else {
    restart(nullptr);
  }
}

bool ew_compat_ota_active() { return g_push.active(); }
void ew_compat_set_ota_gate(int (*gate)(void *ctx, char *why, size_t cap)) { g_ota_gate = gate; }
void ew_compat_set_ota_ask(int (*ask)(void *ctx, const char *version, uint32_t size, int confirmed)) { g_ota_ask = ask; }
void ew_compat_attach(node_platform *plat) {
  plat->ota_begin = ota_begin;
  plat->ota_write = ota_write;
  plat->ota_finish = ota_finish;
  plat->ota_abort = ota_abort;
  plat->ota_info = ota_info;
  plat->ota_mark_valid = ota_mark_valid;
  plat->restart = restart;
  plat->ota_boot_factory = ota_boot_factory;
  plat->ota_gate = ota_gate;
  plat->ota_ask = ota_ask;
  plat->boot_info = boot_info;
  plat->log_tail = log_tail;
}
