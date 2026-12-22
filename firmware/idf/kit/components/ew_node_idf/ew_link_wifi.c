/* Wi-Fi as a station, on while a round runs and off for the rest (a panel refresh takes 20 seconds, a sleep hours). */
#include "ew_node_priv.h"

#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "weave_contract.h"

#define UP_TIMEOUT_MS 15000
#define RETRIES 4
#define GOT_IP BIT0
#define FAILED BIT1

static const char *TAG = "ew_wifi";
static EventGroupHandle_t g_events;
static volatile int g_retries, g_reason, g_joined, g_wanted;

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == IP_EVENT) {
        if (id == IP_EVENT_STA_GOT_IP) {
            xEventGroupSetBits(g_events, GOT_IP);
        }
    } else if (id == WIFI_EVENT_STA_START) {
        (void)esp_wifi_connect();
    } else if (id == WIFI_EVENT_STA_CONNECTED) {
        g_joined = 1;
    } else if (id == WIFI_EVENT_STA_DISCONNECTED && g_wanted) {          /* not wanted: we switched it off ourselves */
        g_reason = ((const wifi_event_sta_disconnected_t *)data)->reason;
        g_joined = 0;
        if (g_retries++ < RETRIES) {
            (void)esp_wifi_connect();
        } else {
            xEventGroupSetBits(g_events, FAILED);
        }
    }
}

static esp_err_t init_once(const ew_node_idf_cfg *cfg)
{
    static int done;
    wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
    wifi_config_t wc;
    esp_err_t e;

    if (done) {
        return ESP_OK;
    }
    if (g_events == NULL) {
        g_events = xEventGroupCreate();
        if (g_events == NULL || ew_net_init() != 0 || esp_netif_create_default_wifi_sta() == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    ic.nvs_enable = 0;                           /* the driver does not keep the network's name and password in flash */
    if ((e = esp_wifi_init(&ic)) != ESP_OK || (e = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL)) != ESP_OK ||
        (e = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL)) != ESP_OK || (e = esp_wifi_set_storage(WIFI_STORAGE_RAM)) != ESP_OK ||
        (e = esp_wifi_set_mode(WIFI_MODE_STA)) != ESP_OK) {
        return e;
    }
    memset(&wc, 0, sizeof(wc));
    memcpy(wc.sta.ssid, cfg->wifi_ssid, strnlen(cfg->wifi_ssid, sizeof(wc.sta.ssid)));
    memcpy(wc.sta.password, cfg->wifi_password, strnlen(cfg->wifi_password, sizeof(wc.sta.password)));
    wc.sta.threshold.authmode = cfg->wifi_password[0] != '\0' ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    e = esp_wifi_set_config(WIFI_IF_STA, &wc);
    done = e == ESP_OK;
    return e;
}

/* The reason of the last disconnect, as the Hub counts it. A wrong password shows as a handshake that never ends on many access points. */
static void explain(ew_fail *why)
{
    why->raw = g_reason;
    why->step = WEAVE_FAILSTEP_JOIN;
    why->code = WEAVE_FAILCODE_OTHER;
    if (g_joined) {
        why->step = WEAVE_FAILSTEP_IP;
        why->code = WEAVE_FAILCODE_NO_IP;
        why->raw = 0;
        return;
    }
    switch (g_reason) {
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        why->step = WEAVE_FAILSTEP_SCAN;
        why->code = WEAVE_FAILCODE_WIFI_NO_AP;
        break;
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
        why->code = WEAVE_FAILCODE_WIFI_AUTH;
        break;
    default:
        break;
    }
}

static void wifi_off(void)
{
    g_wanted = 0;
    (void)esp_wifi_stop();
}

static int wifi_open(const ew_node_idf_cfg *cfg, ew_fail *why)
{
    const esp_err_t e = init_once(cfg);
    esp_err_t s = ESP_OK;

    *why = (ew_fail){WEAVE_FAILCODE_OTHER, WEAVE_FAILSTEP_UNKNOWN, (int)e};
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "the radio does not start: %s", esp_err_to_name(e));
        return -1;
    }
    g_retries = 0;
    g_reason = 0;
    g_joined = 0;
    g_wanted = 1;
    xEventGroupClearBits(g_events, GOT_IP | FAILED);
    if ((s = esp_wifi_start()) != ESP_OK) {
        why->raw = (int)s;
        g_wanted = 0;
        return -1;
    }
    (void)esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    if ((xEventGroupWaitBits(g_events, GOT_IP | FAILED, pdFALSE, pdFALSE, pdMS_TO_TICKS(UP_TIMEOUT_MS)) & GOT_IP) == 0) {
        explain(why);
        wifi_off();
        return -1;
    }
    if (ew_tcp_open(cfg->hub_host, cfg->hub_port, why) != 0) {
        wifi_off();
        return -1;
    }
    return 0;
}

static void wifi_close(void)
{
    ew_tcp_close();
    wifi_off();
}

const ew_link ew_link_wifi = {"wifi", wifi_open, ew_tcp_send, ew_tcp_recv, wifi_close, NULL};
