// 兼容層：node_core 的 platform hook → Molt API，一個 hook 對一個呼叫。沒有 OTA 或 log 的邏輯在這裡：
// 判頭、抹槽、寫入、驗證、切換、回滾、環形緩衝、序號、溢位全在 Molt。
#include "ew_compat.h"

#include <cstddef>
#include <cstdio>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "ew_nvs.h"
#include "molt/ota.hpp"
#include "molt/ota_push.hpp"
#include "molt/remote_log.hpp"
#include "molt/reset_reason.hpp"

namespace {

molt::ota::PushUpdate g_push;
bool g_unfit = false;      // 這次重開機是映像自己的判決（ew_compat_give_up），不是一般的重開機
int (*g_ota_gate)(void *ctx, char *why, size_t cap) = nullptr;
int (*g_ota_ask)(void *ctx, const char *version, uint32_t size, int confirmed) = nullptr;
// 遠端 log 緩衝放 RTC 記憶體（RTC_NOINIT：重開機、當機、看門狗、深睡都不清；斷電才會丟），所以重開之後 weave device log
// 還讀得到上一次開機的最後幾行。是否採用這塊記憶體（魔術字＋檢查碼）、開機分隔行都是 Molt 的事。
EW_LOG_RING_NO_RTC RTC_NOINIT_ATTR molt::remote_log::PersistentStore<kEwLogRingBytes> g_log_store;

int ota_begin(void *, uint32_t size) { return g_push.begin(size) == ESP_OK ? 0 : -1; }
int ota_write(void *, uint32_t, const uint8_t *data, size_t len) { return g_push.write(data, len) == ESP_OK ? 0 : -1; }
int ota_finish(void *) { return g_push.finish() == ESP_OK ? 0 : -1; }
void ota_abort(void *) { g_push.abort(); }
int ota_mark_valid(void *) { return molt::ota::PushUpdate::confirm() == ESP_OK ? 0 : -1; }
// 試用中的一般重開機也會退回上一版，但 Molt 只算試了一次（三次才不再用這一版）；判決一次就算（見 ew_compat_give_up）。
void restart(void *) { g_unfit ? molt::ota::rollback_and_reboot() : esp_restart(); }
int ota_gate(void *ctx, char *why, size_t cap) { return g_ota_gate != nullptr ? g_ota_gate(ctx, why, cap) : 0; }
int ota_ask(void *ctx, const char *version, uint32_t size, int confirmed) { return g_ota_ask != nullptr ? g_ota_ask(ctx, version, size, confirmed) : 0; }
int ota_boot_factory(void *) { return molt::ota::boot_factory() == ESP_OK ? 0 : -1; }
void boot_info(void *, const char **reset, uint32_t *boot) {
  *reset = molt::reset_reason::name();
  *boot = molt::remote_log::boot_count();
}

void ota_info(void *, char *slot, size_t slot_cap, int *pending, char *image, size_t image_cap, int *rejected) {
  const molt::ota::PushUpdate::Status s = molt::ota::PushUpdate::status();
  snprintf(slot, slot_cap, "%s", s.slot.c_str());
  snprintf(image, image_cap, "%s", s.image.empty() ? "unknown" : s.image.c_str());
  *pending = s.pending ? 1 : 0;
  *rejected = s.last_update.went_back ? 1 : 0;      // 不是 last_update.rejected：那是「同一版不用再送」，另一件事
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
  return molt::remote_log::read(has_after != 0, after, epoch, max_lines, text, text_cap, reinterpret_cast<molt_logline *>(lines),
                          lines_cap, reinterpret_cast<molt_logread *>(res))
             ? 0
             : -1;
}

}  // namespace

void ew_compat_init() {
  molt::remote_log::install_persistent(g_log_store);
  ew_nvs_start();
  molt::ota::PushUpdate::report_boot();
}

bool ew_compat_on_trial() {
  bool readable = false;
  return molt::ota::pending_verify(readable);
}

void ew_compat_give_up(const node_platform *plat, const char *why) {
  if (!ew_compat_on_trial()) {
    return;
  }
  ESP_LOGE("ew_compat", "trial: this image cannot start (%s), going back to the one before it", why);
  g_unfit = true;
  if (plat != nullptr && plat->restart != nullptr) {
    plat->restart(plat->ctx);
  } else {
    restart(nullptr);
  }
  g_unfit = false;                    // 沒有上一版可以回（Molt 已記在 log）：留在原地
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
