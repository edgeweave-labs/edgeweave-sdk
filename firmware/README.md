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

建置時檢查 callback 的堆疊：`tools/stack_budget.py`（板子包或裝置產品在自己的 `idf/stack_budget.toml` 列出它登記的 callback 與各自跑在哪個 task）。ESP-IDF 的服務（預設事件迴圈 2304 bytes、esp_timer、NimBLE host）呼叫的 callback 跑在那個服務的小堆疊上，不在自己的 task 上；在框裡放大陣列的 callback 第一次被叫到就溢位，而主機模擬器不模擬 task 堆疊。檢查量的是連結好的映像（`objdump` 反組譯，`entry a1, N` 的框相加、沿最深的呼叫路徑、加上服務自己的框與一份餘裕），所以編譯器的 inline 已經算在內；超過就建置失敗並印出最深的那條路徑。`--check-sources` 另外讀原始碼，登記了（`esp_event_handler_register`、esp_timer 的 `callback =`、NimBLE 的 `sync_cb`／`access_cb`／GAP callback）卻沒列進設定檔的 callback 一律擋下，新 callback 不會沒人量。限制與設定格式寫在檔案開頭。

建置時檢查 BLE 啟動的內部 RAM：`tools/ram_budget.py`（產品在自己的 `idf/ram_budget.toml` 寫「BLE 啟動的那一刻內部 RAM 還剩多少、這個數字哪來的」）。NimBLE 的 host 用 `bt_osi_mem_malloc` 要記憶體，要不到就 `assert` abort 整台機器（Metalio v0.2.31 開機後當機的根因），而模擬器沒有會用完的堆積，測試看不到。這個工具讀建置的 sdkconfig（NimBLE 的 pool 大小、記憶體放哪：內部或 PSRAM），用元件 `ew_ble_gatt` 的 `ew_ble_budget.h` 算出需求（公式只有標頭一份，工具編一小段 C 去跑它），超過產品的說法就建置失敗並說明可以把 host 放進 PSRAM。沒量過的數字要寫「estimate」，每次執行都會被點名。元件自己在啟動前也用同一份標頭量堆積：不夠就回 false 與 `EW_BLE_ERR_NO_MEMORY`，什麼都沒啟動、機器不動（`ew_ble_last_error`、`ew_ble_mem_report` 給出需求與啟動前後的剩餘量，log 那一行是量測用的）。

試開機的 log：新映像在試用（還沒被標成有效，重開機會被 bootloader 退回）的整段時間，把這次開機的 log 另外存進 flash，沒有 panic 的失敗（連不上 Wi-Fi 或 Hub、斷電、驗證逾時）也留得下證據；遠端 log 只是 RTC 的 4 KB 環形緩衝，退回的舊版開機幾十行就把它擠掉。格式、寫入量、壽命的算法在 `ew_system/ew_triallog.h`（可攜 C，`tests/test_ew_triallog.py` 用會數次數的 NOR flash 模型逐條測），ESP-IDF 的接線是 `idf/common/ew_compat/include/ew_trial_log.hpp`（header-only，想留這份證據的板子才 include）。證據的主人是裝置：契約的 `sys.firmware.trial_log` 讀（不清除）、`ack_trial_log` 在 Hub 存好之後才清；映像被標成有效就作廢並不再寫。沒接這個功能的板子不宣告這兩個方法。
