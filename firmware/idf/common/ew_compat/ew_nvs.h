#pragma once
// The flash store (NVS) of the device is started here and nowhere else, by ew_compat_init: what became of the last update is kept in it, so it has to run before Molt reports the boot. A board that calls
// nvs_flash_init() itself later on gets "it runs already".
void ew_nvs_start();
