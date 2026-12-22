/* The ESP-IDF side of a node that is the same for every board. A board's app_main fills ew_node_idf_cfg, lets this component fill the platform table, adds the callbacks of its own hardware (the panel, the sensors, the
 * LED...) and runs the node:
 *
 *     ew_node_idf_start();                       // first line of app_main: the log ring, the flash store, why we woke
 *     ew_node_idf_platform(&cfg, &plat);
 *     plat.display_present = my_panel_present;   // only what the board has: a callback that is missing is not announced to the Hub
 *     ew_node_idf_run(&cfg, &plat);              // does not return
 *
 * Which links are compiled follows from the profile ([firmware] links); they are tried in that order every round. */
#ifndef EW_NODE_IDF_H
#define EW_NODE_IDF_H

#include <stddef.h>
#include <stdint.h>

#include "node_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* RMII Ethernet with the MAC of the chip (ESP32, ESP32-P4) and any PHY with the standard registers. The data pins are the defaults of ESP-IDF for the chip. A pin of -1: not connected. */
typedef struct {
    int mdc, mdio, phy_reset;
    int phy_addr;                                /* -1: look for it */
} ew_eth_pins;

typedef struct {
    const node_board *board;                     /* &EDGEWEAVE_BOARD */
    const char *name;                            /* EW_NODE_NAME */
    const uint8_t *key;                          /* EW_NODE_KEY_BYTES */
    size_t key_len;
    const char *fw_version;                      /* EW_FW_VERSION */
    const char *hub_host;                        /* Wi-Fi and Ethernet: the Hub's address */
    uint16_t hub_port;
    const char *wifi_ssid, *wifi_password;       /* never logged */
    const char *ble_name;                        /* the advertised name; NULL: the board id */
    const ew_eth_pins *eth;                      /* a board with the link "ethernet" */
    int stay_awake;                              /* 1: the node keeps its connection (mains power); 0: it sleeps between rounds */
    int button_gpio;                             /* a key to ground that wakes the node and is published as a button event; -1: none */
    void (*before_sleep)(uint32_t seconds);      /* the board's own work before a deep sleep (rails off, pins held, more wake sources); NULL: none */
    void (*ready)(node *n);                      /* the node exists and its first round has not begun: the host of an app starts here (ew_solo_idf); NULL: nothing to do */
} ew_node_idf_cfg;

/* The configuration that bin/weave device build writes (edgeweave_config.h: include it before this macro is used), for a node that sleeps and has no key. */
#define EW_NODE_IDF_CONFIG(key_bytes) \
    { .board = &EDGEWEAVE_BOARD, .name = EW_NODE_NAME, .key = (key_bytes), .key_len = sizeof(key_bytes), .fw_version = EW_FW_VERSION, .hub_host = EW_HUB_HOST, .hub_port = EW_HUB_PORT, \
      .wifi_ssid = EW_WIFI_SSID, .wifi_password = EW_WIFI_PASSWORD, .button_gpio = -1 }

void ew_node_idf_start(void);
/* Clears *plat and fills the callbacks of this component. cfg has to stay valid. */
void ew_node_idf_platform(const ew_node_idf_cfg *cfg, node_platform *plat);
/* Takes the framebuffer (PSRAM when the board has it; without PSRAM a self-lit screen whose board gives plat.display_rows gets a few rows instead of the whole picture), starts the node and goes round for ever; a node that sleeps restarts in app_main. A start that fails (no memory for the framebuffer, a missing callback) is
 * logged and tried again after an hour of sleep: a device that restarts in a loop cannot be reached and empties its battery. */
void ew_node_idf_run(const ew_node_idf_cfg *cfg, const node_platform *plat);

#ifdef __cplusplus
}
#endif
#endif
