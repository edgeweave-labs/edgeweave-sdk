idf_component_register(SRCS "main.c" INCLUDE_DIRS "${EW_CONFIG_DIR}" PRIV_INCLUDE_DIRS "${EW_SDK}/firmware/idf/kit/components/ew_node_idf"
                       PRIV_REQUIRES edgeweave_node ew_node_idf ew_solo_idf ew_runtime esp_eth esp_netif esp_event esp_timer heap log esp_partition spi_flash hal)
# what the emulator does otherwise than the chips: main.c says what and why
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_partition_write" "-Wl,--wrap=esp_partition_erase_range")
if(EW_BOARD_CHIP STREQUAL "esp32c3")
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_cpu_wait_for_intr")
endif()
