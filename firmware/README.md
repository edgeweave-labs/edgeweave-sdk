# firmware

節點韌體。分層與規則見 [`DESIGN.md` 的「韌體分層與外部函式庫的規矩」](../DESIGN.md#46-韌體分層與外部函式庫的規矩owner-2026-11-19)：

- `node_core/` 可攜核心（不認識 Molt）
- `idf/common/ew_compat/` 兼容層：只把 node_core 的 platform hook 接到 Molt（`deps/molt`），不寫邏輯、不碰 `esp_ota_*`
- `idf/<板子>/` 板子層：腳位、分區表、驅動；不碰 OTA
- `host/` Linux 平台層（C 節點，測試用）

建置、燒錄與驗收一律經 `bin/weave device`（見 `.agents/skills/weave-device/SKILL.md`）。
