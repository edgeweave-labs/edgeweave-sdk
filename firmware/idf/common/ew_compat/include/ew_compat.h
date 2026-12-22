#pragma once
// 兼容層（edgeweave 的 node_core ↔ Molt）：只做轉接，不寫邏輯。見 DESIGN.md「韌體分層」。
//   ew_compat_init   ：app_main 最前面呼叫一次：開 Molt 的遠端 log 緩衝（掛 ESP_LOG；放 RTC 記憶體，重開機和深睡不會清）、報告 OTA 分區狀態。
//   ew_compat_attach ：把 node_platform 的 ota_*／restart／log_tail／boot_info 接到 Molt。板子層不碰 OTA。
#include <cstddef>

#include "esp_attr.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"

extern "C" {
#include "node_core.h"
}

// 遠端 log 緩衝大小。放在 RTC 慢速記憶體（ESP32-S3 共 8 KB），要和同一塊記憶體裡別的東西（lcd349 的 UsbNote 20 bytes）共用：
// 4 KB 大約能留 40–60 行。改大要先確認 RTC 還放得下（連結失敗或 build 的 map 檔看得到用量）。
// ESP32-H2 的 RTC 記憶體總共只有 4 KB，緩衝減半；沒有 RTC 記憶體的晶片（C2、C61）放一般 RAM 的 noinit 區：重開機、當機還讀得到，深睡之後從空的開始（contract/chips.toml 的 rtc_kb）。
#if CONFIG_IDF_TARGET_ESP32H2
constexpr size_t kEwLogRingBytes = 2048;
#else
constexpr size_t kEwLogRingBytes = 4096;
#endif
#if SOC_RTC_MEM_SUPPORTED
#define EW_LOG_RING_NO_RTC
#else
#define EW_LOG_RING_NO_RTC __NOINIT_ATTR       // 這些晶片上 ESP-IDF 的 RTC_NOINIT_ATTR 是空的
#endif

void ew_compat_init();
void ew_compat_attach(node_platform *plat);
// OTA 寫入進行中嗎（Molt 的 PushUpdate::active）。電源政策用它：寫 flash 的時候不進待機、不睡。
bool ew_compat_ota_active();
// 推來的 OTA 要不要現在收：板子登記一個閘門（0＝收；非 0＝現在不要，理由寫進 why），ew_compat_attach 把它接到 node 的 ota_gate；node_core 回 `ota_deferred: <理由>`，Hub 晚點再推。
// 規則（電量、USB）是板子的電源政策，不在這裡；沒登記＝隨時收。在 node_init 之前登記。
void ew_compat_set_ota_gate(int (*gate)(void *ctx, char *why, size_t cap));
// 推來的 OTA 要不要先問使用者（更新方式「先問我」）：板子登記一個函式（0＝繼續；非 0＝先問使用者，node_core 回 `ota_deferred`、defer＝ask），ew_compat_attach 把它接到 node 的 ota_ask；
// 在 ota_gate 之前問。問不問、通知什麼是系統層的事（ew_system_ota_ask），不在這裡；沒登記＝從不問。在 node_init 之前登記。
void ew_compat_set_ota_ask(int (*ask)(void *ctx, const char *version, uint32_t size, int confirmed));
