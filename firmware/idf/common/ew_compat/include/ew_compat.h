#pragma once
// 兼容層（edgeweave 的 node_core ↔ Molt）：只做轉接，不寫邏輯。見 DESIGN.md「韌體分層」。
//   ew_compat_init   ：app_main 最前面呼叫一次：開 Molt 的遠端 log 緩衝（掛 ESP_LOG）、報告 OTA 分區狀態。
//   ew_compat_attach ：把 node_platform 的 ota_*／restart／log_tail 接到 Molt。板子層不碰 OTA。
#include <cstddef>

extern "C" {
#include "node_core.h"
}

constexpr size_t kEwLogRingBytes = 8192;  // 遠端 log 緩衝大小（內部 RAM）；板子要改就傳別的值給 ew_compat_init

void ew_compat_init(size_t log_ring_bytes = kEwLogRingBytes);
void ew_compat_attach(node_platform *plat);
