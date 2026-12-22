/* Ethernet with the MAC of the chip (ESP32, ESP32-P4) over RMII and a PHY with the standard registers. It stays up between rounds: the cable is the power supply's neighbour. */
#include "ew_node_priv.h"

#include "esp_eth.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "weave_contract.h"

#define UP_TIMEOUT_MS 15000
#define GOT_IP BIT0
#define LINK BIT1

static const char *TAG = "ew_eth";
static EventGroupHandle_t g_events;

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;
    if (base == IP_EVENT) {
        xEventGroupSetBits(g_events, GOT_IP);
    } else if (id == ETHERNET_EVENT_CONNECTED) {
        xEventGroupSetBits(g_events, LINK);
    } else if (id == ETHERNET_EVENT_DISCONNECTED || id == ETHERNET_EVENT_STOP) {
        xEventGroupClearBits(g_events, LINK | GOT_IP);
    }
}

static esp_err_t start_once(const ew_eth_pins *pins)
{
    static int done;
    static esp_eth_handle_t eth;
    eth_mac_config_t mc = ETH_MAC_DEFAULT_CONFIG();
    eth_esp32_emac_config_t ec = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    eth_phy_config_t pc = ETH_PHY_DEFAULT_CONFIG();
    const esp_netif_config_t nc = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t *netif;
    esp_eth_mac_t *mac;
    esp_eth_phy_t *phy;
    esp_err_t e;

    if (done) {
        return ESP_OK;
    }
    if (pins == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (g_events == NULL && ((g_events = xEventGroupCreate()) == NULL || ew_net_init() != 0)) {
        return ESP_ERR_NO_MEM;
    }
    ec.smi_gpio.mdc_num = pins->mdc;
    ec.smi_gpio.mdio_num = pins->mdio;
    pc.phy_addr = pins->phy_addr;
    pc.reset_gpio_num = pins->phy_reset;
    if ((netif = esp_netif_new(&nc)) == NULL) {
        return ESP_ERR_NO_MEM;
    }
    mac = esp_eth_mac_new_esp32(&ec, &mc);
    phy = esp_eth_phy_new_generic(&pc);
    if (mac == NULL || phy == NULL) {
        e = ESP_ERR_NO_MEM;
    } else {
        const esp_eth_config_t cfg = ETH_DEFAULT_CONFIG(mac, phy);

        e = esp_eth_driver_install(&cfg, &eth);
    }
    if (e != ESP_OK) {                           /* nothing stays behind: the next round tries again from the start (a PHY without power answers later) */
        if (mac != NULL) { mac->del(mac); }
        if (phy != NULL) { phy->del(phy); }
        esp_netif_destroy(netif);
        return e;
    }
    if ((e = esp_netif_attach(netif, esp_eth_new_netif_glue(eth))) == ESP_OK && (e = esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, on_event, NULL)) == ESP_OK &&
        (e = esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_event, NULL)) == ESP_OK) {
        e = esp_eth_start(eth);
    }
    done = 1;                                    /* the driver is installed: it is not installed twice, whatever the start said */
    return e;
}

static int eth_open(const ew_node_idf_cfg *cfg, ew_fail *why)
{
    const esp_err_t e = start_once(cfg->eth);
    EventBits_t bits;

    *why = (ew_fail){WEAVE_FAILCODE_OTHER, WEAVE_FAILSTEP_UNKNOWN, (int)e};
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "ethernet does not start: %s", esp_err_to_name(e));
        return -1;
    }
    bits = xEventGroupWaitBits(g_events, GOT_IP, pdFALSE, pdTRUE, pdMS_TO_TICKS(UP_TIMEOUT_MS));
    if ((bits & GOT_IP) == 0) {
        why->raw = 0;
        why->step = (bits & LINK) != 0 ? WEAVE_FAILSTEP_IP : WEAVE_FAILSTEP_UNKNOWN;                        /* no cable is not a step of a wireless network */
        why->code = (bits & LINK) != 0 ? WEAVE_FAILCODE_NO_IP : WEAVE_FAILCODE_OTHER;
        return -1;
    }
    return ew_tcp_open(cfg->hub_host, cfg->hub_port, why);
}

const ew_link ew_link_eth = {"ethernet", eth_open, ew_tcp_send, ew_tcp_recv, ew_tcp_close, NULL};
