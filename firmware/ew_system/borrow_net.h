/* Borrowing the host's network for net.http: one HTTP exchange over a BorrowLink HTTP-profile session (portable C, no I/O of its own).
 *
 * The layers (docs/design/firmware-layers.md): BorrowLink owns the session and the HTTP codec (deps/borrowlink: bl_driver, bl_http_rx, bl_http_client);
 * the platform owns the link (a GATT link on a device, a socket in the simulator) and gives it to this file as five functions (ew_borrow_link);
 * this file owns the one thing that is EdgeWeave's: how a request proves who sent it (docs/reference/borrow-http-auth.md, the reference is link/borrow_auth.py),
 * and how the answer becomes what net.http returns (the same ew_http_resp as the Wi-Fi route: status, the four headers, the body up to max_bytes, truncated).
 * The Hub's side (what it checks and refuses) is in the platform's docs/reference/borrow-http.md.
 *
 * A call is blocking (the ui task, like the Wi-Fi route) and takes one to three sessions: with a nonce in hand (the last answer's `nextnonce`, kept in ew_borrow_state
 * for EW_BORROW_NONCE_MS) it is one session; without one it is the smallest possible request that earns a nonce (407), then the real request; a stale nonce (407 again)
 * is retried once. Every failure is an ew_http_resp.err in the codes of the Wi-Fi route (offline, timeout, denied, too_large, busy, cancelled, bad_args). */
#ifndef EW_BORROW_NET_H
#define EW_BORROW_NET_H

#include <stddef.h>
#include <stdint.h>

#include "ew_http.h"

#ifdef __cplusplus
extern "C" {
#endif

#define EW_BORROW_RECV_TIMEOUT (-2)       /* ew_borrow_link.recv: nothing arrived in time (the value node_core uses for the same thing) */
#define EW_BORROW_NONCE_MS 25000u         /* how long a `nextnonce` is used; the Hub keeps one for 60 s, the margin covers a slow link */
#define EW_BORROW_RESP_HEADERS_MAX 2048u  /* the largest response header block the device accepts before it is refused (the Hub sends a few hundred bytes) */
#define EW_BORROW_MAX_RX_MAX 512u         /* the largest frame payload the device announces (GATT: ATT_MTU - 6, at most 512) */

#define EW_BORROW_RECORD(max_frame) ((size_t)(max_frame) + 6u)      /* the record that carries a frame with this much payload: channel and length (3), the frame's own header (3) */

/* The link to the host, one session at a time (BorrowLink v1). The platform owns whatever else shares it: when node_core's own session to the Hub uses the same
 * link (a device on BLE), `open` waits for it to be released and `close` hands it back. All five run in the ui task. The bytes are the stream binding's records
 * (channel 1 byte, length 2 bytes big-endian, frame): a TCP socket carries them as they are, a GATT link carries one frame per value and the platform wraps and unwraps. */
typedef struct {
    void *ctx;
    /* Make the link ready for a new, clean session; blocks (the platform's own limit, and `cancel` becoming non-zero ends the wait). 0 = ready; < 0 = no host in reach. */
    int (*open)(void *ctx, volatile const int *cancel);
    int (*send)(void *ctx, const uint8_t *bytes, size_t n);                                /* 0 = sent */
    int (*recv)(void *ctx, uint8_t *buf, size_t cap, int timeout_ms);                      /* > 0 bytes; 0 = the peer closed; < 0 = error; EW_BORROW_RECV_TIMEOUT. cap is at least EW_BORROW_RECORD(max_frame()): a link that hands out whole records always finds room for one */
    void (*close)(void *ctx);                                                              /* the session is over, successfully or not: release the link */
    uint16_t (*max_frame)(void *ctx);                                                      /* the largest BorrowLink frame payload this link carries now; 0 = none (valid after a successful open) */
    int (*random)(void *ctx, void *buf, size_t n);                                         /* 0 = filled (for the session's xid) */
} ew_borrow_link;

/* Who the device is: the same name, node_id and key node_core announces and authenticates with (one key per device, docs/reference/auth.md). The pointers must stay valid. */
typedef struct {
    const ew_borrow_link *link;
    const char *node_name;
    uint64_t node_id;
    const uint8_t *key;
    size_t key_len;
} ew_borrow_cfg;

/* The system layer's services (it builds this from its ew_sysplat; the platform never does). */
typedef struct {
    void *ctx;
    uint32_t (*now_ms)(void *ctx);
    void *(*alloc)(void *ctx, void *ptr, size_t n);          /* realloc semantics: NULL = allocate, n = 0 = free */
} ew_borrow_env;

/* What survives between calls: the nonce of the last answer. Zero it to start. */
typedef struct {
    uint8_t nonce[16];
    uint32_t nonce_at;           /* now_ms when it arrived */
    uint8_t have_nonce;
} ew_borrow_state;

/* The whole call. rq is the system layer's checked request (rq->app is the app that asked); the answer goes into body_buf (rq->max_bytes) and rs like the Wi-Fi route.
 * Returns 0 and fills rs (status, headers, body_len, truncated), or -1 and fills rs->err (a code first, like "offline: no host in reach"). */
int ew_borrow_http(const ew_borrow_cfg *cfg, ew_borrow_state *st, const ew_borrow_env *env, const ew_http_req *rq, uint8_t *body_buf, ew_http_resp *rs);

/* ---- pure pieces (tested on their own) ---- */

/* The proof of docs/reference/borrow-http-auth.md. Writes 32 bytes to out. params is the text of the `Proxy-Authorization` parameters up to (not including) `, proof=`;
 * rest is every header after the first line, as sent; returns 0, or -1 when the work buffer cannot be had. */
int ew_borrow_proof(const ew_borrow_env *env, const uint8_t *key, size_t key_len, uint64_t node_id, uint64_t hub_id, const char *params, uint8_t method, const char *url, size_t url_len,
                    const uint8_t *rest, size_t rest_len, const uint8_t *body, size_t body_len, uint8_t out[32]);

#ifdef __cplusplus
}
#endif
#endif
