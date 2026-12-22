# 兼容層：只把 node_core 的 platform hook 接到 Molt（deps/molt）的 API。沒有任何 OTA／log 的邏輯；
# 規則與依賴方向見 DESIGN.md「韌體分層」。所有 ESP-IDF 節點（epd154g、lcd349…）共用這一份。
idf_component_register(
    SRCS "ew_compat.cpp" "ew_nvs.cpp"
    INCLUDE_DIRS "include"
    REQUIRES edgeweave_node molt
    PRIV_REQUIRES esp_system nvs_flash
)
