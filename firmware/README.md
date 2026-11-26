# firmware

節點韌體。分層與規則見 [`DESIGN.md` 的「韌體分層與外部函式庫的規矩」](../DESIGN.md#46-韌體分層與外部函式庫的規矩owner-2026-11-19)：

- `node_core/` 可攜核心（不認識 Molt）
- `idf/common/ew_compat/` 兼容層：只把 node_core 的 platform hook 接到 Molt（`deps/molt`），不寫邏輯、不碰 `esp_ota_*`
- `idf/common/ew_fbstore/` 面板內容的輪寫存檔（所有 ESP-IDF 板子共用，只認 `fbstore` 分區，槽的大小由分區大小決定）
- `idf/common/ew_ble_gatt/` BorrowLink 的 GATT 承載（NimBLE 周邊／GATT server、bonding、一個 value 一個 frame、上面是 stream binding 的位元組）：所有 ESP-IDF 板子共用，板子只給 `ew_ble_cfg`（名字、間隔、要不要一開機就廣播）
- `idf/<板子>/` 板子層：腳位、分區表、驅動；不碰 OTA（`epd154g`、`lcd349`、`e1002`＝Seeed reTerminal E1002、`metalio`＝Metalio E-Ink 4，腳位與面板序列的出處在各自元件的 `SOURCE.md`）
- `idf/common/ew_runtime/` 裝置端 Lua runtime 的 ESP-IDF 平台（Lua heap 配 PSRAM、指令數上限）；可攜核心 `runtime/rt_core.c` 與 Hub 上的 `weave-rt`（`runtime/rt_linux.c`）共用，內建 Lua 檔只有 `runtime/lua/` 那一份；板子層與 node_core 不認識它
- `host/` Linux 平台層（C 節點，測試用）

建置、燒錄與驗收一律經 `bin/weave device`（見 `.agents/skills/weave-device/SKILL.md`）。
