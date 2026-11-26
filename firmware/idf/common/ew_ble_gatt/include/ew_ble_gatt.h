#pragma once
/* The BorrowLink GATT carriage (PROTOCOL.md section 6): a NimBLE GATT server, the board is the peripheral and the host's BLE bridge is the central.
 *
 * One characteristic value is exactly one BorrowLink frame (seq 2 bytes, opcode 1 byte, payload); the characteristic decides the channel (Control = 0, Reliable Data = 1),
 * which is the channel number of the stream binding. So the code above this component (node_core's net hooks, a profile's link) works on the stream binding's bytes (channel 1 byte,
 * length 2 bytes big-endian, frame) exactly as it does on a TCP socket; this component wraps and unwraps. RELIABLE only (v1): the Realtime characteristic is not there.
 *
 * Security: the characteristics require encryption (key size 16) and NimBLE bonding (Just Works, keys in NVS). The pairing is done once from the host (`bluetoothctl`); after it a reconnect
 * encrypts by itself. A write on an unencrypted link is refused (the host's BlueZ then encrypts and retries); indications are only sent on an encrypted link.
 *
 * Threads: NimBLE runs its own task; its callbacks only queue frames and record state. The sends and receives are called from one task of the application (node_core's, or the ui task
 * of the system layer while it holds the link); shared state goes through a mutex. The functions are not otherwise thread-safe.
 *
 * Everything that differs between boards is ew_ble_cfg. Required sdkconfig (the board's sdkconfig.defaults): CONFIG_BT_ENABLED, CONFIG_BT_NIMBLE_ENABLED, peripheral role only,
 * CONFIG_BT_NIMBLE_NVS_PERSIST (the bond must survive a reboot), CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU=512, CONFIG_BT_NIMBLE_LOG_LEVEL_WARNING (INFO prints a line on every indicate). */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The role of this device on the link. Only the carriage is this component's business (frames, bonding, queues): it knows no profile (a borrowed network, a published reading and a pushed update are all
 * sessions above it) and the role is a parameter, not an assumption. Only the peripheral role exists today (the zero value, so a cfg that does not set it is a peripheral); asking for another
 * makes ew_ble_init() return false and say so in the log, until a board needs to be the central. */
enum { EW_BLE_ROLE_PERIPHERAL = 0, EW_BLE_ROLE_CENTRAL = 1 };

typedef struct {
    int role;                      /* EW_BLE_ROLE_* */
    const char *device_name;       /* the GAP name (kept short: it goes in the scan response) */
    uint16_t adv_itvl_min;         /* advertising interval, units of 0.625 ms; 0 = 0x20 (20 ms) */
    uint16_t adv_itvl_max;         /* 0 = 0x40 (40 ms) */
    uint16_t conn_itvl_min;        /* what the peripheral asks the central for once it is connected, units of 1.25 ms; 0 = 6 (7.5 ms): every indication waits one connection interval for its confirmation */
    uint16_t conn_itvl_max;        /* 0 = 12 (15 ms) */
    uint16_t conn_supervision;     /* supervision timeout, units of 10 ms; 0 = 400 (4 s) */
    int advertise_at_start;        /* 1: advertise as soon as the host stack is synced (a board that serves the Hub all the time); 0: only after ew_ble_ensure_adv() (a board that opens BLE for a window) */
} ew_ble_cfg;

/* Starts NimBLE with the GATT service (calling it again while it runs is harmless). false = there is no BLE to use. The strings and the cfg must stay valid while it runs. */
bool ew_ble_init(const ew_ble_cfg *cfg);
/* Stops everything (advertising, the connection, the host task, the controller): the radio is quiet and the RAM is back. ew_ble_init() starts it again; the bond stays in NVS. */
void ew_ble_deinit(void);

/* How many bonds are stored (the devices this one is paired with); < 0 when it cannot be read (NimBLE is not running). The bond is the pairing: it lives in the NVS, this only counts it. */
int ew_ble_bond_count(void);

/* Waits until a central is connected and has subscribed to Control and Reliable Data (seconds' worth of timeout). true = the link is ready. */
bool ew_ble_wait_link(int timeout_ms);

/* Stream bytes in (any cut: the records of the stream binding are put back together here); every frame goes out as one indication, one in flight at a time, the rest queued. 0 = ok, < 0 = the link is gone or jammed. */
int ew_ble_send_stream(const uint8_t *bytes, size_t n);
/* Received frames out, each with its channel and length prepended (one or more whole records). > 0 = bytes, 0 = timeout, < 0 = disconnected. */
int ew_ble_recv_stream(uint8_t *buf, size_t cap, int timeout_ms);

bool ew_ble_connected(void);              /* a central is connected (subscribed or not) */
bool ew_ble_link_ready(void);             /* connected and both characteristics subscribed: the bridge is ready to forward frames */
uint32_t ew_ble_link_gen(void);           /* which link: it counts up every time a central connects */

/* Stop advertising (before a Wi-Fi window, before sleeping): an existing connection stays, new ones are not accepted and nothing reopens the advertising after a disconnect.
 * ew_ble_ensure_adv(): advertise now and again after every disconnect (until ew_ble_shutdown), so the bridge can always connect. */
void ew_ble_shutdown(void);
void ew_ble_ensure_adv(void);

void ew_ble_reset_stream(void);           /* a session is over: drop half a record, the next session starts from a clean stream */
uint32_t ew_ble_rx_lost(void);            /* frames refused because the receive queue was full (0 = it never overflowed) */
/* Before a new session: throw away what the previous one left (the Hub may still have replies on the way when a node gives a session up; a late frame in the next session makes the node RESET, and that
 * makes the Hub send one round more). Drops until quiet_ms pass with no new frame, at most max_ms. Returns the number of frames dropped. */
int ew_ble_flush_stale(int quiet_ms, int max_ms);
/* ATT_MTU - 6 of the connection, at most 512: the largest frame payload (the session announces it as max_rx_payload). 0 = not connected or too small (< 14, BorrowLink's minimum). */
uint16_t ew_ble_max_frame(void);

#ifdef __cplusplus
}
#endif
