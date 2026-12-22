/* Bluetooth LE: this device is the peripheral, the Hub's bridge connects to it (firmware/idf/common/ew_ble_gatt). */
#include "ew_node_priv.h"

#include "ew_ble_gatt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "weave_contract.h"

#define WAIT_LINK_MS 8000
#define WAIT_MTU_MS 1500
#define SMALLEST_FRAME 17u                       /* ATT_MTU 23, the smallest there is, minus the six bytes of the carriage */

static ew_ble_cfg g_ble;
static uint16_t g_max;
static uint32_t g_used_gen;

static int ble_open(const ew_node_idf_cfg *cfg, ew_fail *why)
{
    int waited;

    *why = (ew_fail){WEAVE_FAILCODE_OTHER, WEAVE_FAILSTEP_UNKNOWN, 0};
    g_ble.device_name = cfg->ble_name != NULL ? cfg->ble_name : cfg->board->board;
    g_ble.queues_external = EW_BOARD_PSRAM;
    if (!ew_ble_init(&g_ble)) {
        why->raw = ew_ble_last_error();
        return -1;
    }
    ew_ble_ensure_adv();
    if (!ew_ble_wait_link(WAIT_LINK_MS)) {
        if (!cfg->stay_awake) {
            ew_ble_shutdown();                   /* another link is tried now, or the node sleeps: no advertising meanwhile */
        }
        return -1;
    }
    g_max = ew_ble_max_frame();
    for (waited = 0; g_max <= SMALLEST_FRAME && waited < WAIT_MTU_MS && ew_ble_connected(); waited += 50) {      /* the larger MTU is agreed on right after the connection */
        vTaskDelay(pdMS_TO_TICKS(50));
        g_max = ew_ble_max_frame();
    }
    if (g_max == 0u) {
        g_max = SMALLEST_FRAME;
    }
    if (g_used_gen == ew_ble_link_gen()) {       /* a second session on the same link: what is left of the first may still arrive */
        (void)ew_ble_flush_stale(120, 600);
    }
    g_used_gen = ew_ble_link_gen();
    return 0;
}

static int ble_send(const uint8_t *b, size_t n) { return ew_ble_send_stream(b, n) == 0 ? 0 : -1; }

static int ble_recv(uint8_t *buf, size_t cap, int timeout_ms)
{
    const int r = ew_ble_recv_stream(buf, cap, timeout_ms);

    return r > 0 ? r : r < 0 ? -1 : NODE_RECV_TIMEOUT;
}

static uint16_t ble_max(void) { return g_max; }

const ew_link ew_link_ble = {"bluetooth", ble_open, ble_send, ble_recv, ew_ble_reset_stream, ble_max};
