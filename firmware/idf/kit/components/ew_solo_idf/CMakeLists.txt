# The host of one app (firmware/ew_solo, portable C) on ESP-IDF, with the parts of the system layer it shares: packages, messages, CBOR, text as a picture. Only a board whose profile says `[firmware] apps = "one"` compiles it.
# solo_app.c: the app of the firmware and the contract catalogue (kit.cmake makes it from EW_APP_DIR).
file(GLOB SOLO_SRCS "${EW_SDK}/firmware/ew_solo/*.c")
idf_component_register(
    SRCS "ew_solo_idf.c" ${SOLO_SRCS}
         "${EW_SDK}/firmware/ew_system/app_msg.c" "${EW_SDK}/firmware/ew_system/app_package.c" "${EW_SDK}/firmware/ew_system/ew_cbor.c" "${EW_SDK}/firmware/ew_system/raster_text.c"
         "${EW_GEN_DIR}/solo_app.c"
    INCLUDE_DIRS "include" "${EW_SDK}/firmware/ew_solo" "${EW_SDK}/firmware/ew_system"
    REQUIRES ew_node_idf edgeweave_node ew_font ew_runtime
    PRIV_REQUIRES esp_partition heap log freertos
)
