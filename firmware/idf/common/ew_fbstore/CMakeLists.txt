# 面板內容的持久儲存（fbstore 分區的輪寫槽）。板子層的共用小元件：沒有 OTA、Molt、edgeweave 的東西，只認分區。
idf_component_register(
    SRCS "fbstore.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_partition esp_rom
)
