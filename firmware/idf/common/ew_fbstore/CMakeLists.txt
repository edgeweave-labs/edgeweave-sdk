# Persistent store of the panel content (the rotating slots of the fbstore partition). A shared board-layer component: no OTA, Molt or edgeweave in it, it only knows the partition.
idf_component_register(
    SRCS "fbstore.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_partition esp_rom esp_timer freertos log
)
