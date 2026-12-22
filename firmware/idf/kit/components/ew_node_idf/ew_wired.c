/* A node on the USB of a computer does not sleep: it waits, and a click of its key or the word below on the serial line starts the next round (bin/weave device wake). Only the chips with a USB Serial/JTAG unit can tell
 * that a computer is there. */
#include "ew_node_priv.h"

#include <string.h>

#include "driver/usb_serial_jtag.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

static const char WORD[] = "edgeweave-wake";

int ew_wired_present(void *ctx)
{
    (void)ctx;
    return usb_serial_jtag_is_connected() ? 1 : 0;
}

/* 1: go on; 0: the time is over; -1: the cable is out. */
int ew_wired_wait(void *ctx, int timeout_ms)
{
    static int have_driver, was_down;
    static size_t matched;
    const int64_t until = esp_timer_get_time() + (int64_t)timeout_ms * 1000;

    (void)ctx;
    if (!have_driver) {
        usb_serial_jtag_driver_config_t c = {.tx_buffer_size = 256, .rx_buffer_size = 1024};
        const esp_err_t e = usb_serial_jtag_driver_install(&c);

        have_driver = e == ESP_OK || e == ESP_ERR_INVALID_STATE;         /* INVALID_STATE: the board installed it */
    }
    while (esp_timer_get_time() < until) {
        uint8_t buf[64];
        int i, n = 0, down;

        if (!usb_serial_jtag_is_connected()) {
            return -1;
        }
        if (have_driver) {
            n = usb_serial_jtag_read_bytes(buf, sizeof(buf), pdMS_TO_TICKS(20));
        } else {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        for (i = 0; i < n; ++i) {
            /* a byte that does not go on may be the first of the word */
            matched = buf[i] == (uint8_t)WORD[matched] ? matched + 1u : buf[i] == (uint8_t)WORD[0] ? 1u : 0u;
            if (matched == sizeof(WORD) - 1u) {
                matched = 0u;
                return 1;
            }
        }
        down = ew_button_pressed();
        if (was_down && !down) {
            was_down = 0;
            return 1;
        }
        was_down = down;
    }
    return 0;
}
