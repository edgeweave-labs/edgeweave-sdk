/* Between the files of ew_node_idf. */
#ifndef EW_NODE_PRIV_H
#define EW_NODE_PRIV_H

#include "ew_board_hw.h"
#include "ew_node_idf.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Why a link did not come up: WEAVE_FAILCODE_*, WEAVE_FAILSTEP_*, and the number of the radio or errno. */
typedef struct {
    int code, step, raw;
} ew_fail;

/* One way to the Hub. open: 0 when bytes can go to the Hub; else *why is filled and nothing stays open. close: the session is over (a radio that costs power goes off). */
typedef struct {
    const char *name;
    int (*open)(const ew_node_idf_cfg *cfg, ew_fail *why);
    int (*send)(const uint8_t *bytes, size_t n);
    int (*recv)(uint8_t *buf, size_t cap, int timeout_ms);
    void (*close)(void);
    uint16_t (*max_frame)(void);                 /* NULL: no limit of its own */
} ew_link;

extern const ew_link ew_link_wifi, ew_link_eth, ew_link_ble;

int ew_tcp_open(const char *host, uint16_t port, ew_fail *why);
int ew_tcp_send(const uint8_t *bytes, size_t n);
int ew_tcp_recv(uint8_t *buf, size_t cap, int timeout_ms);
void ew_tcp_close(void);
int ew_net_init(void);                           /* esp_netif and the event loop, once; 0 on success */

void ew_crash_attach(node_platform *plat);       /* the core dump partition as sys.firmware.last_crash; nothing on a build without one */
void ew_node_compat_start(void);                 /* the log ring, the flash store and the updates (ew_compat, Molt) */
void ew_node_compat_attach(node_platform *plat);
void ew_node_compat_give_up(const node_platform *plat, const char *why);      /* the image cannot start: back to the one before it when it is on trial (ew_compat_give_up), else it returns */
int ew_wired_present(void *ctx);
int ew_wired_wait(void *ctx, int timeout_ms);
int ew_button_pressed(void);                     /* the key of ew_node_idf_cfg is down */

#ifdef __cplusplus
}
#endif
#endif
