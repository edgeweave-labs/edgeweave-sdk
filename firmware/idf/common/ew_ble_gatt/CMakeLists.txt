# The BorrowLink GATT carriage (PROTOCOL.md section 6) for every ESP-IDF board: a NimBLE GATT server (peripheral) with bonding, one value = one frame, the stream binding's
# records on the application side. A shared board-layer component: no OTA, no Molt, no board in it; what differs between boards is `ew_ble_cfg` (name, intervals, whether it advertises at start).
# The board's sdkconfig.defaults turns NimBLE on (see SOURCE.md); this component only needs `bt`.
idf_component_register(
    SRCS "ew_ble_gatt.cpp"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES
        esp_timer
        freertos
        bt
        nvs_flash
        heap
        log
)
