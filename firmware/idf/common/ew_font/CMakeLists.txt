# 離線中文的字型讀取、斷行與點陣化：可攜 C 在 firmware/ew_font，這裡只是把它包成 ESP-IDF 元件（原始碼只有一份）。
# 不 include 任何 ESP-IDF／FreeRTOS／Molt 標頭，也不配置 heap（tests/test_firmware_layers.py 守）。
get_filename_component(EW_FONT_SRC "${CMAKE_CURRENT_LIST_DIR}/../../../ew_font" ABSOLUTE)
idf_component_register(
    SRCS "${EW_FONT_SRC}/ew_font.c"
    INCLUDE_DIRS "${EW_FONT_SRC}"
)
