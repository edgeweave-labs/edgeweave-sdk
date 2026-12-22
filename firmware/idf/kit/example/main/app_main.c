/* The smallest node: what the kit gives, the temperature sensor of the chip, and (when the profile has a screen) a panel that only counts its refreshes. A real board replaces the last two with its drivers. */
#include <stdio.h>

#include "edgeweave_config.h"
#include "esp_log.h"
#include "ew_board.h"
#include "ew_node_idf.h"
#if EW_BOARD_APP
#include "ew_solo_idf.h"
#endif
#include "soc/soc_caps.h"
#if SOC_TEMP_SENSOR_SUPPORTED
#include "driver/temperature_sensor.h"

static int read_sensor(void *ctx, int which, double *value)
{
    static temperature_sensor_handle_t sensor;
    const temperature_sensor_config_t range = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    float celsius;

    (void)ctx;
    if (which != NODE_SENSOR_TEMP) {
        return -1;
    }
    if (sensor == NULL && (temperature_sensor_install(&range, &sensor) != ESP_OK || temperature_sensor_enable(sensor) != ESP_OK)) {
        return -1;
    }
    if (temperature_sensor_get_celsius(sensor, &celsius) != ESP_OK) {
        return -1;
    }
    *value = celsius;
    return 0;
}
#endif

#if EW_BOARD_SCREEN && EW_BOARD_APP
static int rows(void *ctx, const uint8_t *px, int width, int y, int n)          /* a self-lit screen without a whole framebuffer: the picture comes in pieces, from the top down */
{
    static unsigned pieces;

    (void)ctx;
    if (y == 0) {
        ESP_LOGI("panel", "picture after %u pieces: %d wide, %d rows at a time, first pixel %u", pieces, width, n, px[0]);
    }
    ++pieces;
    return 0;
}
#elif EW_BOARD_SCREEN
static int present(void *ctx, const uint8_t *fb, int width, int height)
{
    static unsigned refreshes;

    (void)ctx;
    ESP_LOGI("panel", "refresh %u: %dx%d, first pixel %u", ++refreshes, width, height, fb[0]);
    return 0;
}
#endif

void app_main(void)
{
    static const uint8_t key[] = EW_NODE_KEY_BYTES;
    static ew_node_idf_cfg cfg = EW_NODE_IDF_CONFIG(key);
    static node_platform plat;
#if EW_LINK_ETHERNET
    static const ew_eth_pins eth = {.mdc = EW_PIN_ETH_MDC, .mdio = EW_PIN_ETH_MDIO, .phy_reset = EW_PIN_ETH_RESET, .phy_addr = -1};

    cfg.eth = &eth;
    cfg.stay_awake = 1;
#endif
#ifdef EW_PIN_BUTTON_BOOT
    cfg.button_gpio = EW_PIN_BUTTON_BOOT;
#endif

    ew_node_idf_start();
    ew_node_idf_platform(&cfg, &plat);
#if SOC_TEMP_SENSOR_SUPPORTED
    plat.read_sensor = read_sensor;
#endif
#if EW_BOARD_SCREEN && EW_BOARD_APP
    plat.display_rows = rows;
#elif EW_BOARD_SCREEN
    plat.display_present = present;
#endif
#if EW_BOARD_APP
    (void)ew_solo_idf_attach(&cfg, &plat, NULL);
#endif
    ew_node_idf_run(&cfg, &plat);
}
