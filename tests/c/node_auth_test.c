#define _POSIX_C_SOURCE 200809L
/*
 * node-auth-test: who may command a node. One node_run_cycle of the real node_core against a scripted peer that speaks BorrowLink's stream binding with the library's own codecs
 * (the C library has no responder role, so the peer is written here). The node has a key unless the mode says otherwise; the peer is one of (argv[1]):
 *   good       knows the key: ACKs the hello, sends its challenge with the right proof, and sends its requests after the manifest was accepted
 *   noproof    does not know the key: ACKs the hello, never sends a challenge, and sends the requests instead
 *   noack      does not know the key: does not even ACK the hello, and sends the requests instead
 *   badproof   does not know the key: ACKs the hello, sends the requests and then a challenge with a wrong proof
 *   nokey      the node has no key (the token mode of a local Hub): the requests come after the manifest was accepted
 *   nokey_open the same, and the node was told to let a peer without a proof write firmware and use Debug Mode (node_config.trust_unproven_hub: a simulation, a test)
 * The requests: sys.debug.enable, sys.firmware.begin, sys.log.tail, sys.install.begin (the system layer's), a reply to a call the node never made, and a data point.
 * With several modes (argv[2], ...) the same node runs one round after the other, each with its own peer, all of them with or without a key as the first one says; what is counted is the last round.
 * records=N (argv[1] before the mode): the link is a carriage of whole records like Bluetooth's: it says it carries payloads of N bytes, hands out one record a receive, and ends when one does not fit;
 * and the data point is one of 1500 bytes, so the largest frames do come.
 * shows=N (before the mode as well): the node never sleeps (cfg.awake_forever: a board on a cable), and the peer sends N pictures, one after the other, 300 ms apart, stays for ten seconds more and goes.
 * Then `presents` says how often the panel was driven while the connection was open, `presents_after` how often in the whole round, `on_panel` the color of the picture that was there last.
 * trial=N (before the mode as well): the running image is a new one that is not marked valid yet, and the platform fails to mark it the first N times it is asked. The peer asks sys.firmware.status together with
 * its answer to the manifest; the node may wait between two rounds. Then `marks` says how often the platform was asked, `on_trial` whether the image still is, `pending` what the last status said (-1: none), `connects` the rounds,
 * `restarts` the planned restarts, and `trial_log` holds the node's lines about the trial.
 * hurry (after shows=N): the peer goes at once after its last picture.
 * Prints one JSON line for tests/test_node_auth.py: what the round ended as, how often the platform was asked to do each thing, and how many replies the peer got.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "node_core.c"             /* the whole core in this translation unit: the peer needs the node's id for its proof */

#include BOARD_HEADER

enum { GOOD, NOPROOF, NOACK, BADPROOF, NOKEY, NOKEY_OPEN };

static node N;
static int MODE;
static uint32_t clock_ms = 1000u;
static const uint8_t KEY[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
#define HUB_ID 0x1112131415161718ull

/* ---- the peer */
static uint8_t H_out[1u << 16];
static size_t H_out_len, H_out_off;
static bl_binding_rx H_rx;
static uint8_t H_rxbuf[4096], H_msg[1u << 15];
static size_t H_msg_len;
static uint16_t H_seq, H_node_max_rx, H_next_id;
static int H_closed, H_said_hello, H_sent;
static uint16_t H_carries;
static int T_on, T_fails, T_pending, T_marks, T_status = -1, T_connects, T_restarts;
static char T_log[2048];
static int H_shows, H_shown, H_hurry, presents, presents_open, on_panel;
static uint32_t H_show_at;
static size_t H_largest;
static unsigned replies, debug_enables, ota_begins, log_tails, ext_calls, data_points;
static uint8_t manifest[4096];
static size_t manifest_len;

static void h_frame(uint8_t ch, uint8_t opcode, const uint8_t *p, size_t n)
{
    uint8_t frame[2048 + 3], rec[2048 + 6];
    size_t fw = 0, rw = 0;

    if (bl_frame_encode(frame, sizeof(frame), &fw, H_seq, opcode, p, n) != BL_OK || bl_binding_encode(rec, sizeof(rec), &rw, ch, frame, fw) != BL_OK || H_out_len + rw > sizeof(H_out)) {
        fprintf(stderr, "peer: cannot frame\n");
        exit(4);
    }
    H_seq = (uint16_t)(H_seq + 1u);
    memcpy(H_out + H_out_len, rec, rw);
    H_out_len += rw;
}

static void h_message(const uint8_t *m, size_t n)
{
    const size_t chunk = H_node_max_rx != 0u ? H_node_max_rx : 64u;
    size_t off = 0;

    do {
        const size_t piece = n - off < chunk ? n - off : chunk;

        h_frame(BL_CHANNEL_RELIABLE, off + piece == n ? BORROWLINK_OPCODE_DATA_END_MESSAGE : BORROWLINK_OPCODE_DATA, m + off, piece);
        off += piece;
    } while (off < n);
}

static void h_deliver(uint16_t topic, const uint8_t *p, size_t n)
{
    static uint8_t tmp[2048];
    bl_msg_header h;
    size_t hw = 0;

    memset(&h, 0, sizeof(h));
    h.cmd = BORROWLINK_MSG_DELIVER; h.id = H_next_id++; h.source_node_id = HUB_ID; h.topic = topic;
    if (bl_msg_header_encode(tmp, sizeof(tmp), &hw, &h) != BL_OK || hw + n > sizeof(tmp)) { exit(4); }
    memcpy(tmp + hw, p, n);
    h_message(tmp, hw + n);
}

static void h_ack(uint16_t id)
{
    bl_msg_header h;
    uint8_t b[16];
    size_t hw = 0;

    memset(&h, 0, sizeof(h));
    h.cmd = BORROWLINK_MSG_ACK; h.id = id; h.status = BORROWLINK_ACK_ACCEPTED;
    if (bl_msg_header_encode(b, sizeof(b), &hw, &h) != BL_OK) { exit(4); }
    h_message(b, hw);
}

static void h_request(uint64_t id, const char *cap, const char *method, const uint8_t *args, size_t al)
{
    uint8_t m[512];
    ncbor_w w;

    ncbor_w_init(&w, m, sizeof(m));
    ncbor_w_map(&w, 4);
    ncbor_w_text(&w, "id"); ncbor_w_uint(&w, id);
    ncbor_w_text(&w, "cap"); ncbor_w_text(&w, cap);
    ncbor_w_text(&w, "method"); ncbor_w_text(&w, method);
    ncbor_w_text(&w, "args"); ncbor_w_raw(&w, args, al);
    h_deliver(WEAVE_TOPIC_RPC_REQUEST, m, w.len);
}

/* What a peer would do with a node it may command */
static void h_requests(void)
{
    static const uint8_t EMPTY[] = {0xa0};
    uint8_t a[256];
    ncbor_w w;

    H_sent = 1;
    if (T_on) {
        h_request(5, "fw", "status", EMPTY, sizeof(EMPTY));
        return;
    }
    ncbor_w_init(&w, a, sizeof(a)); ncbor_w_map(&w, 3);
    ncbor_w_text(&w, "by"); ncbor_w_text(&w, "somebody"); ncbor_w_text(&w, "from"); ncbor_w_text(&w, "cli"); ncbor_w_text(&w, "minutes"); ncbor_w_uint(&w, 240);
    h_request(1, "debug", "enable", a, w.len);
    ncbor_w_init(&w, a, sizeof(a)); ncbor_w_map(&w, 3);
    ncbor_w_text(&w, "size"); ncbor_w_uint(&w, 4);
    ncbor_w_text(&w, "version"); ncbor_w_text(&w, "other-1");
    ncbor_w_text(&w, "sha256"); ncbor_w_text(&w, "88d4266fd4e6338d13b845fcf289579d209c897823b9217da3e161936f031589");   /* of "abcd" */
    h_request(2, "fw", "begin", a, w.len);
    h_request(3, "log", "tail", EMPTY, sizeof(EMPTY));
    h_request(4, "install", "begin", EMPTY, sizeof(EMPTY));
    ncbor_w_init(&w, a, sizeof(a)); ncbor_w_map(&w, 2);            /* an answer to a call nobody made */
    ncbor_w_text(&w, "id"); ncbor_w_uint(&w, 1);
    ncbor_w_text(&w, "ok"); ncbor_w_bool(&w, 1);
    h_deliver(WEAVE_TOPIC_RPC_REPLY, a, w.len);
    if (H_carries != 0u) {
        static uint8_t big[1500], pad[1480];

        ncbor_w_init(&w, big, sizeof(big)); ncbor_w_map(&w, 1);
        ncbor_w_text(&w, "pad"); ncbor_w_bytes(&w, pad, sizeof(pad));
        h_deliver(WEAVE_TOPIC_DATA_FIRST, big, w.len);
        return;
    }
    h_deliver(WEAVE_TOPIC_DATA_FIRST, EMPTY, sizeof(EMPTY));       /* a data point of some other node */
}

static void h_show(int color)
{
    uint8_t a[160];
    ncbor_w w;

    ncbor_w_init(&w, a, sizeof(a)); ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "scene"); ncbor_w_map(&w, 2); ncbor_w_text(&w, "background"); ncbor_w_text(&w, EDGEWEAVE_BOARD.scene.palette[color]);
    ncbor_w_text(&w, "elements"); ncbor_w_array(&w, 0);
    h_request(100u + (uint64_t)color, "screen", "show", a, w.len);
}

static void h_challenge(const uint8_t *nonce_n, int right)
{
    static const char L_HUB[] = "edgeweave-auth-v1:hub";
    uint8_t m[128], proof[32], nonce_h[16], out[96];
    size_t q = sizeof(L_HUB) - 1u;
    ncbor_w w;
    int i;

    memset(nonce_h, 0x5a, sizeof(nonce_h));
    memcpy(m, L_HUB, q);
    for (i = 0; i < 8; ++i) { m[q++] = (uint8_t)(N.node_id >> (56 - 8 * i)); }
    for (i = 0; i < 8; ++i) { m[q++] = (uint8_t)(HUB_ID >> (56 - 8 * i)); }
    memcpy(m + q, nonce_n, 16); q += 16u;
    memcpy(m + q, nonce_h, 16); q += 16u;
    node_hmac_sha256(KEY, sizeof(KEY), m, q, proof);
    if (!right) { proof[0] ^= 1u; }
    ncbor_w_init(&w, out, sizeof(out)); ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "nonce"); ncbor_w_bytes(&w, nonce_h, 16);
    ncbor_w_text(&w, "proof"); ncbor_w_bytes(&w, proof, 32);
    h_deliver(WEAVE_TOPIC_AUTH, out, w.len);
}

/* what a reply to sys.firmware.status says about `pending`: the byte after the key */
static void t_status(const uint8_t *p, size_t n)
{
    static const uint8_t K[] = {0x67, 'p', 'e', 'n', 'd', 'i', 'n', 'g'};
    size_t i;

    for (i = 0; i + sizeof(K) < n; ++i) {
        if (memcmp(p + i, K, sizeof(K)) == 0) { T_status = p[i + sizeof(K)] == 0xf5u; }
    }
}

static void h_on_message(void)
{
    bl_msg_header h;
    const uint8_t *p;
    size_t pl;

    if (bl_msg_header_decode(&h, H_msg, H_msg_len) != BL_OK) { return; }
    p = H_msg + bl_msg_header_size(h.cmd);
    pl = H_msg_len - bl_msg_header_size(h.cmd);
    if (h.cmd == BORROWLINK_MSG_SUBSCRIBE || h.cmd == BORROWLINK_MSG_UNSUBSCRIBE) { h_ack(h.id); return; }
    if (h.cmd != BORROWLINK_MSG_PUBLISH) { return; }
    if (h.topic == WEAVE_TOPIC_RPC_REPLY) { ++replies; if (T_on) { t_status(p, pl); } }
    if (h.topic == WEAVE_TOPIC_AUTH && !H_said_hello) {            /* the node's hello: { nonce = <16 bytes> }, the nonce is its last 16 bytes */
        H_said_hello = 1;
        if (MODE != NOACK) { h_ack(h.id); }
        if (MODE != GOOD) { h_requests(); }                        /* before the challenge: the node reads them while it waits for it */
        if ((MODE == GOOD || MODE == BADPROOF) && pl >= 16u) { h_challenge(p + pl - 16u, MODE == GOOD); }
        return;
    }
    h_ack(h.id);
    if (h.topic == WEAVE_TOPIC_MANIFEST && pl <= sizeof(manifest)) { memcpy(manifest, p, pl); manifest_len = pl; }
    if (h.topic == WEAVE_TOPIC_MANIFEST && !H_sent && H_shows > 0) { H_sent = 1; H_show_at = clock_ms; return; }
    if (h.topic == WEAVE_TOPIC_MANIFEST && !H_sent) { h_requests(); }   /* a peer that was let in (good, nokey) */
}

static void h_on_frame(const uint8_t *raw, size_t size)
{
    bl_frame_view v;

    if (bl_frame_decode(&v, raw, size) != BL_OK) { return; }
    if (v.opcode == BORROWLINK_OPCODE_HELLO) {
        bl_hello hello;
        bl_accept a;
        uint8_t body[BORROWLINK_ACCEPT_PAYLOAD_SIZE];

        if (bl_hello_decode(&hello, v.payload, v.payload_size) != BL_OK) { exit(4); }
        H_node_max_rx = hello.max_rx_payload;
        a.version = BORROWLINK_PROTOCOL_VERSION; a.delivery = BORROWLINK_DELIVERY_RELIABLE; a.xid = hello.xid; a.node_id = HUB_ID; a.max_rx_payload = 1024u;
        if (bl_accept_encode(body, sizeof(body), &a) != BL_OK) { exit(4); }
        H_seq = 0;
        h_frame(BL_CHANNEL_CONTROL, BORROWLINK_OPCODE_ACCEPT, body, sizeof(body));
    } else if (v.opcode <= BORROWLINK_OPCODE_DATA_END_MESSAGE_STREAM) {
        if (H_msg_len + v.payload_size <= sizeof(H_msg)) { memcpy(H_msg + H_msg_len, v.payload, v.payload_size); H_msg_len += v.payload_size; }
        if (v.opcode & 1u) { h_on_message(); H_msg_len = 0; }
        if (v.opcode & 2u) { h_frame(BL_CHANNEL_RELIABLE, BORROWLINK_OPCODE_DATA_END_STREAM, NULL, 0); H_closed = 1; }
    } else if (v.opcode == BORROWLINK_OPCODE_RESET) {
        H_closed = 1;
    }
}

/* ---- the platform */
static int p_connect(void *c)
{
    (void)c;
    ++T_connects;
    H_out_len = H_out_off = 0; H_msg_len = 0; H_closed = 0; H_said_hello = 0; H_sent = 0; H_next_id = 1;
    return bl_binding_rx_init(&H_rx, H_rxbuf, sizeof(H_rxbuf), sizeof(H_rxbuf)) == BL_OK ? 0 : -1;
}

static int p_send(void *c, const uint8_t *b, size_t n)
{
    size_t off = 0;

    (void)c;
    while (off < n && !H_closed) {
        bl_binding_record rec;
        size_t used = 0;

        if (bl_binding_rx_feed(&H_rx, b + off, n - off, &used, &rec) != BL_OK) { H_closed = 1; break; }
        off += used;
        if (rec.ready) { h_on_frame(rec.frame, rec.frame_size); }
    }
    return 0;
}

static int p_recv(void *c, uint8_t *b, size_t cap, int t)
{
    size_t n;

    (void)c;
    if (H_shows > 0 && H_sent && H_out_off >= H_out_len && (int32_t)(clock_ms - H_show_at) >= 0) {
        if (H_shown < H_shows) {
            h_show(++H_shown % 2);
            H_show_at = clock_ms + (H_shown < H_shows ? 300u : H_hurry ? 1u : 10000u);
        } else {
            if (!H_closed) { presents_open = presents; }
            H_closed = 1;
        }
    }
    if (H_out_off >= H_out_len) {
        H_out_off = H_out_len = 0;
        clock_ms += (uint32_t)(t > 0 ? t : 1);                     /* nothing to read: the time the node was ready to wait passes */
        return H_closed ? 0 : NODE_RECV_TIMEOUT;
    }
    n = H_out_len - H_out_off;
    if (H_carries != 0u) {
        n = 3u + (((size_t)H_out[H_out_off + 1u] << 8) | H_out[H_out_off + 2u]);
        if (n > cap) { return -1; }
        if (n > H_largest) { H_largest = n; }
    }
    if (n > cap) { n = cap; }
    memcpy(b, H_out + H_out_off, n);
    H_out_off += n;
    return (int)n;
}

static uint16_t p_carries(void *c) { (void)c; return H_carries; }
static void p_close(void *c) { (void)c; }
static uint32_t p_now(void *c) { (void)c; clock_ms += 1u; return clock_ms; }
static int p_random(void *c, void *b, size_t n) { (void)c; memset(b, 0xa5, n); return 0; }
static int p_present(void *c, const uint8_t *fb, int w, int h, const node_present *info) { (void)c; (void)w; (void)h; (void)info; ++presents; on_panel = fb[0]; return 0; }
static int p_wake(void *c) { (void)c; return NODE_WAKE_FIRST_BOOT; }
static void p_sleep(void *c, uint32_t s) { (void)c; (void)s; }
static void p_log(void *c, const char *line)
{
    const size_t have = strlen(T_log);

    (void)c;
    if (T_on && strstr(line, "trial:") != NULL) { snprintf(T_log + have, sizeof(T_log) - have, "%s|", line); }
}
static int p_get(void *c, const char *key, void *buf, size_t cap) { (void)c; (void)key; (void)buf; (void)cap; return -1; }
static int p_put(void *c, const char *key, const void *buf, size_t len) { (void)c; (void)key; (void)buf; (void)len; return 0; }
static int p_sensor(void *c, int which, double *v) { (void)c; (void)which; (void)v; return -1; }

static int p_ota_begin(void *c, uint32_t s) { (void)c; (void)s; ++ota_begins; return 0; }
static int p_ota_write(void *c, uint32_t off, const uint8_t *d, size_t len) { (void)c; (void)off; (void)d; (void)len; return 0; }
static int p_ota_finish(void *c) { (void)c; return 0; }
static void p_ota_abort(void *c) { (void)c; }
static void p_ota_info(void *c, char *slot, size_t sc, int *pending, char *image, size_t ic, int *rej) { (void)c; snprintf(slot, sc, "ota_0"); snprintf(image, ic, "abcdef"); *pending = T_pending; *rej = 0; }
static int p_mark_valid(void *c) { (void)c; ++T_marks; if (T_fails > 0) { --T_fails; return -1; } T_pending = 0; return 0; }
static void p_restart(void *c) { (void)c; ++T_restarts; }
static void p_wait_ms(void *c, uint32_t ms) { (void)c; clock_ms += ms; }

static int p_log_tail(void *c, int has_after, uint32_t after, uint32_t epoch, uint32_t max_lines, char *text, size_t text_cap, node_logline *lines, uint32_t lines_cap, node_logread *res)
{
    (void)c; (void)has_after; (void)after; (void)epoch; (void)max_lines; (void)text; (void)text_cap; (void)lines; (void)lines_cap;
    ++log_tails;
    res->count = 0; res->next = 0;
    return 0;
}

static int p_dbg_status(void *c, node_debug_status *o) { (void)c; memset(o, 0, sizeof(*o)); return 0; }
static int p_dbg_enable(void *c, int32_t m, const char *by, const char *from, uint32_t *left) { (void)c; (void)by; (void)from; ++debug_enables; *left = (uint32_t)m; return 0; }
static int p_dbg_disable(void *c, const char *by, const char *from) { (void)c; (void)by; (void)from; return 0; }

static int p_ext(void *c, const char *kind, const char *method, const uint8_t *args, size_t al, uint8_t *out, size_t cap, size_t *ol)
{
    (void)c; (void)kind; (void)method; (void)args; (void)al; (void)cap;
    ++ext_calls;
    out[0] = 0xa0;
    *ol = 1;
    return 0;
}

static void p_remote_data(void *c, uint64_t source, uint16_t topic, const uint8_t *cbor, size_t len) { (void)c; (void)source; (void)topic; (void)cbor; (void)len; ++data_points; }

static int mode_of(const char *name)
{
    static const char *const NAMES[] = {"good", "noproof", "noack", "badproof", "nokey", "nokey_open"};
    int i;

    for (i = 0; i < 6; ++i) {
        if (strcmp(name, NAMES[i]) == 0) { return i; }
    }
    return -1;
}

int main(int argc, char **argv)
{
    const size_t need = node_fb_needed(&EDGEWEAVE_BOARD);
    uint8_t *fb = (uint8_t *)calloc(1, need);
    node_config cfg;
    node_platform plat;
    int i, rc;

    if (argc > 1 && strncmp(argv[1], "records=", 8) == 0) {
        H_carries = (uint16_t)atoi(argv[1] + 8);
        --argc;
        ++argv;
    }
    if (argc > 1 && strncmp(argv[1], "shows=", 6) == 0) {
        H_shows = atoi(argv[1] + 6);
        --argc;
        ++argv;
        if (argc > 1 && strcmp(argv[1], "hurry") == 0) { H_hurry = 1; --argc; ++argv; }
    }
    if (argc > 1 && strncmp(argv[1], "trial=", 6) == 0) {
        T_on = T_pending = 1;
        T_fails = atoi(argv[1] + 6);
        --argc;
        ++argv;
    }
    MODE = mode_of(argc > 1 ? argv[1] : "");
    if (MODE < 0 || fb == NULL) {
        fprintf(stderr, "usage: %s good|noproof|noack|badproof|nokey|nokey_open\n", argv[0]);
        return 2;
    }
    memset(&plat, 0, sizeof(plat));
    plat.net_connect = p_connect; plat.net_send = p_send; plat.net_recv = p_recv; plat.net_close = p_close; plat.now_ms = p_now; plat.random = p_random;
    plat.display_present_ex = p_present; plat.store_get = p_get; plat.store_put = p_put; plat.read_sensor = p_sensor; plat.wake_reason = p_wake; plat.deep_sleep = p_sleep; plat.log = p_log;
    plat.ota_begin = p_ota_begin; plat.ota_write = p_ota_write; plat.ota_finish = p_ota_finish; plat.ota_abort = p_ota_abort; plat.ota_info = p_ota_info;
    plat.log_tail = p_log_tail; plat.debug_status = p_dbg_status; plat.debug_enable = p_dbg_enable; plat.debug_disable = p_dbg_disable;
    plat.ext_call = p_ext; plat.remote_data = p_remote_data;
    if (H_carries != 0u) { plat.transport_max_frame = p_carries; }
    if (T_on) { plat.ota_mark_valid = p_mark_valid; plat.restart = p_restart; plat.wait_ms = p_wait_ms; }
    node_config_defaults(&cfg);
    cfg.board = &EDGEWEAVE_BOARD;
    cfg.name = "auth-test";
    cfg.token = "";
    cfg.fw_version = "auth-test";
    cfg.deep = H_shows == 0;
    cfg.awake_forever = H_shows > 0;
    if (MODE != NOKEY && MODE != NOKEY_OPEN) {
        cfg.key = KEY;
        cfg.key_len = sizeof(KEY);
    }
    cfg.trust_unproven_hub = MODE == NOKEY_OPEN;
    if (node_init(&N, &cfg, &plat, fb, need) != 0) {
        fprintf(stderr, "init failed\n");
        return 4;
    }
    rc = node_run_cycle(&N);
    for (i = 2; i < argc; ++i) {
        MODE = mode_of(argv[i]);
        replies = debug_enables = ota_begins = log_tails = ext_calls = data_points = 0u;
        manifest_len = 0u;
        rc = node_run_cycle(&N);
    }
    printf("{\"rc\":%d,\"connected\":%d,\"fail_code\":%d,\"hello\":%d,\"requests_sent\":%d,\"replies\":%u,\"debug_enable\":%u,\"ota_begin\":%u,\"log_tail\":%u,\"ext_call\":%u,\"data\":%u,\"largest\":%u,\"max_rx\":%u,\"presents\":%d,\"presents_after\":%d,\"on_panel\":%d,\"marks\":%d,\"on_trial\":%d,\"pending\":%d,\"connects\":%d,\"restarts\":%d,\"trial_log\":\"%s\",\"manifest\":\"",
           rc, N.result.connected, N.fail_code, H_said_hello, H_sent, replies, debug_enables, ota_begins, log_tails, ext_calls, data_points, (unsigned)H_largest, (unsigned)H_node_max_rx, presents_open, presents, on_panel,
           T_marks, N.fw_pending, T_status, T_connects, T_restarts, T_log);
    for (i = 0; i < (int)manifest_len; ++i) { printf("%02x", manifest[i]); }
    printf("\"}\n");
    free(fb);
    return 0;
}
