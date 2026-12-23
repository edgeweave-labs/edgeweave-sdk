#include "node_core.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <weave_contract.h>

#include "node_cbor.h"
#include "node_scene.h"
#include "node_sha256.h"

#define MAX_NEXT_WAKE_S (30u * 86400u)
#define MAX_SCREEN_IDLE_S 86400      /* display.backlight.idle 的 seconds 上限（平台的 tests/fake_device/node.py 同一個數字） */
#define MAX_BACKLIGHT_LEVEL 100      /* display.backlight 的 level 上限；下限是能力 spec 的 min_level（平台的 tests/fake_device/node.py 同一組數字） */
#define HEX "0123456789abcdef"

/* ------------------------------------------------------------ 小工具 */

static void logf_(node *n, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void logf_(node *n, const char *fmt, ...)
{
    char line[160];
    va_list ap;

    if (n->plat.log == NULL) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    n->plat.log(n->plat.ctx, line);
}

void node_config_defaults(node_config *c)
{
    memset(c, 0, sizeof(*c));
    c->wait_ms = 20000u;
    c->linger_ms = 1000u;
    c->default_interval_s = 900u;
    c->backoff_base_s = 60u;
    c->backoff_max_s = 3600u;
    c->offline_after = 3u;
    c->min_sleep_s = 30u;
    c->max_hold_s = 600u;
    c->ota_idle_ms = 180000u;
    c->standby_checkin_s = 300u;
    c->trial_awake_s = 600u;
    c->battery_idle_cap_s = NODE_BATTERY_IDLE_CAP_S;
    c->present_settle_ms = NODE_PRESENT_SETTLE_MS;
}

uint64_t node_id_for_name(const char *name)
{
    static const char prefix[] = "edgeweave:node:";
    uint8_t d[32];
    node_sha256 c;
    uint64_t v = 0;
    int i;

    node_sha256_init(&c);
    node_sha256_update(&c, prefix, sizeof(prefix) - 1u);
    node_sha256_update(&c, name, strlen(name));
    node_sha256_final(&c, d);
    for (i = 0; i < 8; ++i) {
        v = (v << 8) | d[i];
    }
    return v != 0u ? v : 1u;
}

static uint32_t now(node *n) { return n->plat.now_ms(n->plat.ctx); }

/* 兩個 task 共用 node 的工作區（out、els、pool、fb、狀態）：只在「不等網路」的短區段持鎖，pump／net_recv／等 ACK 絕不持鎖。
 * 不是遞迴鎖：持鎖的函式不會呼叫另一個要鎖的入口（見 node_core.h 的 plat.lock 說明）。 */
static void lock_(node *n)
{
    if (n->plat.lock != NULL) {
        n->plat.lock(n->plat.ctx);
    }
}

static void unlock_(node *n)
{
    if (n->plat.unlock != NULL) {
        n->plat.unlock(n->plat.ctx);
    }
}
static uint32_t since(node *n, uint32_t t) { return now(n) - t; }

static const node_cap_desc *cap_of_kind(const node *n, const char *kind)
{
    unsigned i;

    for (i = 0; i < n->cfg.board->ncaps; ++i) {
        if (strcmp(n->cfg.board->caps[i].kind, kind) == 0) {
            return &n->cfg.board->caps[i];
        }
    }
    return NULL;
}

/* kind 的某個數據點在板子描述裡的位置（第 *ci 個能力的第 *di 個數據點）；沒有回 -1 */
static int find_point(node *n, const char *kind, const char *data, unsigned *ci, unsigned *di)
{
    unsigned i, j;

    for (i = 0; i < n->cfg.board->ncaps; ++i) {
        const node_cap_desc *c = &n->cfg.board->caps[i];
        if (strcmp(c->kind, kind) != 0) {
            continue;
        }
        for (j = 0; j < c->ndata; ++j) {
            if (strcmp(c->data[j], data) == 0) {
                *ci = i;
                *di = j;
                return 0;
            }
        }
    }
    return -1;
}

static int publish(node *n, uint16_t topic, const uint8_t *a, size_t al, const uint8_t *b, size_t bl, uint16_t *id);

/* 發布一個數據點：先交給 plat.on_publish（本機的訂閱者，持鎖中），再送給 Hub。所有數據點都走這裡，payload 和送給 Hub 的完全相同。 */
static int publish_point(node *n, unsigned ci, unsigned di, const uint8_t *p, size_t len)
{
    const node_cap_desc *c = &n->cfg.board->caps[ci];

    if (n->plat.on_publish != NULL) {
        n->plat.on_publish(n->plat.ctx, c->id, c->data[di], p, len);
    }
    return publish(n, (uint16_t)(n->topic_base[ci] + di), p, len, NULL, 0u, NULL);
}

static void hex_of(const uint8_t *b, size_t len, char *out)
{
    size_t i;

    for (i = 0; i < len; ++i) {
        out[i * 2] = HEX[b[i] >> 4];
        out[i * 2 + 1] = HEX[b[i] & 15];
    }
    out[len * 2] = '\0';
}

/* ------------------------------------------------------------ 持久狀態與 framebuffer */

static void state_load(node *n)
{
    uint8_t b[NODE_STATE_LEN];

    n->state_valid = 1;
    n->failures = 0; n->missed = 0; n->last_interval = n->cfg.default_interval_s; n->offline = 0;
    n->panel_unsure = 0;
    n->state_saved_ok = 0;
    if (n->plat.store_get(n->plat.ctx, "state", b, sizeof(b)) == (int)NODE_STATE_LEN && b[0] == 1) {
        memcpy(n->state_saved, b, sizeof(b));
        n->state_saved_ok = 1;
        n->failures = (uint32_t)b[1] | ((uint32_t)b[2] << 8);
        n->missed = (uint32_t)b[3] | ((uint32_t)b[4] << 8);
        n->last_interval = (uint32_t)b[5] | ((uint32_t)b[6] << 8) | ((uint32_t)b[7] << 16) | ((uint32_t)b[8] << 24);
        n->offline = b[9];
        n->panel_unsure = b[11] != 0u;
        if (n->last_interval == 0u) {
            n->last_interval = n->cfg.default_interval_s;
        }
    }
    if (n->boot_unsure) {                    /* the store was behind the panel when the power went (see fb_restore): a full refresh is due until a present has succeeded */
        n->panel_unsure = 1;
    }
}

/* The persistent state is written only when it changed: the last bytes written (or read) are kept, and a save that would write the same bytes does nothing. Every flash write is a stall for
 * everybody who reads flash, so "save at the end of every round" must not cost a write when nothing happened. */
static void state_save(node *n)
{
    uint8_t b[NODE_STATE_LEN];

    memset(b, 0, sizeof(b));
    b[0] = 1;
    b[1] = (uint8_t)n->failures; b[2] = (uint8_t)(n->failures >> 8);
    b[3] = (uint8_t)n->missed; b[4] = (uint8_t)(n->missed >> 8);
    b[5] = (uint8_t)n->last_interval; b[6] = (uint8_t)(n->last_interval >> 8);
    b[7] = (uint8_t)(n->last_interval >> 16); b[8] = (uint8_t)(n->last_interval >> 24);
    b[9] = (uint8_t)n->offline;
    b[11] = (uint8_t)(n->panel_unsure ? 1u : 0u);
    if (n->state_saved_ok && memcmp(n->state_saved, b, sizeof(b)) == 0) {
        return;
    }
    if (n->plat.store_put(n->plat.ctx, "state", b, sizeof(b)) == 0) {
        memcpy(n->state_saved, b, sizeof(b));
        n->state_saved_ok = 1;
    }
}

/* 觸控校準（store "tcal"）：沒存過、壞掉、或被 reset 清掉＝板子的預設。 */
static void tcal_load(node *n)
{
    uint8_t b[EW_TCAL_STORE_LEN];
    ew_tcal c;

    n->tcal = ew_tcal_default();
    n->tcal_stored = 0;
    if (n->plat.store_get(n->plat.ctx, "tcal", b, sizeof(b)) == (int)EW_TCAL_STORE_LEN && ew_tcal_unpack(b, &c) == 0) {
        n->tcal = c;
        n->tcal_stored = 1;
    }
}

/* A board without a screen (gen_board.py: no display.scene in the profile): no framebuffer, no display callback, no picture in the store. */
static int has_screen(const node_board *b) { return b->screen_cap_id != NULL; }
/* The node has the whole picture in RAM: a screen, and not one that is drawn in pieces (display_rows). */
static int has_picture(const node *n) { return has_screen(n->cfg.board) && n->band_rows == 0; }

static unsigned bpp_of(const node_board *b)
{
    return b->scene.palette_count <= 2u ? 1u : (b->scene.palette_count <= 4u ? 2u : (b->scene.palette_count <= 16u ? 4u : 8u));
}

static size_t packed_size(const node_board *b)
{
    size_t px = (size_t)b->scene.width * (size_t)b->scene.height;
    return (px * bpp_of(b) + 7u) / 8u;
}

/* Size of the serialised ghost ledger (node_ghost_bytes); a board without a ledger (an emissive screen, no partial refresh) has none: 0. */
static size_t ghost_store_bytes(const node_board *b)
{
    size_t cols = ((size_t)b->scene.width + NODE_GHOST_TILE - 1u) / NODE_GHOST_TILE;
    size_t rows = ((size_t)b->scene.height + NODE_GHOST_TILE - 1u) / NODE_GHOST_TILE;

    return !b->emissive && b->ghost_hard != 0u && cols * rows <= (size_t)NODE_GHOST_MAX_TILES ? cols * rows * 2u : 0u;
}

/* What the store "fb" holds: the packed picture, followed by the ghost ledger (boards that have one). The ledger is stored with the picture in one piece, so the picture on the panel and its
 * afterimage are always from the same moment. */
static size_t store_bytes(const node_board *b)
{
    return packed_size(b) + ghost_store_bytes(b);
}

size_t node_fb_needed(const node_board *b)
{
    return (size_t)b->scene.width * (size_t)b->scene.height + (b->keeps_picture ? packed_size(b) + store_bytes(b) : 0u);
}

/* ------------------------------------------------------------ The picture of the panel in RAM, and its persistence
 *
 * Who owns what (one thing, one owner):
 *   - n->base is the owner of "what the panel shows": the last presented frame, packed. A present diffs the new frame against it (node_fb_diff_packed) and the ghost accounting reads the old
 *     pixels from it. It is updated after every present. Nothing reads the store for this, ever, except fb_restore once after boot.
 *   - The store "fb" (flash) is a copy of base (plus the ghost ledger) that is written later, when the device is idle (node_persist_flush). It exists so that the picture survives a sleep or a
 *     reboot, not to be consulted on every present.
 *   - The marker "fbmark" (one byte) is persisted BEFORE the first present that makes the store older than the panel and cleared when a flush made the store equal to the panel again. If the
 *     power fails in between, the next boot finds the marker: the store is not the panel, so the next present is a full refresh and the ghost ledger counts as high debt (the path of "a picture
 *     without a ledger").
 * The flush copies base and the ledger into n->stage while it holds the lock and writes from stage without it: the slow flash erase and write never run under the node lock and never delay a present. */

/* The persistence area is carved from the spare bytes behind the framebuffer (node_fb_needed): base (the packed frame) and stage (frame + ledger as stored). Without room there is no baseline and no
 * saving: every present is a full refresh and the picture does not survive a sleep (the same as a board that never had a scratch area). A board that keeps no picture (keeps_picture) has neither. */
static void persist_setup(node *n)
{
    const node_board *b = n->cfg.board;
    size_t pk = packed_size(b), sz = store_bytes(b);

    n->base = NULL;
    n->stage = NULL;
    if (has_picture(n) && b->keeps_picture && n->fb_spare >= pk + sz) {
        n->base = n->fb + n->fb_size;
        n->stage = n->base + pk;
    }
}

/* Pack the framebuffer (palette index per pixel) into dst: 1, 2, 4 or 8 bits per pixel by the size of the palette. */
static void fb_pack(const node *n, uint8_t *dst)
{
    const node_board *b = n->cfg.board;
    size_t px = (size_t)b->scene.width * (size_t)b->scene.height, i;
    unsigned bpp = bpp_of(b);

    memset(dst, 0, packed_size(b));
    for (i = 0; i < px; ++i) {
        size_t bit = i * bpp;
        dst[bit >> 3] |= (uint8_t)((n->fb[i] & ((1u << bpp) - 1u)) << (bit & 7u));
    }
}

/* The frame the panel is about to show is not what the store holds any more: remember that on flash before the panel changes (one byte, and only the first present after a flush writes it).
 * Called by the code that is going to present a picture that persist_commit will follow. */
static void persist_mark(node *n)
{
    static const uint8_t one = 1u;

    if (n->stage == NULL) {
        return;
    }
    n->persist_dirty = 1;
    if (!n->store_stale && n->plat.store_put(n->plat.ctx, "fbmark", &one, 1u) == 0) {
        n->store_stale = 1;
    }
}

/* The panel has been given n->fb: it is the new baseline, and the store is behind it until the next flush. */
static void persist_commit(node *n)
{
    if (n->stage == NULL) {
        return;
    }
    fb_pack(n, n->base);
    n->base_valid = 1;
    n->persist_dirty = 1;
    ++n->persist_gen;
}

/* Read the store into stage: 0 = no trusted picture; 1 = a picture without a ledger (older firmware stored it); 2 = a picture and its ledger (after the picture in stage). */
static int fb_load(node *n)
{
    const node_board *b = n->cfg.board;
    size_t pk = packed_size(b), sz = store_bytes(b);
    int len;

    if (n->stage == NULL) {
        return 0;
    }
    len = n->plat.store_get(n->plat.ctx, "fb", n->stage, sz);
    if (len == (int)sz && sz > pk) {
        return 2;
    }
    return len == (int)pk ? 1 : 0;
}

/* 沒有存過畫面（或存的讀不回來）時，framebuffer 的空白色：自己發光的螢幕（LCD）開機清成黑，所以空白是 black；
 * 反射式（電子紙）是紙的白，palette[0]。快照讀回的就是這份，要和面板上實際的一致。 */
static uint8_t blank_index(const node_board *b)
{
    unsigned i;

    if (b->emissive) {
        for (i = 0; i < b->scene.palette_count; ++i) {
            if (strcmp(b->scene.palette[i], "black") == 0) {
                return (uint8_t)i;
            }
        }
    }
    return 0u;
}

static void fb_restore(node *n)
{
    const node_board *b = n->cfg.board;
    size_t px = (size_t)b->scene.width * (size_t)b->scene.height, i;
    unsigned bpp = bpp_of(b);
    size_t pk = packed_size(b);
    int have;
    uint8_t mark = 0u;

    if (!has_picture(n)) {
        return;
    }
    have = fb_load(n);
    if (n->stage == NULL && b->keeps_picture && !n->fb_scratch_warned) {   /* once per boot: a board that does not keep a picture should not fill the remote log on every show */
        n->fb_scratch_warned = 1;
        logf_(n, "fb: no room for the baseline (%u spare bytes; node_fb_needed() gives enough): every refresh is a full one and the picture will not survive sleep", (unsigned)n->fb_spare);
    }
    memset(n->fb, blank_index(b), px);
    n->base_valid = 0;
    n->store_stale = n->stage != NULL && n->plat.store_get(n->plat.ctx, "fbmark", &mark, 1u) == 1 && mark == 1u;
    n->boot_unsure = 0;
    if (have != 0 && n->store_stale) {       /* the power went between "the panel is about to change" and "the store caught up": the store is not the panel */
        have = 1;                            /* so it is a picture without a ledger: the debt is unknown and counts as high; the next present is a full refresh */
        n->boot_unsure = 1;
        n->panel_unsure = 1;
        logf_(n, "fb: the stored picture was behind the panel when the power went, the next refresh is a full one");
    }
    if (n->ghost_ok) {                       /* ghost debt: no picture = nothing trusted on the panel, the next refresh is a full one, start from zero; a picture without a ledger (older firmware) = unknown, count it as high debt so the next update washes the panel once */
        node_ghost_fill(&n->ghost, have == 0 ? 0u : 0xFFFFu);
        if (have == 2 && node_ghost_unpack(&n->ghost, n->stage + pk, node_ghost_bytes(&n->ghost)) != 0) {
            node_ghost_fill(&n->ghost, 0xFFFFu);
        }
    }
    if (have == 0) {
        return;
    }
    for (i = 0; i < px; ++i) {
        size_t bit = i * bpp;
        n->fb[i] = (uint8_t)((n->stage[bit >> 3] >> (bit & 7u)) & ((1u << bpp) - 1u));
    }
    memcpy(n->base, n->stage, pk);           /* the stored picture is the baseline of the first diff */
    n->base_valid = 1;
}

/* 離線標記：右上角一個 10×10 的實心方塊（有 red 用 red，否則用第二個顏色）。只畫在要交給面板的這一次，不留：
 * 畫之前把底下的像素存進 under（呼叫端交給面板之後用 undraw_offline_marker 還回去）。
 * 以前是畫完再從存檔還原整張；沒有存檔的板子（LCD）還原出來是空白，離線時整個畫面被洗成白的（2026-11-21 真機）。 */
#define MARKER_SIZE 10
static void draw_offline_marker(node *n, uint8_t *fb, uint8_t *under)
{
    const node_board *b = n->cfg.board;
    unsigned i, idx = 1;
    int x, y, w = b->scene.width, h = b->scene.height;

    for (i = 0; i < b->scene.palette_count; ++i) {
        if (strcmp(b->scene.palette[i], "red") == 0) {
            idx = i;
        }
    }
    for (y = 2; y < 2 + MARKER_SIZE; ++y) {
        for (x = w - 12; x < w - 2; ++x) {
            if (x >= 0 && y < h) {
                under[(y - 2) * MARKER_SIZE + (x - (w - 12))] = fb[(size_t)y * (size_t)w + (size_t)x];
                fb[(size_t)y * (size_t)w + (size_t)x] = (uint8_t)idx;
            }
        }
    }
}

static void undraw_offline_marker(node *n, uint8_t *fb, const uint8_t *under)
{
    const node_board *b = n->cfg.board;
    int x, y, w = b->scene.width, h = b->scene.height;

    for (y = 2; y < 2 + MARKER_SIZE; ++y) {
        for (x = w - 12; x < w - 2; ++x) {
            if (x >= 0 && y < h) {
                fb[(size_t)y * (size_t)w + (size_t)x] = under[(y - 2) * MARKER_SIZE + (x - (w - 12))];
            }
        }
    }
}

/* ------------------------------------------------------------ BorrowLink 的接線 */

static int hook_send(void *ctx, const uint8_t *bytes, size_t len)
{
    node *n = (node *)ctx;
    return n->plat.net_send(n->plat.ctx, bytes, len);
}

static void hook_open(void *ctx, const bl_action *a)
{
    node *n = (node *)ctx;
    n->opened = 1;
    n->hub_id = a->peer_node_id;
}

static void hook_msg(void *ctx, const bl_msg_event *ev)
{
    node *n = (node *)ctx;

    switch (ev->kind) {
    case BL_MSG_EV_HEADER:
        n->cur = ev->header;
        n->cur_len = 0u;
        n->cur_overflow = 0;
        break;
    case BL_MSG_EV_PAYLOAD:
        if (n->cur_len + ev->size > sizeof(n->cur_payload)) {
            n->cur_overflow = 1;
        } else {
            memcpy(n->cur_payload + n->cur_len, ev->data, ev->size);
            n->cur_len += ev->size;
        }
        break;
    case BL_MSG_EV_END:
        if (n->cur.cmd == BORROWLINK_MSG_ACK) {
            (void)bl_msg_client_release_id(&n->client, n->cur.id);
            if (n->cur.status != BORROWLINK_ACK_ACCEPTED) {
                n->ack_rejected = 1;
            }
        } else if (n->cur.cmd == BORROWLINK_MSG_DELIVER) {
            n->deliver_ready = 1;
        }
        break;
    default:
        break;
    }
}

static void hook_end(void *ctx, const bl_action *a)
{
    node *n = (node *)ctx;
    n->finished = 1;
    n->end_type = a->type;
    n->end_reason = a->reset_reason;
}

static int handle_deliver(node *n);

/* 收一次（最多 timeout_ms）。一次只餵一個位元組，所以收到完整的 DELIVER 就停，先處理它（不會被下一則蓋掉）。
 * 回傳 0、NODE_RECV_TIMEOUT，或 -1（連線結束）。 */
static int pump(node *n, int timeout_ms)
{
    if (n->deliver_ready) {
        return 0;
    }
    if (n->in_off >= n->in_len) {
        int r = n->plat.net_recv(n->plat.ctx, n->in, sizeof(n->in), timeout_ms);

        if (r == NODE_RECV_TIMEOUT) {
            return NODE_RECV_TIMEOUT;
        }
        if (r == 0) {
            (void)bl_driver_link_closed(&n->drv);
            return -1;
        }
        if (r < 0) {
            (void)bl_driver_link_lost(&n->drv);
            return -1;
        }
        n->in_len = (size_t)r;
        n->in_off = 0u;
    }
    while (n->in_off < n->in_len) {
        bl_result rc = bl_driver_feed(&n->drv, &n->in[n->in_off++], 1u);

        if (n->finished) {
            return -1;
        }
        if (rc != BL_OK) {
            return -1;
        }
        if (n->deliver_ready) {
            break;
        }
    }
    return 0;
}

/* 做事直到 cond 成立、逾時或連線結束。途中收到的 DELIVER 會被處理（都是不阻塞的）。
 * 回傳 0 成立、NODE_RECV_TIMEOUT 逾時、-1 連線結束。 */
static int wait_until(node *n, int (*cond)(const node *), int timeout_ms)
{
    uint32_t start = now(n);

    for (;;) {
        uint32_t used;
        int r, left;

        if (cond(n)) {
            return 0;                        /* before the next message is served: a request that came together with the answer waited for finds the node as the answer made it (the Hub asks for the firmware's state right after it accepted the manifest) */
        }
        if (n->deliver_ready) {
            if (handle_deliver(n) != 0) {
                return -1;
            }
            continue;
        }
        if (n->finished) {
            return -1;
        }
        used = since(n, start);
        if (used >= (uint32_t)timeout_ms) {
            return NODE_RECV_TIMEOUT;
        }
        left = timeout_ms - (int)used;
        r = pump(n, left < 50 ? left : 50);
        if (r == -1) {
            return -1;
        }
        (void)bl_driver_tick(&n->drv, now(n));
    }
}

/* ------------------------------------------------------------ 送訊息 */

/* 一則邏輯訊息：標頭加兩段 payload（不必先拼成一塊，快照的像素直接從 framebuffer 送）。 */
static int send_msg(node *n, bl_msg_header *h, const uint8_t *a, size_t al, const uint8_t *b, size_t bl, uint16_t *out_id)
{
    uint8_t hb[BORROWLINK_MSG_HEADER_MAX];
    size_t hw = 0u;
    size_t total = al + bl;

    if (h->cmd == BORROWLINK_MSG_PUBLISH || h->cmd == BORROWLINK_MSG_SUBSCRIBE || h->cmd == BORROWLINK_MSG_UNSUBSCRIBE) {   /* 這三個要等 ACK：編號用到 ACK 來才放掉 */
        uint16_t id = 0u;
        if (bl_msg_client_alloc_id(&n->client, &id) != BL_OK) {
            return -1;
        }
        h->id = id;
        if (out_id != NULL) {
            *out_id = id;
        }
    }
    if (bl_msg_header_encode(hb, sizeof(hb), &hw, h) != BL_OK) {
        return -1;
    }
    if (bl_driver_send(&n->drv, hb, hw, total == 0u, 0) != BL_OK) {
        return -1;
    }
    if (al != 0u && bl_driver_send(&n->drv, a, al, bl == 0u, 0) != BL_OK) {
        return -1;
    }
    if (bl != 0u && bl_driver_send(&n->drv, b, bl, 1, 0) != BL_OK) {
        return -1;
    }
    return 0;
}

static int publish(node *n, uint16_t topic, const uint8_t *a, size_t al, const uint8_t *b, size_t bl, uint16_t *id)
{
    bl_msg_header h;

    if (n->cap_buf != NULL) {             /* 本機呼叫（node_local_call）：回覆不送出，寫進呼叫端的緩衝；網路 task 的 publish 一定在鎖內，看不到這個旗標 */
        if (topic == WEAVE_TOPIC_RPC_REPLY) {
            if (n->cap_len + al + bl > n->cap_cap) {
                n->cap_overflow = 1;
                return -1;
            }
            memcpy(n->cap_buf + n->cap_len, a, al);
            n->cap_len += al;
            if (bl != 0u) {
                memcpy(n->cap_buf + n->cap_len, b, bl);
                n->cap_len += bl;
            }
        }
        return 0;
    }

    memset(&h, 0, sizeof(h));
    h.cmd = BORROWLINK_MSG_PUBLISH;
    h.topic = topic;
    return send_msg(n, &h, a, al, b, bl, id);
}

static int send_ack(node *n, uint16_t id)
{
    bl_msg_header h;

    memset(&h, 0, sizeof(h));
    h.cmd = BORROWLINK_MSG_ACK;
    h.id = id;
    h.status = BORROWLINK_ACK_ACCEPTED;
    return send_msg(n, &h, NULL, 0u, NULL, 0u, NULL);
}

static uint16_t g_wait_id;
static int id_acked(const node *n) { return !bl_msg_client_is_pending(&n->client, g_wait_id); }
static int none_pending(const node *n) { return n->client.count == 0u; }
static int is_open(const node *n) { return n->opened; }
static int has_challenge(const node *n) { return n->auth_chal_ready; }

/* 送出（呼叫端要持鎖：a 可能是共用的 n->out）；之後不持鎖地等 ACK（publish_finish）。 */
static int publish_begin(node *n, uint16_t topic, const uint8_t *a, size_t al)
{
    uint16_t id = 0u;

    n->ack_rejected = 0;
    if (publish(n, topic, a, al, NULL, 0u, &id) != 0) {
        return -1;
    }
    g_wait_id = id;
    return 0;
}

static int publish_finish(node *n, int timeout_ms)
{
    if (wait_until(n, id_acked, timeout_ms) != 0) {
        return -1;
    }
    return n->ack_rejected ? -1 : 0;
}

static int publish_wait(node *n, uint16_t topic, const uint8_t *a, size_t al, int timeout_ms)
{
    int rc;

    lock_(n);
    rc = publish_begin(n, topic, a, al);
    unlock_(n);
    return rc != 0 ? -1 : publish_finish(n, timeout_ms);
}

/* ------------------------------------------------------------ 認證（docs/auth.md） */

static void auth_proof(node *n, int hub_side, const uint8_t *nonce_n, const uint8_t *nonce_h, uint8_t out[32])
{
    static const char L_HUB[] = "edgeweave-auth-v1:hub";
    static const char L_NODE[] = "edgeweave-auth-v1:node";
    uint8_t m[sizeof(L_NODE) + 8 + 8 + 16 + 16];
    size_t p = 0;
    const char *label = hub_side ? L_HUB : L_NODE;
    size_t ll = hub_side ? sizeof(L_HUB) - 1u : sizeof(L_NODE) - 1u;
    int i;

    memcpy(m, label, ll);
    p = ll;
    for (i = 0; i < 8; ++i) { m[p++] = (uint8_t)(n->node_id >> (56 - 8 * i)); }
    for (i = 0; i < 8; ++i) { m[p++] = (uint8_t)(n->hub_id >> (56 - 8 * i)); }
    memcpy(m + p, nonce_n, 16); p += 16;
    memcpy(m + p, nonce_h, 16); p += 16;
    node_hmac_sha256(n->cfg.key, n->cfg.key_len, m, p, out);
}

/* 回傳 0 通過。Hub 先證明它知道金鑰，我們驗證通過才送出自己的證明。 */
static int do_auth(node *n)
{
    uint8_t nonce_n[16];
    uint8_t buf[96];
    ncbor_w w;
    ncbor_r r;
    uint64_t pairs, i;
    const uint8_t *nonce_h = NULL, *proof_h = NULL;
    size_t nl = 0, pl = 0;
    uint8_t expect[32], mine[32];

    if (n->plat.random(n->plat.ctx, nonce_n, sizeof(nonce_n)) != 0) {
        return -1;
    }
    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "nonce");
    ncbor_w_bytes(&w, nonce_n, sizeof(nonce_n));
    n->auth_chal_ready = 0;
    if (publish_wait(n, WEAVE_TOPIC_AUTH, buf, w.len, 5000) != 0) {
        logf_(n, "auth: hello not accepted");
        return -1;
    }
    if (wait_until(n, has_challenge, 5000) != 0) {
        logf_(n, "auth: no challenge");
        return -1;
    }
    ncbor_r_init(&r, n->auth_chal, n->auth_chal_len);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ncbor_r_text(&r, &k, &kl) != 0) { return -1; }
        if (ncbor_text_is(k, kl, "nonce")) {
            if (ncbor_r_bytes(&r, &nonce_h, &nl) != 0) { return -1; }
        } else if (ncbor_text_is(k, kl, "proof")) {
            if (ncbor_r_bytes(&r, &proof_h, &pl) != 0) { return -1; }
        } else if (ncbor_r_skip(&r) != 0) {
            return -1;
        }
    }
    if (nonce_h == NULL || nl != 16u || proof_h == NULL || pl != 32u) {
        return -1;
    }
    auth_proof(n, 1, nonce_n, nonce_h, expect);
    if (!node_ct_equal(expect, proof_h, 32u)) {
        logf_(n, "auth: hub proof does not match");
        return -1;
    }
    n->peer_ok = 1;                          /* the Hub knows the key: from here its requests are served */
    auth_proof(n, 0, nonce_n, nonce_h, mine);
    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "proof");
    ncbor_w_bytes(&w, mine, sizeof(mine));
    if (publish_wait(n, WEAVE_TOPIC_AUTH, buf, w.len, 5000) != 0) {
        logf_(n, "auth: response not accepted");
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------ 能力宣告與資料 */

/* 宣告給 Hub 的方法：板子表裡的方法，扣掉要平台給了 hook 才做得到的那幾個（sys.firmware 的 last_crash／ack_crash、trial_log／ack_trial_log：沒有 crash_last／crash_ack、trial_read／trial_ack 就不宣告）。
 * The kinds whose methods are nothing but calls of the platform follow the same rule with every method (cap_declared then leaves out the kind): the board profile says what the hardware has,
 * and the system layer may serve a kind to its own apps with a driver of its own (audio.mic and audio.speaker as blobs), which is not the streaming the Hub would be promised.
 * 不宣告而不是宣告了再回 not_supported：Hub 的宣告檢查不認得新方法時整個能力會被拒絕（舊 Hub 對新韌體的 sys.firmware），沒有這個功能的板子不該冒這個險；Hub 也不用試。 */
static int mic_streams(const node *n) { return n->plat.mic_start != NULL && n->plat.mic_read != NULL && n->plat.mic_stop != NULL; }
static int speaker_streams(const node *n) { return n->plat.speaker_chunk != NULL && n->plat.speaker_stop != NULL; }

static int ota_writer(const node *n) { return n->plat.ota_begin != NULL && n->plat.ota_write != NULL && n->plat.ota_finish != NULL; }

static int method_declared(const node *n, const node_cap_desc *c, const char *method)
{
    if (strcmp(c->kind, "display.scene") == 0) { return strcmp(method, "snapshot") != 0 || has_picture(n); }
    if (strcmp(c->kind, "audio.mic") == 0) { return mic_streams(n); }
    if (strcmp(c->kind, "audio.speaker") == 0) { return speaker_streams(n) && (strcmp(method, "set_volume") != 0 || n->plat.speaker_set_volume != NULL); }
    if (strcmp(c->kind, "actuator.led") == 0) { return n->plat.led_set != NULL; }
    if (strcmp(c->kind, "audio.tone") == 0) { return n->plat.tone_play != NULL; }
    if (strcmp(c->kind, "sys.clock") == 0) { return n->plat.clock_now != NULL; }
    if (strcmp(c->kind, "sys.log") == 0) { return n->plat.log_tail != NULL; }
    if (strcmp(c->kind, "ui.widget") == 0 || strcmp(c->kind, "sys.install") == 0) { return n->plat.ext_call != NULL; }
    if (strcmp(c->kind, "display.backlight") == 0) {
        if (strcmp(method, "set") == 0) { return n->plat.backlight_set != NULL; }
        if (strcmp(method, "get") == 0) { return n->plat.backlight_get != NULL; }
        if (strcmp(method, "off") == 0) { return n->plat.screen_off != NULL; }
        if (strcmp(method, "idle") == 0) { return n->plat.screen_idle != NULL; }
        if (strcmp(method, "wake") == 0) { return n->plat.screen_wake != NULL; }
    }
    if (strcmp(c->kind, "sys.firmware") == 0) {
        if (strcmp(method, "begin") == 0 || strcmp(method, "chunk") == 0 || strcmp(method, "finish") == 0 || strcmp(method, "abort") == 0) { return ota_writer(n); }
        if (strcmp(method, "rescue") == 0) { return n->plat.ota_boot_factory != NULL; }
        if (strcmp(method, "last_crash") == 0) { return n->plat.crash_last != NULL; }
        if (strcmp(method, "ack_crash") == 0) { return n->plat.crash_ack != NULL; }
        if (strcmp(method, "trial_log") == 0) { return n->plat.trial_read != NULL; }
        if (strcmp(method, "ack_trial_log") == 0) { return n->plat.trial_ack != NULL; }
    }
    if (strcmp(c->kind, "sys.debug") == 0) {
        if (strcmp(method, "status") == 0) { return n->plat.debug_status != NULL; }
        if (strcmp(method, "enable") == 0) { return n->plat.debug_enable != NULL; }
        if (strcmp(method, "disable") == 0) { return n->plat.debug_disable != NULL; }
        if (strcmp(method, "log") == 0) { return n->plat.debug_read != NULL; }
        if (strcmp(method, "ack_log") == 0) { return n->plat.debug_ack != NULL; }
    }
    return 1;
}

int node_can(const node *n, const node_cap_desc *cap, const char *method) { return method_declared(n, cap, method); }

/* May the peer of this node have the method? The peer of a node without a key proved nothing (do_auth is not run: whoever answers at the Hub's address is "the Hub"), so the methods that replace
 * what the device runs, or open it up, are not its: writing and switching firmware, and Debug Mode. What it reads stays (the version, the record of a crash, the trial log), and so does everything a Hub on
 * the same machine needs. One rule for the two places that must agree: what the manifest announces (announced) and what a request from the network is given (dispatch_req). A local call is not asked. */
static int peer_may(const node *n, const char *kind, const char *method)
{
    if (n->cfg.key != NULL || n->cfg.trust_unproven_hub) {
        return 1;
    }
    if (strcmp(kind, "sys.firmware") == 0) {
        return strcmp(method, "begin") != 0 && strcmp(method, "chunk") != 0 && strcmp(method, "finish") != 0 && strcmp(method, "abort") != 0 && strcmp(method, "restart") != 0 &&
               strcmp(method, "rescue") != 0;
    }
    if (strcmp(kind, "sys.debug") == 0) {
        return strcmp(method, "status") == 0;
    }
    return 1;
}

/* What the manifest says the Hub may call: what this boot can do (method_declared), less what this peer may not have. */
static int announced(const node *n, const node_cap_desc *c, const char *method)
{
    return method_declared(n, c, method) && peer_may(n, c->kind, method);
}

/* How many methods of the capability are declared; in *yes whether the capability is: one that has methods and can do none of them on this boot is not.
 * It keeps its topics (node_init gives them by the board table), so the numbers of the others do not depend on which drivers are there. */
static unsigned cap_declared(const node *n, const node_cap_desc *c, int *yes)
{
    unsigned j, count = 0u;

    for (j = 0; j < c->nmethods; ++j) {
        count += announced(n, c, c->methods[j]) ? 1u : 0u;
    }
    *yes = c->nmethods == 0u || count > 0u;
    return count;
}

/* The platform's Bluetooth address for the manifest, only when it is exactly what the Hub takes ("AA:BB:CC:DD:EE:FF", upper case, colons): a malformed one would be recorded there as a problem, so it is left out. */
static int manifest_ble(node *n, char *out, size_t cap)
{
    unsigned i;

    if (n->plat.ble_addr == NULL || cap < 18u || n->plat.ble_addr(n->plat.ctx, out, cap) != 0) {
        return 0;
    }
    for (i = 0; i < 17u; ++i) {
        const char c = out[i];
        const int hex = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F');

        if (i % 3u == 2u ? c != ':' : !hex) {
            return 0;
        }
    }
    return out[17] == '\0';
}

static size_t build_manifest(node *n, uint8_t *buf, size_t cap)
{
    const node_board *b = n->cfg.board;
    ncbor_w w;
    unsigned i, j, ncaps = 0u;
    int yes;
    char ble[24];
    const int has_ble = manifest_ble(n, ble, sizeof(ble));

    const int has_sdk = (b->sdk_version != NULL && b->sdk_version[0] != '\0') ? 1 : 0;
    ncbor_w_init(&w, buf, cap);
    ncbor_w_map(&w, (WEAVE_CONTRACT_VERSION > 0 ? 7u : 6u) + (has_ble ? 1u : 0u) + ((WEAVE_CONTRACT_VERSION > 0 && has_sdk) ? 1u : 0u));
    ncbor_w_text(&w, "auth");
    ncbor_w_text(&w, n->cfg.key != NULL ? "" : (n->cfg.token != NULL ? n->cfg.token : ""));
    ncbor_w_text(&w, "name");
    ncbor_w_text(&w, n->cfg.name);
    ncbor_w_text(&w, "node_id");
    ncbor_w_uint(&w, n->node_id);
    ncbor_w_text(&w, "boot_id");
    ncbor_w_text(&w, n->boot_id);
    ncbor_w_text(&w, "board");
    ncbor_w_text(&w, b->board);
#if WEAVE_CONTRACT_VERSION > 0
    /* The contract this firmware was built against: a Hub that is older tolerates fields it does not know (contract evolution rule). Version 0 sends nothing. */
    ncbor_w_text(&w, "contract_version");
    ncbor_w_uint(&w, WEAVE_CONTRACT_VERSION);
#endif
    if (has_ble) {
        ncbor_w_text(&w, "ble");
        ncbor_w_text(&w, ble);
    }
#if WEAVE_CONTRACT_VERSION > 0
    if (has_sdk) {                  /* Manifest.sdk_version（選填，契約 v5）：編譯時 SDK 版別；舊 Hub 容忍並略過（peer 版本較新），Hub 只記錄不用於門禁 */
        ncbor_w_text(&w, "sdk_version");
        ncbor_w_text(&w, b->sdk_version);
    }
#endif
    ncbor_w_text(&w, "caps");
    for (i = 0; i < b->ncaps; ++i) {
        (void)cap_declared(n, &b->caps[i], &yes);
        ncaps += yes ? 1u : 0u;
    }
    ncbor_w_array(&w, ncaps);
    for (i = 0; i < b->ncaps; ++i) {
        const node_cap_desc *c = &b->caps[i];
        const unsigned declared = cap_declared(n, c, &yes);

        if (!yes) {
            continue;
        }
        ncbor_w_map(&w, 5);
        ncbor_w_text(&w, "id");
        ncbor_w_text(&w, c->id);
        ncbor_w_text(&w, "kind");
        ncbor_w_text(&w, c->kind);
        ncbor_w_text(&w, "spec");
        if (strcmp(c->kind, "node.sleep") == 0) {
            ncbor_w_map(&w, 1);
            ncbor_w_text(&w, "deep");
            ncbor_w_bool(&w, n->cfg.deep);
        } else {
            ncbor_w_raw(&w, c->spec, c->spec_len);
        }
        ncbor_w_text(&w, "data");
        ncbor_w_map(&w, c->ndata);
        for (j = 0; j < c->ndata; ++j) {
            ncbor_w_text(&w, c->data[j]);
            ncbor_w_uint(&w, (uint64_t)(n->topic_base[i] + j));
        }
        ncbor_w_text(&w, "methods");
        ncbor_w_array(&w, declared);
        for (j = 0; j < c->nmethods; ++j) {
            if (announced(n, c, c->methods[j])) {
                ncbor_w_text(&w, c->methods[j]);
            }
        }
    }
    return w.overflow ? 0u : w.len;
}

static const char *const WAKE_NAMES[] = {"first_boot", "timer", "button", "other"};

static int publish_data(node *n, const char *kind, const char *data, const uint8_t *p, size_t len)
{
    unsigned ci, di;

    return find_point(n, kind, data, &ci, &di) != 0 ? 0 : publish_point(n, ci, di, p, len);
}

/* 電源紀錄的 lat（契約 LatEntry 的清單）：有互動（次數不為 0）的種類，每個階段一筆。 */
static unsigned lat_count(const node_lat_stat *st)
{
    unsigned b, total = 0u;

    for (b = 0; b < WEAVE_LAT_BUCKETS; ++b) {
        total += st->hist[b];
    }
    return total;
}

static unsigned lat_entries(const node_lat_record *r)
{
    unsigned k, p, n = 0u;

    for (k = 0; k < WEAVE_LATKIND__COUNT; ++k) {
        for (p = 0; p < WEAVE_LATPHASE__COUNT; ++p) {
            n += lat_count(&r->stat[k][p]) > 0u ? 1u : 0u;
        }
    }
    return n;
}

/* PowerRecord.lat_why (list of contract LatWhyEntry): one entry for every kind of interaction and class of refresh that happened. */
static unsigned lat_why_entries(const node_lat_record *r)
{
    unsigned k, y, n = 0u;

    for (k = 0; k < WEAVE_LATKIND__COUNT; ++k) {
        for (y = 0; y < WEAVE_LATWHY__COUNT; ++y) {
            n += r->why[k][y] > 0u ? 1u : 0u;
        }
    }
    return n;
}

static void put_lat_why(ncbor_w *w, const node_lat_record *r, unsigned nentries)
{
    static const char *const kinds[] = WEAVE_LATKIND_NAMES;
    static const char *const whys[] = WEAVE_LATWHY_NAMES;
    unsigned k, y;

    ncbor_w_text(w, "lat_why");
    ncbor_w_array(w, nentries);
    for (k = 0; k < WEAVE_LATKIND__COUNT; ++k) {
        for (y = 0; y < WEAVE_LATWHY__COUNT; ++y) {
            if (r->why[k][y] == 0u) {
                continue;
            }
            ncbor_w_map(w, 3);
            ncbor_w_text(w, "kind");
            ncbor_w_text(w, kinds[k]);
            ncbor_w_text(w, "why");
            ncbor_w_text(w, whys[y]);
            ncbor_w_text(w, "count");
            ncbor_w_uint(w, r->why[k][y]);
        }
    }
}

static void put_lat(ncbor_w *w, const node_lat_record *r, unsigned nentries)
{
    static const char *const kinds[] = WEAVE_LATKIND_NAMES;
    static const char *const phases[] = WEAVE_LATPHASE_NAMES;
    unsigned k, p, b;

    ncbor_w_text(w, "lat");
    ncbor_w_array(w, nentries);
    for (k = 0; k < WEAVE_LATKIND__COUNT; ++k) {
        for (p = 0; p < WEAVE_LATPHASE__COUNT; ++p) {
            const node_lat_stat *st = &r->stat[k][p];

            if (lat_count(st) == 0u) {
                continue;
            }
            ncbor_w_map(w, 4);
            ncbor_w_text(w, "kind");
            ncbor_w_text(w, kinds[k]);
            ncbor_w_text(w, "phase");
            ncbor_w_text(w, phases[p]);
            ncbor_w_text(w, "hist");
            ncbor_w_array(w, WEAVE_LAT_BUCKETS);
            for (b = 0; b < WEAVE_LAT_BUCKETS; ++b) {
                ncbor_w_uint(w, st->hist[b]);
            }
            ncbor_w_text(w, "max");
            ncbor_w_uint(w, st->max);
        }
    }
}

static int publish_woke(node *n, int reason)
{
    ncbor_w w;
    const char *reset = NULL;
    uint32_t boot = 0u;
    node_power_record pw;
    int have_power;
    unsigned i, nlat = 0u, nwhy = 0u;

    memset(&pw, 0, sizeof(pw));
    if (n->plat.boot_info != NULL) {
        n->plat.boot_info(n->plat.ctx, &reset, &boot);
    }
    ncbor_w_init(&w, n->out, sizeof(n->out));
    have_power = n->plat.power_record != NULL && n->plat.power_record(n->plat.ctx, &pw) == 0;

    ncbor_w_map(&w, 4 + (reset != NULL ? 1 : 0) + (boot != 0u ? 1 : 0) + (have_power ? 1 : 0) + (n->fail_n > 0u ? 1 : 0));
    ncbor_w_text(&w, "reason");
    ncbor_w_text(&w, WAKE_NAMES[reason >= 0 && reason < 4 ? reason : 3]);
    ncbor_w_text(&w, "missed");
    ncbor_w_uint(&w, n->missed);
    ncbor_w_text(&w, "failures");
    ncbor_w_uint(&w, n->failures);
    ncbor_w_text(&w, "offline");
    ncbor_w_bool(&w, n->offline);
    if (reset != NULL) {
        ncbor_w_text(&w, "reset");
        ncbor_w_text(&w, reset);
    }
    if (boot != 0u) {
        ncbor_w_text(&w, "boot");
        ncbor_w_uint(&w, boot);
    }
    if (n->fail_n > 0u) {                 /* why the rounds since the last report did not connect (RAM only; cleared once this report is out) */
        static const char *const codes[] = WEAVE_FAILCODE_NAMES;

        ncbor_w_text(&w, "fail_log");
        ncbor_w_array(&w, n->fail_n);
        static const char *const steps[] = WEAVE_FAILSTEP_NAMES;

        for (i = 0; i < n->fail_n; ++i) {
            const node_fail *f = &n->fail_log[i];
            const int has_step = f->step != WEAVE_FAILSTEP_UNKNOWN && f->step < WEAVE_FAILSTEP__COUNT;

            ncbor_w_map(&w, 2 + (has_step ? 1 : 0) + (f->raw != 0 ? 1 : 0));
            ncbor_w_text(&w, "code");
            ncbor_w_text(&w, codes[f->code < WEAVE_FAILCODE__COUNT ? f->code : WEAVE_FAILCODE_OTHER]);
            ncbor_w_text(&w, "ms");
            ncbor_w_uint(&w, f->ms);
            if (has_step) {
                ncbor_w_text(&w, "step");
                ncbor_w_text(&w, steps[f->step]);
            }
            if (f->raw != 0) {
                ncbor_w_text(&w, "raw");
                ncbor_w_int(&w, f->raw);
            }
        }
    }
    if (have_power) {
        ncbor_w_text(&w, "power");
        nlat = lat_entries(&pw.lat);
        nwhy = lat_why_entries(&pw.lat);
        ncbor_w_map(&w, 7 + (pw.pct >= 0 ? 1 : 0) + (pw.vbus >= 0 ? 1 : 0) + (nlat > 0u ? 1 : 0) + (nwhy > 0u ? 1 : 0) + (pw.has_win ? 1 : 0) + (pw.has_win && pw.ip_n > 0u ? 1 : 0) + (pw.has_current ? 1 : 0));
        ncbor_w_text(&w, "mv");
        ncbor_w_uint(&w, pw.mv);
        if (pw.pct >= 0) {
            ncbor_w_text(&w, "pct");
            ncbor_w_uint(&w, (uint64_t)pw.pct);
        }
        if (pw.vbus >= 0) {
            ncbor_w_text(&w, "vbus");
            ncbor_w_bool(&w, pw.vbus);
        }
        ncbor_w_text(&w, "awake_ms");
        ncbor_w_array(&w, 4);
        for (i = 0; i < 4; ++i) {
            ncbor_w_uint(&w, pw.awake_ms[i]);
        }
        ncbor_w_text(&w, "asleep_ms");
        ncbor_w_uint(&w, pw.asleep_ms);
        ncbor_w_text(&w, "ticks");
        ncbor_w_uint(&w, pw.ticks);
        ncbor_w_text(&w, "syncs");
        ncbor_w_uint(&w, pw.syncs);
        ncbor_w_text(&w, "wakes");
        ncbor_w_uint(&w, pw.wakes);
        ncbor_w_text(&w, "wifi_ms");
        ncbor_w_uint(&w, pw.wifi_ms);
        if (pw.has_current) {                     /* 電池電流（契約 PowerRecord.current_ma）：放電為負、充電為正；量不到就省略 */
            ncbor_w_text(&w, "current_ma");
            ncbor_w_int(&w, pw.current_ma);
        }
        if (pw.has_win) {                     /* the sync windows: how many reached the Hub, and how long the IP took in the last few (a platform of the version before does not report them) */
            const uint32_t ipn = pw.ip_n < NODE_IP_LOG ? pw.ip_n : NODE_IP_LOG;

            ncbor_w_text(&w, "syncs_ok");
            ncbor_w_uint(&w, pw.syncs_ok);
            if (ipn > 0u) {
                ncbor_w_text(&w, "ip");
                ncbor_w_array(&w, ipn);
                for (i = 0; i < ipn; ++i) {
                    ncbor_w_map(&w, 2);
                    ncbor_w_text(&w, "ms");
                    ncbor_w_uint(&w, pw.ip_ms[i]);
                    ncbor_w_text(&w, "direct");
                    ncbor_w_bool(&w, pw.ip_direct[i] != 0);
                }
            }
        }
        if (nlat > 0u) {
            put_lat(&w, &pw.lat, nlat);
        }
        if (nwhy > 0u) {
            put_lat_why(&w, &pw.lat, nwhy);
        }
    }
    if (publish_data(n, "node.sleep", "woke", n->out, w.len) != 0) {
        return -1;
    }
    n->fail_n = 0u;                       /* the Hub has them now */
    if (have_power && n->plat.power_record_sent != NULL) {
        n->plat.power_record_sent(n->plat.ctx);
    }
    return 0;
}

/* 第 key 顆 input.button（依板子宣告的順序從 0 起算）的 event 數據點發一則；沒有這一顆就什麼都不做。 */
static int publish_button_at(node *n, int key, int code)
{
    static const char *const names[] = {"", "down", "up", "click", "long"};
    unsigned i, j;
    int seen = 0;
    ncbor_w w;

    if (code < 1 || code > 4 || key < 0) {
        return 0;
    }
    for (i = 0; i < n->cfg.board->ncaps; ++i) {
        const node_cap_desc *c = &n->cfg.board->caps[i];

        if (strcmp(c->kind, "input.button") != 0 || seen++ != key) {
            continue;
        }
        for (j = 0; j < c->ndata; ++j) {
            if (strcmp(c->data[j], "event") == 0) {
                ncbor_w_init(&w, n->out, sizeof(n->out));
                ncbor_w_text(&w, names[code]);
                return publish_point(n, i, j, n->out, w.len);
            }
        }
    }
    return 0;
}

static int publish_button(node *n, int code) { return publish_button_at(n, 0, code); }

/* 按鍵喚醒：醒來時按鍵多半已經放開，平台看不到它，所以核心補發叫醒的那一顆的 down、up、click。 */
static int publish_wake_button(node *n)
{
    int key = n->plat.wake_key != NULL ? n->plat.wake_key(n->plat.ctx) : -1;

    if (key < 0) {
        key = 0;
    }
    return publish_button_at(n, key, 1) || publish_button_at(n, key, 2) || publish_button_at(n, key, 3);
}

static int publish_touch(node *n, int kind, int32_t x, int32_t y)
{
    static const char *const names[] = {"", "tap", "down", "move", "up"};
    ncbor_w w;

    if (kind < 1 || kind > 4) {
        return 0;
    }
    if (n->cfg.touch_calibration) {   /* poll_touch 給的是晶片的原始座標：套用校準（夾進螢幕範圍）才是螢幕座標 */
        int sx = 0, sy = 0;
        ew_tcal_apply(&n->tcal, (int)x, (int)y, (int)n->cfg.board->scene.width, (int)n->cfg.board->scene.height, &sx, &sy);
        x = sx;
        y = sy;
    }
    if (x < 0 || y < 0) {
        return 0;
    }
    ncbor_w_init(&w, n->out, sizeof(n->out));
    ncbor_w_map(&w, 3);
    ncbor_w_text(&w, "kind");
    ncbor_w_text(&w, names[kind]);
    ncbor_w_text(&w, "x");
    ncbor_w_uint(&w, (uint64_t)x);
    ncbor_w_text(&w, "y");
    ncbor_w_uint(&w, (uint64_t)y);
    return publish_data(n, "input.touch", "event", n->out, w.len);
}

/* display.backlight 的 state 數據點：螢幕亮或滅的那一刻 */
static int publish_screen_state(node *n, int on, int why)
{
    static const char *const names[] = WEAVE_SCREENWHY_NAMES;
    ncbor_w w;

    if (why < 0 || why >= WEAVE_SCREENWHY__COUNT) {
        return 0;
    }
    ncbor_w_init(&w, n->out, sizeof(n->out));
    ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "on");
    ncbor_w_bool(&w, on != 0);
    ncbor_w_text(&w, "why");
    ncbor_w_text(&w, names[why]);
    return publish_data(n, "display.backlight", "state", n->out, w.len);
}

/* 讀一輪感測器。send＝1：發布給 Hub（同時交給 on_publish）；send＝0：只交給 on_publish（沒有連線時的本機取樣）。回傳交出的數據點數，送失敗回 -1。 */
static int sample_sensors(node *n, int send)
{
    static const struct { int which; const char *kind; const char *data; } S[] = {
        {NODE_SENSOR_TEMP, "sense.temperature", "value"}, {NODE_SENSOR_HUMIDITY, "sense.humidity", "value"},
        {NODE_SENSOR_BATTERY, "sense.battery", "value"}, {NODE_SENSOR_BATTERY_MV, "sense.battery", "voltage"}};
    unsigned i, ci, di;
    int count = 0;

    for (i = 0; i < 4; ++i) {
        double v;
        ncbor_w w;

        if (cap_of_kind(n, S[i].kind) == NULL || n->plat.read_sensor == NULL ||
            n->plat.read_sensor(n->plat.ctx, S[i].which, &v) != 0) {
            continue;
        }
        ncbor_w_init(&w, n->out, sizeof(n->out));
        ncbor_w_f64(&w, v);
        if (send) {
            if (publish_data(n, S[i].kind, S[i].data, n->out, w.len) != 0) {
                return -1;
            }
            ++count;
        } else if (find_point(n, S[i].kind, S[i].data, &ci, &di) == 0 && n->plat.on_publish != NULL) {
            n->plat.on_publish(n->plat.ctx, n->cfg.board->caps[ci].id, n->cfg.board->caps[ci].data[di], n->out, w.len);
            ++count;
        }
    }
    return send ? 0 : count;
}

static int publish_sensors(node *n) { return sample_sensors(n, 1); }

/* ------------------------------------------------------------ RPC */

typedef struct {
    uint64_t id;
    char cap[40];
    char method[40];
    const uint8_t *args;
    size_t args_len;
} rpc_req;

/* The one way a text that came from outside gets into a field of a fixed size: what does not fit is left out, by whole characters, since the field goes out again as a text. */
static void copy_trunc(char *dst, size_t cap, const char *s, size_t len)
{
    const size_t k = ncbor_text_cut(s, len, cap - 1u);
    memcpy(dst, s, k);
    dst[k] = '\0';
}

/* 讀 RpcRequest；overflow 時只嘗試讀出 id（它在訊息最前面）。回傳 0 成功。 */
static int parse_rpc(const uint8_t *p, size_t len, rpc_req *q, int partial)
{
    ncbor_r r;
    uint64_t pairs, i;

    memset(q, 0, sizeof(*q));
    ncbor_r_init(&r, p, len);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k, *v;
        size_t kl, vl;

        if (ncbor_r_text(&r, &k, &kl) != 0) { return -1; }
        if (ncbor_text_is(k, kl, "id")) {
            if (ncbor_r_uint(&r, &q->id) != 0) { return -1; }
            if (partial) { return 0; }
        } else if (ncbor_text_is(k, kl, "cap")) {
            if (ncbor_r_text(&r, &v, &vl) != 0) { return -1; }
            copy_trunc(q->cap, sizeof(q->cap), v, vl);
        } else if (ncbor_text_is(k, kl, "method")) {
            if (ncbor_r_text(&r, &v, &vl) != 0) { return -1; }
            copy_trunc(q->method, sizeof(q->method), v, vl);
        } else if (ncbor_text_is(k, kl, "args")) {
            size_t start = r.pos;
            if (ncbor_r_skip(&r) != 0) { return -1; }
            q->args = p + start;
            q->args_len = r.pos - start;
        } else if (ncbor_r_skip(&r) != 0) {
            return -1;
        }
    }
    return 0;
}

/* 回覆：{id, ok, result|error}。result 的內容由 build 寫進 out（已經寫了 map 標頭之後的欄位），tail 是接在後面的原始位元組（快照的像素）。 */
static int reply_error(node *n, uint64_t id, const char *msg)
{
    ncbor_w w;

    ncbor_w_init(&w, n->out, sizeof(n->out));
    ncbor_w_map(&w, 3);
    ncbor_w_text(&w, "id");
    ncbor_w_uint(&w, id);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 0);
    ncbor_w_text(&w, "error");
    ncbor_w_text(&w, msg);
    return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
}

static void reply_head(ncbor_w *w, node *n, uint64_t id, unsigned result_pairs)
{
    ncbor_w_init(w, n->out, sizeof(n->out));
    ncbor_w_map(w, 3);
    ncbor_w_text(w, "id");
    ncbor_w_uint(w, id);
    ncbor_w_text(w, "ok");
    ncbor_w_bool(w, 1);
    ncbor_w_text(w, "result");
    ncbor_w_map(w, result_pairs);
}

static int reply_ok_flag(node *n, uint64_t id, int ok, const char *error)
{
    ncbor_w w;

    reply_head(&w, n, id, ok ? 1u : 2u);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, ok);
    if (!ok) {
        ncbor_w_text(&w, "error");
        ncbor_w_text(&w, error);
    }
    return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
}

static int check_next_wake(int64_t v, char *err, size_t cap)
{
    if (v < 1 || v > (int64_t)MAX_NEXT_WAKE_S) {
        snprintf(err, cap, "bad_next_wake: next_wake_seconds must be an integer from 1 to %u (got %lld)", (unsigned)MAX_NEXT_WAKE_S,
                 (long long)v);
        return -1;
    }
    return 0;
}

static void note_hint(node *n, uint32_t seconds)
{
    n->hint_set = 1;
    n->hint_s = seconds;
    n->hint_at = now(n);
    n->answer_sleep_s = seconds;
}

/* When one round has several shows the strongest refresh wins: full > partial (forced) > ambient (nobody operating) > auto. */
static int refresh_stronger(int cur, int now_req)
{
    static const int strength[] = {0, 3, 2, 1};   /* indexed by NODE_REFRESH_AUTO, FULL, PARTIAL, AMBIENT */

    return strength[now_req] > strength[cur] ? now_req : cur;
}

/* An integer of a capability's spec (a CBOR map of the profile); `none` when it is not there. */
static int64_t spec_int(const node_cap_desc *cap, const char *key, int64_t none)
{
    ncbor_r r;
    uint64_t pairs, i;

    if (cap == NULL) { return none; }
    ncbor_r_init(&r, cap->spec, cap->spec_len);
    if (ncbor_r_map(&r, &pairs) != 0) { return none; }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        int64_t v;

        if (ncbor_r_text(&r, &k, &kl) != 0) { return none; }
        if (ncbor_text_is(k, kl, key)) { return ncbor_r_int(&r, &v) == 0 ? v : none; }
        if (ncbor_r_skip(&r) != 0) { return none; }
    }
    return none;
}

/* What a scene is checked against. The node renders more elements than the spec tells apps when the board keeps room for the system's overlay (board.toml system_elements). That room belongs to the system layer on
 * this device: it composes the app's scene, its chrome and the overlay, and holds the app to the spec itself (ew_scene_fg_max). A scene that comes from the Hub is an app's scene and nothing else. */
static weave_spec scene_limits(const node *n)
{
    weave_spec sp = n->cfg.board->scene;

    if (n->call_origin != NODE_ORIGIN_LOCAL) {
        const int64_t told = spec_int(cap_of_kind(n, "display.scene"), "max_elements", (int64_t)sp.max_elements);

        if (told > 0 && told < (int64_t)sp.max_elements) {
            sp.max_elements = (uint32_t)told;
        }
    }
    return sp;
}

/* Draw a scene that passed weave_validate and send it to the panel piece by piece (band_rows). 0 = the whole picture is on the panel. */
static int present_rows(node *n, const weave_scene *scene)
{
    const weave_spec *sp = &n->cfg.board->scene;
    int rc = 0, y;

    n->lat.t_draw = n->lat.t_start = now(n);
    for (y = 0; y < sp->height && rc == 0; y += n->band_rows) {
        const int rows = sp->height - y < n->band_rows ? sp->height - y : n->band_rows;

        (void)weave_render_rows(sp, scene, y, rows, n->fb, (size_t)n->band_rows * (size_t)sp->width);
        rc = n->plat.display_rows(n->plat.ctx, n->fb, sp->width, y, rows);
    }
    n->lat.t_end = now(n);
    n->lat.partial = 0;
    n->lat.why = NODE_WHY_NO_PARTIAL;
    n->lat.fast = 0;
    n->lat.area_pct = 100u;
    n->lat.ghost = 0u;
    n->lat.rect.x = 0; n->lat.rect.y = 0; n->lat.rect.w = sp->width; n->lat.rect.h = sp->height;
    ++n->lat.seq;
    n->result.presented = 1;
    n->result.present_mode = NODE_PRESENT_FULL;
    n->result.present_rect = n->lat.rect;
    return rc;
}

static int rpc_show(node *n, const rpc_req *q)
{
    ncbor_r r;
    uint64_t pairs, i;
    weave_scene scene;
    int have_scene = 0, have_hint = 0;
    int64_t hint = 0;
    int refresh = NODE_REFRESH_AUTO;
    char err[96];
    weave_status st;
    const uint8_t *scene_raw = NULL;
    size_t scene_raw_len = 0u;
    const int local = n->call_origin == NODE_ORIGIN_LOCAL;
    const weave_spec limits = scene_limits(n);

    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return reply_error(n, q->id, "bad_args: args is not a map");
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;

        if (ncbor_r_text(&r, &k, &kl) != 0) { return reply_error(n, q->id, "bad_args: unreadable key"); }
        if (ncbor_text_is(k, kl, "refresh")) {
            const char *v;
            size_t vl;

            if (ncbor_r_text(&r, &v, &vl) != 0) { return reply_error(n, q->id, "bad_refresh: not text"); }
            if (ncbor_text_is(v, vl, "auto")) { refresh = NODE_REFRESH_AUTO; }
            else if (ncbor_text_is(v, vl, "full")) { refresh = NODE_REFRESH_FULL; }
            else if (ncbor_text_is(v, vl, "partial")) { refresh = NODE_REFRESH_PARTIAL; }
            else if (ncbor_text_is(v, vl, "ambient")) { refresh = NODE_REFRESH_AMBIENT; }
            else { return reply_ok_flag(n, q->id, 0, "bad_refresh: refresh must be auto, full, partial or ambient"); }
        } else if (ncbor_text_is(k, kl, "scene")) {
            size_t s0 = r.pos;

            if (node_scene_decode(n, &r, &scene, err, sizeof(err)) != 0) {
                return reply_ok_flag(n, q->id, 0, err);
            }
            scene_raw = q->args + s0;
            scene_raw_len = r.pos - s0;
            have_scene = 1;
        } else if (ncbor_text_is(k, kl, "next_wake_seconds")) {
            if (ncbor_r_int(&r, &hint) != 0) { return reply_error(n, q->id, "bad_next_wake: not an integer"); }
            have_hint = 1;
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args: unreadable field");
        }
    }
    if (!have_scene) {
        return reply_error(n, q->id, "bad_args: scene is required");
    }
    if (have_hint && check_next_wake(hint, err, sizeof(err)) != 0) {
        return reply_error(n, q->id, err);
    }
    if (n->plat.scene_gate != NULL && n->plat.scene_gate(n->plat.ctx, n->call_origin) == NODE_GATE_STASH) {
        /* 不是前景的 app：照常驗證、回覆成功，但不渲染，原始場景交給平台存起來（之後點開它才顯示） */
        st = weave_validate(&limits, &scene);
        if (st.code != WEAVE_OK) {
            snprintf(err, sizeof(err), "element #%d: %s", (int)st.element, weave_code_name(st.code));
            return reply_ok_flag(n, q->id, 0, err);
        }
        if (n->plat.scene_stash != NULL) {
            n->plat.scene_stash(n->plat.ctx, scene_raw, scene_raw_len);
        }
    } else if (n->band_rows != 0) {
        st = weave_validate(&limits, &scene);
        if (st.code != WEAVE_OK) {
            snprintf(err, sizeof(err), "element #%d: %s", (int)st.element, weave_code_name(st.code));
            return reply_ok_flag(n, q->id, 0, err);
        }
        if (present_rows(n, &scene) != 0) {
            return reply_ok_flag(n, q->id, 0, "display_failed: the panel did not take the picture");
        }
    } else {
        st = weave_render(&limits, &scene, n->fb, n->fb_size);
        if (st.code != WEAVE_OK) {
            snprintf(err, sizeof(err), "element #%d: %s", (int)st.element, weave_code_name(st.code));
            return reply_ok_flag(n, q->id, 0, err);
        }
        if (n->plat.scene_drawn != NULL) {
            n->plat.scene_drawn(n->plat.ctx, n->fb, n->cfg.board->scene.width, n->cfg.board->scene.height);
        }
        n->fb_dirty = 1;
        n->refresh_req = refresh_stronger(n->refresh_req, refresh);
    }
    if (!local) {                       /* 本機呼叫不是「Hub 的 app 回覆了」：不影響睡眠週期，hint 也不採用 */
        n->answered = 1;
        n->answer_sleep_s = 0u;
        if (have_hint) {
            note_hint(n, (uint32_t)hint);
        }
    }
    return reply_ok_flag(n, q->id, 1, NULL);
}

static int rpc_hint(node *n, const rpc_req *q)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t v = 0;
    int have = 0;
    char err[96];

    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return reply_error(n, q->id, "bad_args: args is not a map");
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ncbor_r_text(&r, &k, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(k, kl, "next_wake_seconds")) {
            if (ncbor_r_int(&r, &v) != 0) { return reply_error(n, q->id, "bad_next_wake: not an integer"); }
            have = 1;
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (!have) {
        return reply_error(n, q->id, "bad_args: next_wake_seconds is required");
    }
    if (check_next_wake(v, err, sizeof(err)) != 0) {
        return reply_ok_flag(n, q->id, 0, err);
    }
    note_hint(n, (uint32_t)v);
    n->answered = 1;
    return reply_ok_flag(n, q->id, 1, NULL);
}

/* node.sleep.settled：Hub 說這次同步沒有更多東西要送。只記旗標、回 ok；睡不睡由電源政策決定（核心自己的睡眠規則不變）。 */
static int rpc_settled(node *n, const rpc_req *q)
{
    n->hub_settled = 1;
    return reply_ok_flag(n, q->id, 1, NULL);
}

static int rpc_hold(node *n, const rpc_req *q)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t v = 0;
    char err[96];

    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return reply_error(n, q->id, "bad_args: args is not a map");
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ncbor_r_text(&r, &k, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(k, kl, "seconds")) {
            if (ncbor_r_int(&r, &v) != 0) { return reply_error(n, q->id, "bad_args: seconds"); }
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (v < 1 || v > (int64_t)n->cfg.max_hold_s) {
        snprintf(err, sizeof(err), "bad_hold: seconds must be an integer from 1 to %u (got %lld)", (unsigned)n->cfg.max_hold_s,
                 (long long)v);
        return reply_ok_flag(n, q->id, 0, err);
    }
    n->hold_until = now(n) + (uint32_t)v * 1000u;
    if (n->hold_until == 0u) {
        n->hold_until = 1u;
    }
    return reply_ok_flag(n, q->id, 1, NULL);
}

static int rpc_status(node *n, const rpc_req *q)
{
    ncbor_w w;

    if (!n->hint_set) {
        reply_head(&w, n, q->id, 0);
    } else {
        uint32_t age = since(n, n->hint_at) / 1000u;
        uint32_t remaining = n->hint_s > age ? n->hint_s - age : 0u;

        reply_head(&w, n, q->id, 3);
        ncbor_w_text(&w, "next_wake_seconds");
        ncbor_w_uint(&w, n->hint_s);
        ncbor_w_text(&w, "hint_age_seconds");
        ncbor_w_uint(&w, age);
        ncbor_w_text(&w, "remaining_seconds");
        ncbor_w_uint(&w, remaining);
    }
    return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
}

static int snapshot_reply(node *n, const rpc_req *q)
{
    const node_board *b = n->cfg.board;
    ncbor_w w;
    uint8_t digest[32];
    char hex[65];
    size_t px = (size_t)b->scene.width * (size_t)b->scene.height;
    unsigned i;

    node_sha256_oneshot(n->fb, px, digest);
    hex_of(digest, 32, hex);
    reply_head(&w, n, q->id, 8);
    ncbor_w_text(&w, "width");
    ncbor_w_uint(&w, (uint64_t)b->scene.width);
    ncbor_w_text(&w, "height");
    ncbor_w_uint(&w, (uint64_t)b->scene.height);
    ncbor_w_text(&w, "format");
    ncbor_w_text(&w, "idx8");
    ncbor_w_text(&w, "palette");
    ncbor_w_array(&w, b->scene.palette_count);
    for (i = 0; i < b->scene.palette_count; ++i) {
        ncbor_w_text(&w, b->scene.palette[i]);
    }
    ncbor_w_text(&w, "node_id");
    ncbor_w_uint(&w, n->node_id);
    ncbor_w_text(&w, "boot_id");
    ncbor_w_text(&w, n->boot_id);
    ncbor_w_text(&w, "sha256");
    ncbor_w_text(&w, hex);
    ncbor_w_text(&w, "pixels");
    ncbor_w_bytes_head(&w, px);          /* 像素直接從 framebuffer 接在後面送出 */
    if (w.overflow) {
        return reply_error(n, q->id, "internal: reply buffer");
    }
    return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, n->fb, px, NULL);
}

/* 讀回畫面。scene＝true：要的是畫出來的場景本身，平台蓋在上面的（除錯模式的標示）先拿掉、送完放回去；整段都在鎖裡，面板看不到沒有標示的樣子。 */
static int rpc_snapshot(node *n, const rpc_req *q)
{
    const int w = n->cfg.board->scene.width, h = n->cfg.board->scene.height;
    ncbor_r r;
    uint64_t pairs = 0, i;
    int scene = 0, lifted = 0, rc;

    if (q->args_len > 0u) {
        ncbor_r_init(&r, q->args, q->args_len);
        if (ncbor_r_map(&r, &pairs) != 0) { return reply_error(n, q->id, "bad_args: args is not a map"); }
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ncbor_r_text(&r, &k, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(k, kl, "scene")) {
            if (ncbor_r_bool(&r, &scene) != 0) { return reply_error(n, q->id, "bad_args: scene"); }
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (scene && n->plat.scene_lift != NULL) {
        lifted = n->plat.scene_lift(n->plat.ctx, n->fb, w, h, 1);
        if (lifted < 0) { return reply_error(n, q->id, "no_memory: the mark over the picture cannot be taken off"); }
    }
    rc = snapshot_reply(n, q);
    if (lifted > 0) { (void)n->plat.scene_lift(n->plat.ctx, n->fb, w, h, 0); }
    return rc;
}

/* ------------------------------------------------------------ sys.firmware（OTA） */

static int hexval_(char c)
{
    if (c >= '0' && c <= '9') { return c - '0'; }
    if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
    if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
    return -1;
}

static int reply_ota_defer(node *n, uint64_t id, int ok, const char *error, int have_received, const char *defer)
{
    ncbor_w w;

    /* have_received：連同「節點真正收到哪」一起回（失敗時也回，Hub 靠它從那裡接著送，不用整個重來）。defer：現在不收的原因碼（ask），沒有就 NULL */
    reply_head(&w, n, id, 1u + (ok ? 0u : 1u) + (have_received ? 1u : 0u) + (defer != NULL ? 1u : 0u));
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, ok);
    if (!ok) {
        ncbor_w_text(&w, "error");
        ncbor_w_text(&w, error != NULL ? error : "ota_error");
    }
    if (defer != NULL) {
        ncbor_w_text(&w, "defer");
        ncbor_w_text(&w, defer);
    }
    if (have_received) {
        ncbor_w_text(&w, "received");
        ncbor_w_uint(&w, n->ota_received);
    }
    return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
}

static int reply_ota(node *n, uint64_t id, int ok, const char *error, int have_received)
{
    return reply_ota_defer(n, id, ok, error, have_received, NULL);
}

/* 放掉進行中的推送。failed＝這是一次失敗（斷線、逾時、寫入或驗證不過）：記下來，更新畫面才說得出「沒更新成功」；使用者取消（abort 的 reason＝cancelled）與救援不是失敗。 */
static void ota_drop(node *n, int failed)
{
    if (n->ota_active && n->plat.ota_abort != NULL) {
        n->plat.ota_abort(n->plat.ctx);
    }
    if (n->ota_active && failed) {
        n->ota_failed = 1;
    }
    n->ota_active = 0;
}

void node_ota_view_get(node *n, node_ota_view *out)
{
    lock_(n);
    memset(out, 0, sizeof(*out));
    out->pending_verify = n->fw_pending;
    out->received = n->ota_received;
    out->size = n->ota_size;
    snprintf(out->to, sizeof(out->to), "%s", n->ota_to);
    if (n->ota_finished && n->ota_restart) {
        out->state = NODE_OTA_REBOOTING;
    } else if (n->ota_active) {
        out->state = n->ota_received >= n->ota_size ? NODE_OTA_CHECKING : NODE_OTA_DOWNLOADING;
        out->elapsed_ms = now(n) - n->ota_t0;
    } else if (n->ota_failed) {
        out->state = NODE_OTA_FAILED;
    } else {
        out->to[0] = '\0';
        out->received = out->size = 0u;
    }
    unlock_(n);
}

int node_ota_cancel(node *n)
{
    int rc;

    lock_(n);
    if (!n->ota_active) {
        rc = -2;
    } else if (n->ota_received >= n->ota_size) {
        rc = -1;
    } else {
        ota_drop(n, 0);
        n->ota_cancelled = 1;
        n->ota_failed = 0;
        logf_(n, "ota: cancelled on the device, keeping current firmware");
        rc = 0;
    }
    unlock_(n);
    return rc;
}

void node_ota_ack(node *n)
{
    lock_(n);
    n->ota_failed = 0;
    unlock_(n);
}

/* 目前韌體的身分（status 與開機 log 共用）：fw_version 是 cfg.fw_version（發行版號，OTA 比的就是它），
 * slot 是正在執行的分區，image 是映像自己蓋的版本字串（通常是 git hash，和 fw_version 不同源），
 * pending 是還沒被確認的新版（下次重開機前沒確認就回滾），rejected 是有槽被 bootloader 判定過壞（回滾過的痕跡）。 */
static void fw_identity(const node *n, char *slot, size_t slot_cap, int *pending, char *image, size_t image_cap, int *rejected)
{
    snprintf(slot, slot_cap, "unknown");
    snprintf(image, image_cap, "unknown");
    *pending = 0;
    *rejected = 0;
    if (n->plat.ota_info != NULL) {
        n->plat.ota_info(n->plat.ctx, slot, slot_cap, pending, image, image_cap, rejected);
    }
}

static int rpc_fw_status(node *n, const rpc_req *q)
{
    ncbor_w w;
    char slot[24], image[40];
    int pending, rejected;

    fw_identity(n, slot, sizeof(slot), &pending, image, sizeof(image), &rejected);
    reply_head(&w, n, q->id, 5);
    ncbor_w_text(&w, "version");
    ncbor_w_text(&w, n->cfg.fw_version != NULL ? n->cfg.fw_version : "unknown");
    ncbor_w_text(&w, "slot");
    ncbor_w_text(&w, slot);
    ncbor_w_text(&w, "pending");
    ncbor_w_bool(&w, pending);
    ncbor_w_text(&w, "image");
    ncbor_w_text(&w, image);
    ncbor_w_text(&w, "rejected");
    ncbor_w_bool(&w, rejected);
    return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
}

static int rpc_fw_begin(node *n, const rpc_req *q)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t size = 0;
    const char *sha = NULL, *ver = NULL;
    size_t sha_len = 0, ver_len = 0;
    int k, confirmed = 0;

    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) { return reply_error(n, q->id, "bad_args: args is not a map"); }
    for (i = 0; i < pairs; ++i) {
        const char *key;
        size_t kl;
        if (ncbor_r_text(&r, &key, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(key, kl, "size")) {
            if (ncbor_r_int(&r, &size) != 0) { return reply_error(n, q->id, "bad_args: size"); }
        } else if (ncbor_text_is(key, kl, "version")) {
            if (ncbor_r_text(&r, &ver, &ver_len) != 0) { return reply_error(n, q->id, "bad_args: version"); }
        } else if (ncbor_text_is(key, kl, "confirmed")) {
            if (ncbor_r_bool(&r, &confirmed) != 0) { return reply_error(n, q->id, "bad_args: confirmed"); }
        } else if (ncbor_text_is(key, kl, "sha256")) {
            if (ncbor_r_text(&r, &sha, &sha_len) != 0) { return reply_error(n, q->id, "bad_args: sha256"); }
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (!ota_writer(n)) {
        return reply_ota(n, q->id, 0, "ota_unsupported: this node has no OTA writer", 0);
    }
    if (size < 1 || size > 0x7fffffffLL || sha == NULL || sha_len != 64u) {
        return reply_ota(n, q->id, 0, "bad_ota: size or sha256 is invalid", 0);
    }
    for (k = 0; k < 32; ++k) {
        int hi = hexval_(sha[2 * k]), lo = hexval_(sha[2 * k + 1]);
        if (hi < 0 || lo < 0) { return reply_ota(n, q->id, 0, "bad_ota: sha256 is not hex", 0); }
        n->ota_expect[k] = (uint8_t)(hi * 16 + lo);
    }
    if (n->plat.ota_ask != NULL) {
        char to[sizeof(n->ota_to)];
        snprintf(to, sizeof(to), "%.*s", (int)(ver_len < sizeof(to) - 1u ? ver_len : sizeof(to) - 1u), ver != NULL ? ver : "");
        if (n->plat.ota_ask(n->plat.ctx, to, (uint32_t)size, confirmed) != 0) {
            logf_(n, "ota: waiting for the owner (%s)", to);
            return reply_ota_defer(n, q->id, 0, "ota_deferred: waiting for the owner", 0, "ask");   /* nothing was started: the owner says yes on the device, then the Hub pushes again with confirmed */
        }
    }
    if (n->plat.ota_gate != NULL) {
        char why[96], msg[128];
        why[0] = '\0';
        if (n->plat.ota_gate(n->plat.ctx, why, sizeof(why)) != 0) {
            snprintf(msg, sizeof(msg), "ota_deferred: %s", why[0] != '\0' ? why : "not now");
            logf_(n, "ota: refused for now (%s)", why);
            return reply_ota(n, q->id, 0, msg, 0);   /* nothing was started: the Hub asks again later */
        }
    }
    ota_drop(n, 0);
    if (n->plat.ota_begin(n->plat.ctx, (uint32_t)size) != 0) {
        return reply_ota(n, q->id, 0, "ota_begin_failed: image does not fit the inactive slot", 0);
    }
    n->ota_size = (uint32_t)size;
    n->ota_received = 0;
    n->ota_progress = 0;
    n->ota_last = now(n);
    n->ota_t0 = n->ota_last;
    n->ota_finished = 0;
    n->ota_failed = 0;
    n->ota_cancelled = 0;
    snprintf(n->ota_to, sizeof(n->ota_to), "%.*s", (int)(ver_len < sizeof(n->ota_to) - 1u ? ver_len : sizeof(n->ota_to) - 1u), ver != NULL ? ver : "");
    node_sha256_init(&n->ota_sha);
    n->ota_active = 1;
    logf_(n, "ota: begin %u bytes", (unsigned)n->ota_size);
    return reply_ota(n, q->id, 1, NULL, 1);
}

static int rpc_fw_chunk(node *n, const rpc_req *q)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t offset = -1;
    const uint8_t *data = NULL;
    size_t dlen = 0;

    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) { return reply_error(n, q->id, "bad_args: args is not a map"); }
    for (i = 0; i < pairs; ++i) {
        const char *key;
        size_t kl;
        if (ncbor_r_text(&r, &key, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(key, kl, "offset")) {
            if (ncbor_r_int(&r, &offset) != 0) { return reply_error(n, q->id, "bad_args: offset"); }
        } else if (ncbor_text_is(key, kl, "data")) {
            if (ncbor_r_bytes(&r, &data, &dlen) != 0) { return reply_error(n, q->id, "bad_args: data"); }
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (!n->ota_active) {
        return reply_ota(n, q->id, 0, n->ota_cancelled ? "ota_cancelled: the owner cancelled the update on the device" : "ota_not_started", 0);
    }
    if (data == NULL || offset != (int64_t)n->ota_received || n->ota_received + dlen > n->ota_size) {
        return reply_ota(n, q->id, 0, "bad_ota: chunk offset or length does not match progress", 1);
    }
    if (n->plat.ota_write(n->plat.ctx, n->ota_received, data, dlen) != 0) {
        ota_drop(n, 1);
        return reply_ota(n, q->id, 0, "ota_write_failed", 0);
    }
    node_sha256_update(&n->ota_sha, data, dlen);
    n->ota_received += (uint32_t)dlen;
    n->ota_last = now(n);
    {
        uint32_t pct = n->ota_size != 0u ? (uint32_t)((uint64_t)n->ota_received * 100u / n->ota_size) : 100u;
        if (pct >= n->ota_progress + 10u || pct == 100u) {
            ncbor_w w;
            n->ota_progress = pct;
            ncbor_w_init(&w, n->out, sizeof(n->out));
            ncbor_w_uint(&w, pct);
            (void)publish_data(n, "sys.firmware", "progress", n->out, w.len);
        }
    }
    return reply_ota(n, q->id, 1, NULL, 1);
}

static int rpc_fw_finish(node *n, const rpc_req *q)
{
    uint8_t digest[32];

    if (!n->ota_active) { return reply_ota(n, q->id, 0, "ota_not_started", 0); }
    if (n->ota_received != n->ota_size) {
        ota_drop(n, 1);
        return reply_ota(n, q->id, 0, "bad_ota: received length does not match size", 0);
    }
    node_sha256_final(&n->ota_sha, digest);
    if (!node_ct_equal(digest, n->ota_expect, 32u)) {
        logf_(n, "ota: sha256 mismatch, keeping current firmware");
        ota_drop(n, 1);
        return reply_ota(n, q->id, 0, "sha256_mismatch: image discarded, current firmware kept", 0);
    }
    if (n->plat.ota_finish(n->plat.ctx) != 0) {
        ota_drop(n, 1);
        return reply_ota(n, q->id, 0, "ota_finish_failed: boot partition not switched", 0);
    }
    n->ota_active = 0;
    n->ota_finished = 1;
    n->ota_restart = 1;
    logf_(n, "ota: verified, rebooting into new firmware");
    return reply_ota(n, q->id, 1, NULL, 0);
}

static int rpc_fw_abort(node *n, const rpc_req *q)
{
    ota_drop(n, 1);                       /* the Hub aborts a push that failed on its side: that is a failure (the owner's cancel is node_ota_cancel, on the device) */
    return reply_ota(n, q->id, 1, NULL, 0);
}

static int rpc_fw_restart(node *n, const rpc_req *q)
{
    /* 遠端重開機（燒完韌體不用再按鍵）：跟 OTA finish 同一條路——先回覆，
     * 主迴圈看到旗子就存檔、關連線、restart（裝置上不返回）。 */
    n->ota_restart = 1;
    return reply_ota(n, q->id, 1, NULL, 0);
}

static int rpc_fw_rescue(node *n, const rpc_req *q)
{
    /* 從 factory 救回：先回覆，主迴圈看到旗子才把開機分區指到 factory 再重開機（順序：回覆送出 → ota_boot_factory → restart）。
     * 進行中的 OTA 先丟掉：救援就是要離開這個映像，半份寫入沒有意義。 */
    if (n->plat.ota_boot_factory == NULL) {
        return reply_ota(n, q->id, 0, "not_supported: this node has no factory image to rescue into", 0);
    }
    ota_drop(n, 0);
    n->ota_rescue = 1;
    n->ota_restart = 1;
    logf_(n, "rescue: rebooting into the factory image");
    return reply_ota(n, q->id, 1, NULL, 0);
}

/* ------------------------------------------------------------ sys.firmware 的當機證據（last_crash／ack_crash） */

static int rpc_fw_last_crash(node *n, const rpc_req *q)
{
    ncbor_w w;
    uint32_t k;
    int rc;

    if (n->plat.crash_last == NULL) {
        return reply_error(n, q->id, "not_supported: this node keeps no crash record");
    }
    memset(&n->crash, 0, sizeof(n->crash));
    rc = n->plat.crash_last(n->plat.ctx, &n->crash);
    if (rc < 0) {
        return reply_error(n, q->id, "crash_record_unreadable: the crash record could not be read");
    }
    if (rc == 0 || n->crash.id == 0u) {
        reply_head(&w, n, q->id, 1);
        ncbor_w_text(&w, "present");
        ncbor_w_bool(&w, 0);
        return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
    }
    if (n->crash.count > NODE_CRASH_LINES) { n->crash.count = NODE_CRASH_LINES; }
    reply_head(&w, n, q->id, n->crash.same_image >= 0 ? 4u : 3u);
    ncbor_w_text(&w, "present");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "id");
    ncbor_w_uint(&w, n->crash.id);
    if (n->crash.same_image >= 0) {
        ncbor_w_text(&w, "same_image");
        ncbor_w_bool(&w, n->crash.same_image != 0);
    }
    ncbor_w_text(&w, "lines");
    ncbor_w_array(&w, n->crash.count);
    for (k = 0; k < n->crash.count; ++k) {
        n->crash.lines[k][NODE_CRASH_LINE - 1u] = '\0';
        ncbor_w_text_lossy(&w, n->crash.lines[k], strlen(n->crash.lines[k]));      /* what a crash left in memory that survives a reset */
    }
    if (w.overflow) {
        return reply_error(n, q->id, "internal: reply buffer");
    }
    return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
}

static int rpc_fw_ack_crash(node *n, const rpc_req *q)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t id = 0;
    int have_id = 0, rc;
    ncbor_w w;

    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) { return reply_error(n, q->id, "bad_args: args is not a map"); }
    for (i = 0; i < pairs; ++i) {
        const char *key;
        size_t kl;
        if (ncbor_r_text(&r, &key, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(key, kl, "id")) {
            if (ncbor_r_int(&r, &id) != 0) { return reply_error(n, q->id, "bad_args: id"); }
            have_id = 1;
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (!have_id || id <= 0 || id > 0xffffffffLL) { return reply_error(n, q->id, "bad_args: id"); }
    if (n->plat.crash_ack == NULL) {
        return reply_error(n, q->id, "not_supported: this node keeps no crash record");
    }
    rc = n->plat.crash_ack(n->plat.ctx, (uint32_t)id);
    if (rc < 0) {
        return reply_error(n, q->id, "crash_record_unclearable: the crash record could not be cleared");
    }
    reply_head(&w, n, q->id, 2);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "cleared");
    ncbor_w_bool(&w, rc == 1);
    return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
}

/* ------------------------------------------------------------ sys.firmware 的試開機 log（trial_log／ack_trial_log） */

static int rpc_fw_trial_log(node *n, const rpc_req *q)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t offset = 0;
    ncbor_w w;
    uint32_t k, start, lines = 0u;
    int rc;

    if (n->plat.trial_read == NULL) {
        return reply_error(n, q->id, "not_supported: this node keeps no trial boot log");
    }
    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) { return reply_error(n, q->id, "bad_args: args is not a map"); }
    for (i = 0; i < pairs; ++i) {
        const char *key;
        size_t kl;
        if (ncbor_r_text(&r, &key, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(key, kl, "offset")) {
            if (ncbor_r_int(&r, &offset) != 0) { return reply_error(n, q->id, "bad_args: offset"); }
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (offset < 0 || offset > 0xffffffffLL) { return reply_error(n, q->id, "bad_args: offset"); }
    memset(&n->trial, 0, sizeof(n->trial));
    rc = n->plat.trial_read(n->plat.ctx, (uint32_t)offset, n->log_text, sizeof(n->log_text), &n->trial);
    if (rc < 0) {
        return reply_error(n, q->id, "trial_log_unreadable: the trial boot log could not be read");
    }
    if (rc == 0 || n->trial.id == 0u) {
        reply_head(&w, n, q->id, 1);
        ncbor_w_text(&w, "present");
        ncbor_w_bool(&w, 0);
        return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
    }
    if (n->trial.len > sizeof(n->log_text)) { n->trial.len = (uint32_t)sizeof(n->log_text); }
    for (k = 0; k < n->trial.len; ++k) {
        if (n->log_text[k] == '\n') { ++lines; }
    }
    if (n->trial.len > 0u && n->log_text[n->trial.len - 1u] != '\n') { ++lines; }
    n->trial.version[NODE_TRIAL_VERSION - 1u] = '\0';
    n->trial.app[NODE_TRIAL_APP - 1u] = '\0';
    n->trial.reset[NODE_TRIAL_RESET - 1u] = '\0';
    reply_head(&w, n, q->id, 10);
    ncbor_w_text(&w, "present");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "id");
    ncbor_w_uint(&w, n->trial.id);
    ncbor_w_text(&w, "version");
    ncbor_w_text(&w, n->trial.version);
    ncbor_w_text(&w, "app");
    ncbor_w_text(&w, n->trial.app);
    ncbor_w_text(&w, "reset");
    ncbor_w_text(&w, n->trial.reset);
    ncbor_w_text(&w, "size");
    ncbor_w_uint(&w, n->trial.size);
    ncbor_w_text(&w, "omitted");
    ncbor_w_uint(&w, n->trial.omitted);
    ncbor_w_text(&w, "next");
    ncbor_w_uint(&w, n->trial.next);
    ncbor_w_text(&w, "more");
    ncbor_w_bool(&w, n->trial.more != 0);
    ncbor_w_text(&w, "lines");
    ncbor_w_array(&w, lines);
    for (start = 0u, k = 0u; k < n->trial.len; ++k) {
        if (n->log_text[k] == '\n' || k + 1u == n->trial.len) {
            const uint32_t end = n->log_text[k] == '\n' ? k : k + 1u;
            ncbor_w_text_lossy(&w, n->log_text + start, end - start);     /* out of flash: a page the power went out on holds what nobody wrote */
            start = k + 1u;
        }
    }
    if (w.overflow) {
        return reply_error(n, q->id, "internal: reply buffer");
    }
    return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
}

static int rpc_fw_ack_trial_log(node *n, const rpc_req *q)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t id = 0;
    int have_id = 0, rc;
    ncbor_w w;

    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) { return reply_error(n, q->id, "bad_args: args is not a map"); }
    for (i = 0; i < pairs; ++i) {
        const char *key;
        size_t kl;
        if (ncbor_r_text(&r, &key, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(key, kl, "id")) {
            if (ncbor_r_int(&r, &id) != 0) { return reply_error(n, q->id, "bad_args: id"); }
            have_id = 1;
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (!have_id || id <= 0 || id > 0xffffffffLL) { return reply_error(n, q->id, "bad_args: id"); }
    if (n->plat.trial_ack == NULL) {
        return reply_error(n, q->id, "not_supported: this node keeps no trial boot log");
    }
    rc = n->plat.trial_ack(n->plat.ctx, (uint32_t)id);
    if (rc < 0) {
        return reply_error(n, q->id, "trial_log_unclearable: the trial boot log could not be cleared");
    }
    reply_head(&w, n, q->id, 2);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "cleared");
    ncbor_w_bool(&w, rc == 1);
    return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
}

/* ------------------------------------------------------------ sys.debug（除錯模式） */

static int rpc_debug_status(node *n, const rpc_req *q)
{
    ncbor_w w;
    unsigned pairs = 3u;
    node_debug_status *s;

    if (n->plat.debug_status == NULL) {
        return reply_error(n, q->id, "not_supported: this node has no debug mode");
    }
    s = &n->dbgstat;
    memset(s, 0, sizeof(*s));
    if (n->plat.debug_status(n->plat.ctx, s) != 0) {
        return reply_error(n, q->id, "debug_unreadable: the debug mode status could not be read");
    }
    s->by[NODE_DEBUG_BY - 1u] = '\0';
    s->from[NODE_DEBUG_FROM - 1u] = '\0';
    if (s->have_opener) {
        pairs += 3u;
    }
    if (s->have_flash) {
        pairs += 2u;
    }
    if (n->call_origin == NODE_ORIGIN_LOCAL) {
        pairs += 1u;
    }
    reply_head(&w, n, q->id, pairs);
    ncbor_w_text(&w, "enabled");
    ncbor_w_bool(&w, s->enabled != 0);
    ncbor_w_text(&w, "on_power");
    ncbor_w_bool(&w, s->on_power != 0);
    ncbor_w_text(&w, "budget_left_min");
    ncbor_w_uint(&w, s->budget_left_min);
    if (s->have_opener) {
        ncbor_w_text(&w, "by");
        ncbor_w_text_lossy(&w, s->by, strlen(s->by));      /* kept over a restart: a version before cut it inside a character */
        ncbor_w_text(&w, "from");
        ncbor_w_text(&w, s->from);
        ncbor_w_text(&w, "at");
        ncbor_w_uint(&w, s->at);
    }
    if (s->have_flash) {
        ncbor_w_text(&w, "flash_used");
        ncbor_w_uint(&w, s->flash_used);
        ncbor_w_text(&w, "flash_size");
        ncbor_w_uint(&w, s->flash_size);
    }
    if (n->call_origin == NODE_ORIGIN_LOCAL) {      /* only on the device: a Hub of the version before refuses a reply with a field it does not know */
        ncbor_w_text(&w, "usb");
        ncbor_w_bool(&w, s->enabled && s->usb);
    }
    if (w.overflow) {
        return reply_error(n, q->id, "internal: reply buffer");
    }
    return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
}

/* enable／disable 共用的 args 解析：minutes（可少）、by、from（必填）。回 0＝成功。 */
static int dbg_parse_onoff(const rpc_req *q, int64_t *minutes, char *by, size_t by_cap, char *from, size_t from_cap, const char **err)
{
    ncbor_r r;
    uint64_t pairs, i;
    int have_by = 0, have_from = 0;

    *minutes = 0;
    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) { *err = "bad_args: args is not a map"; return -1; }
    for (i = 0; i < pairs; ++i) {
        const char *key;
        size_t kl;
        if (ncbor_r_text(&r, &key, &kl) != 0) { *err = "bad_args"; return -1; }
        if (ncbor_text_is(key, kl, "minutes")) {
            if (ncbor_r_int(&r, minutes) != 0) { *err = "bad_args: minutes"; return -1; }
        } else if (ncbor_text_is(key, kl, "by")) {
            const char *v; size_t vl;
            if (ncbor_r_text(&r, &v, &vl) != 0) { *err = "bad_args: by"; return -1; }
            copy_trunc(by, by_cap, v, vl);
            have_by = 1;
        } else if (ncbor_text_is(key, kl, "from")) {
            const char *v; size_t vl;
            if (ncbor_r_text(&r, &v, &vl) != 0) { *err = "bad_args: from"; return -1; }
            copy_trunc(from, from_cap, v, vl);
            have_from = 1;
        } else if (ncbor_r_skip(&r) != 0) {
            *err = "bad_args"; return -1;
        }
    }
    if (!have_by || !have_from) { *err = "bad_args: by and from are required"; return -1; }
    return 0;
}

static int rpc_debug_enable(node *n, const rpc_req *q)
{
    int64_t minutes = 0;
    char by[NODE_DEBUG_BY], from[NODE_DEBUG_FROM];
    const char *err = NULL;
    uint32_t left_min = 0u;
    ncbor_w w;

    if (n->plat.debug_enable == NULL) {
        return reply_error(n, q->id, "not_supported: this node has no debug mode");
    }
    if (dbg_parse_onoff(q, &minutes, by, sizeof(by), from, sizeof(from), &err) != 0) {
        return reply_error(n, q->id, err);
    }
    if (n->call_origin != NODE_ORIGIN_LOCAL && strcmp(from, "device") == 0) {
        /* "device" is what opens USB control (ew_debugmode.h, EW_DB_FROM_DEVICE): it means that a person did it on the device, and nobody can say that from somewhere else */
        return reply_error(n, q->id, "denied: from=device is only for the device itself");
    }
    if (minutes > 0x7fffffffLL) { minutes = 0x7fffffffLL; }
    if (minutes < -0x7fffffffLL) { minutes = -0x7fffffffLL; }
    if (n->plat.debug_enable(n->plat.ctx, (int32_t)minutes, by, from, &left_min) != 0) {
        return reply_error(n, q->id, "debug_enable_failed: the debug mode could not be enabled");
    }
    reply_head(&w, n, q->id, 2);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "budget_left_min");
    ncbor_w_uint(&w, left_min);
    return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
}

static int rpc_debug_disable(node *n, const rpc_req *q)
{
    int64_t minutes = 0;
    char by[NODE_DEBUG_BY], from[NODE_DEBUG_FROM];
    const char *err = NULL;
    ncbor_w w;

    if (n->plat.debug_disable == NULL) {
        return reply_error(n, q->id, "not_supported: this node has no debug mode");
    }
    if (dbg_parse_onoff(q, &minutes, by, sizeof(by), from, sizeof(from), &err) != 0) {
        return reply_error(n, q->id, err);
    }
    if (n->plat.debug_disable(n->plat.ctx, by, from) != 0) {
        return reply_error(n, q->id, "debug_disable_failed: the debug mode could not be disabled");
    }
    reply_head(&w, n, q->id, 1);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
}

static int rpc_debug_log(node *n, const rpc_req *q)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t offset = 0;
    ncbor_w w;
    uint32_t k, start, lines = 0u;
    int rc;

    if (n->plat.debug_read == NULL) {
        return reply_error(n, q->id, "not_supported: this node keeps no debug log");
    }
    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) { return reply_error(n, q->id, "bad_args: args is not a map"); }
    for (i = 0; i < pairs; ++i) {
        const char *key;
        size_t kl;
        if (ncbor_r_text(&r, &key, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(key, kl, "offset")) {
            if (ncbor_r_int(&r, &offset) != 0) { return reply_error(n, q->id, "bad_args: offset"); }
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (offset < 0 || offset > 0xffffffffLL) { return reply_error(n, q->id, "bad_args: offset"); }
    memset(&n->dbglog, 0, sizeof(n->dbglog));
    rc = n->plat.debug_read(n->plat.ctx, (uint32_t)offset, n->log_text, sizeof(n->log_text), &n->dbglog);
    if (rc < 0) {
        return reply_error(n, q->id, "debug_log_unreadable: the debug log could not be read");
    }
    if (rc == 0 || n->dbglog.id == 0u) {
        reply_head(&w, n, q->id, 1);
        ncbor_w_text(&w, "present");
        ncbor_w_bool(&w, 0);
        return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
    }
    if (n->dbglog.len > sizeof(n->log_text)) { n->dbglog.len = (uint32_t)sizeof(n->log_text); }
    for (k = 0; k < n->dbglog.len; ++k) {
        if (n->log_text[k] == '\n') { ++lines; }
    }
    if (n->dbglog.len > 0u && n->log_text[n->dbglog.len - 1u] != '\n') { ++lines; }
    reply_head(&w, n, q->id, 8);
    ncbor_w_text(&w, "present");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "id");
    ncbor_w_uint(&w, n->dbglog.id);
    ncbor_w_text(&w, "boot");
    ncbor_w_uint(&w, n->dbglog.boot);
    ncbor_w_text(&w, "size");
    ncbor_w_uint(&w, n->dbglog.size);
    ncbor_w_text(&w, "omitted");
    ncbor_w_uint(&w, n->dbglog.omitted);
    ncbor_w_text(&w, "next");
    ncbor_w_uint(&w, n->dbglog.next);
    ncbor_w_text(&w, "more");
    ncbor_w_bool(&w, n->dbglog.more != 0);
    ncbor_w_text(&w, "lines");
    ncbor_w_array(&w, lines);
    for (start = 0u, k = 0u; k < n->dbglog.len; ++k) {
        if (n->log_text[k] == '\n' || k + 1u == n->dbglog.len) {
            const uint32_t end = n->log_text[k] == '\n' ? k : k + 1u;
            ncbor_w_text_lossy(&w, n->log_text + start, end - start);     /* out of flash: a page the power went out on holds what nobody wrote */
            start = k + 1u;
        }
    }
    if (w.overflow) {
        return reply_error(n, q->id, "internal: reply buffer");
    }
    return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
}

static int rpc_debug_ack_log(node *n, const rpc_req *q)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t id = 0;
    int have_id = 0, rc;
    ncbor_w w;

    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) { return reply_error(n, q->id, "bad_args: args is not a map"); }
    for (i = 0; i < pairs; ++i) {
        const char *key;
        size_t kl;
        if (ncbor_r_text(&r, &key, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(key, kl, "id")) {
            if (ncbor_r_int(&r, &id) != 0) { return reply_error(n, q->id, "bad_args: id"); }
            have_id = 1;
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (!have_id || id <= 0 || id > 0xffffffffLL) { return reply_error(n, q->id, "bad_args: id"); }
    if (n->plat.debug_ack == NULL) {
        return reply_error(n, q->id, "not_supported: this node keeps no debug log");
    }
    rc = n->plat.debug_ack(n->plat.ctx, (uint32_t)id);
    if (rc < 0) {
        return reply_error(n, q->id, "debug_log_unclearable: the debug log could not be cleared");
    }
    reply_head(&w, n, q->id, 2);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "cleared");
    ncbor_w_bool(&w, rc == 1);
    return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
}

/* ------------------------------------------------------------ sys.log（遠端 log） */

static int rpc_log_tail(node *n, const rpc_req *q)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t after = -1, epoch = 0, lines = (int64_t)NODE_LOG_TAIL_MAX;
    node_logread res;
    ncbor_w w;
    uint32_t k;

    if (n->plat.log_tail == NULL) {
        return reply_error(n, q->id, "no_log_buffer: this node has no log ring buffer");
    }
    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) { return reply_error(n, q->id, "bad_args: args is not a map"); }
    for (i = 0; i < pairs; ++i) {
        const char *key;
        size_t kl;
        if (ncbor_r_text(&r, &key, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(key, kl, "after")) {
            if (ncbor_r_int(&r, &after) != 0) { return reply_error(n, q->id, "bad_args: after"); }
        } else if (ncbor_text_is(key, kl, "epoch")) {
            if (ncbor_r_int(&r, &epoch) != 0) { return reply_error(n, q->id, "bad_args: epoch"); }
        } else if (ncbor_text_is(key, kl, "lines")) {
            if (ncbor_r_int(&r, &lines) != 0) { return reply_error(n, q->id, "bad_args: lines"); }
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (lines < 1) { lines = 1; }
    if (lines > (int64_t)NODE_LOG_TAIL_MAX) { lines = (int64_t)NODE_LOG_TAIL_MAX; }
    if (after > 0xfffffffeLL) { after = 0xfffffffeLL; }
    if (epoch < 0 || epoch > 0xffffffffLL) { epoch = 0; }
    memset(&res, 0, sizeof(res));
    if (n->plat.log_tail(n->plat.ctx, after >= 0, after >= 0 ? (uint32_t)after : 0u, (uint32_t)epoch, (uint32_t)lines,
                         n->log_text, sizeof(n->log_text), n->log_lines, NODE_LOG_TAIL_MAX, &res) != 0) {
        return reply_error(n, q->id, "no_log_buffer: the log buffer is not running");
    }
    reply_head(&w, n, q->id, 6);
    ncbor_w_text(&w, "lines");
    ncbor_w_array(&w, res.count);
    for (k = 0; k < res.count; ++k) {
        ncbor_w_map(&w, 2);
        ncbor_w_text(&w, "seq");
        ncbor_w_uint(&w, n->log_lines[k].seq);
        ncbor_w_text(&w, "text");
        ncbor_w_text_lossy(&w, n->log_text + n->log_lines[k].off, n->log_lines[k].len);     /* out of a ring of bytes: a line may begin or end inside a character */
    }
    ncbor_w_text(&w, "epoch");
    ncbor_w_uint(&w, res.epoch);
    ncbor_w_text(&w, "next");
    ncbor_w_uint(&w, res.next);
    ncbor_w_text(&w, "dropped");
    ncbor_w_uint(&w, res.dropped);
    ncbor_w_text(&w, "more");
    ncbor_w_bool(&w, res.more);
    ncbor_w_text(&w, "reset");
    ncbor_w_bool(&w, res.reset);
    if (w.overflow) {
        return reply_error(n, q->id, "internal: reply buffer");
    }
    return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
}

/* ------------------------------------------------------------ sys.clock（時鐘） */

static int rpc_clock_now(node *n, const rpc_req *q)
{
    node_clock c;
    ncbor_w w;

    if (n->plat.clock_now == NULL) {
        return reply_error(n, q->id, "no_clock: this node has no clock");
    }
    memset(&c, 0, sizeof(c));
    if (n->plat.clock_now(n->plat.ctx, &c) != 0) {
        return reply_error(n, q->id, "clock_failed: the board could not read its clock");
    }
    reply_head(&w, n, q->id, 10);
    ncbor_w_text(&w, "epoch");
    ncbor_w_int(&w, c.epoch);
    ncbor_w_text(&w, "tz_offset_min");
    ncbor_w_int(&w, c.tz_offset_min);
    ncbor_w_text(&w, "y");
    ncbor_w_int(&w, c.y);
    ncbor_w_text(&w, "mo");
    ncbor_w_int(&w, c.mo);
    ncbor_w_text(&w, "d");
    ncbor_w_int(&w, c.d);
    ncbor_w_text(&w, "h");
    ncbor_w_int(&w, c.h);
    ncbor_w_text(&w, "mi");
    ncbor_w_int(&w, c.mi);
    ncbor_w_text(&w, "s");
    ncbor_w_int(&w, c.s);
    ncbor_w_text(&w, "wday");
    ncbor_w_int(&w, c.wday);
    ncbor_w_text(&w, "source");
    ncbor_w_text(&w, c.source != NULL ? c.source : "none");
    if (w.overflow) {
        return reply_error(n, q->id, "internal: reply buffer");
    }
    return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
}

/* ------------------------------------------------------------ 平台代辦的能力（ext_call：ui.widget、sys.install） */

#define NODE_EXT_RES_MAX 1536u            /* 平台回覆的 result map 最大位元組數（sys.install.list 一頁 5 個 app 約 600） */

static int rpc_ext(node *n, const rpc_req *q, const char *kind)
{
    uint8_t res[NODE_EXT_RES_MAX];
    size_t rlen = 0;
    ncbor_w w;

    if (n->plat.ext_call == NULL ||
        n->plat.ext_call(n->plat.ctx, kind, q->method, q->args, q->args_len, res, sizeof(res), &rlen) != 0 || rlen == 0u) {
        return 1;                             /* 平台不支援：呼叫端接著回 no_such_method／not_supported */
    }
    ncbor_w_init(&w, n->out, sizeof(n->out));
    ncbor_w_map(&w, 3);
    ncbor_w_text(&w, "id");
    ncbor_w_uint(&w, q->id);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "result");
    ncbor_w_raw(&w, res, rlen);
    if (w.overflow) {
        return reply_error(n, q->id, "internal: reply buffer");
    }
    return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
}

/* ------------------------------------------------------------ display.backlight（調光） */

/* 能力 spec（CBOR map）裡的 min_level；讀不到或不合理回 -1 */
static int backlight_min_level(const node_cap_desc *cap)
{
    const int64_t v = spec_int(cap, "min_level", -1);

    return v >= 1 && v <= MAX_BACKLIGHT_LEVEL ? (int)v : -1;
}

static int rpc_backlight_set(node *n, const rpc_req *q, const node_cap_desc *cap)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t v = 0;
    int lo = backlight_min_level(cap);
    char err[96];

    if (n->plat.backlight_set == NULL || lo < 0) {
        return reply_error(n, q->id, "no_backlight: this node cannot dim the backlight");
    }
    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) { return reply_error(n, q->id, "bad_args: args is not a map"); }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ncbor_r_text(&r, &k, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(k, kl, "level")) {
            if (ncbor_r_int(&r, &v) != 0) { return reply_error(n, q->id, "bad_args: level"); }
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (v < lo || v > MAX_BACKLIGHT_LEVEL) {
        snprintf(err, sizeof(err), "bad_level: level must be an integer from %d to %d (got %lld)", lo, MAX_BACKLIGHT_LEVEL, (long long)v);
        return reply_ok_flag(n, q->id, 0, err);
    }
    if (n->plat.backlight_set(n->plat.ctx, (int)v) != 0) {
        return reply_ok_flag(n, q->id, 0, "backlight_failed: the board could not change the backlight");
    }
    return reply_ok_flag(n, q->id, 1, NULL);
}

static int rpc_backlight_off(node *n, const rpc_req *q)
{
    if (n->plat.screen_off == NULL) {
        return reply_error(n, q->id, "no_backlight: this node cannot switch the screen off");
    }
    if (n->plat.screen_off(n->plat.ctx) != 0) {
        return reply_ok_flag(n, q->id, 0, "screen_failed: the board could not switch the screen off");
    }
    return reply_ok_flag(n, q->id, 1, NULL);
}

static int rpc_backlight_wake(node *n, const rpc_req *q)
{
    if (n->plat.screen_wake == NULL) {
        return reply_error(n, q->id, "no_backlight: this node cannot switch the screen on");
    }
    if (n->plat.screen_wake(n->plat.ctx) != 0) {
        return reply_ok_flag(n, q->id, 0, "screen_failed: the board could not switch the screen on");
    }
    return reply_ok_flag(n, q->id, 1, NULL);
}

static int rpc_backlight_idle(node *n, const rpc_req *q)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t v = -1;
    char err[96];

    if (n->plat.screen_idle == NULL) {
        return reply_error(n, q->id, "no_backlight: this node has no idle screen-off timer");
    }
    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) { return reply_error(n, q->id, "bad_args: args is not a map"); }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ncbor_r_text(&r, &k, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(k, kl, "seconds")) {
            if (ncbor_r_int(&r, &v) != 0) { return reply_error(n, q->id, "bad_args: seconds"); }
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (v < 0 || v > MAX_SCREEN_IDLE_S) {
        snprintf(err, sizeof(err), "bad_seconds: seconds must be an integer from 0 to %d (got %lld)", MAX_SCREEN_IDLE_S, (long long)v);
        return reply_ok_flag(n, q->id, 0, err);
    }
    if (n->plat.screen_idle(n->plat.ctx, (int)v) != 0) {
        return reply_ok_flag(n, q->id, 0, "screen_failed: the board could not set the idle timer");
    }
    return reply_ok_flag(n, q->id, 1, NULL);
}

static int rpc_backlight_get(node *n, const rpc_req *q)
{
    ncbor_w w;
    int level = n->plat.backlight_get != NULL ? n->plat.backlight_get(n->plat.ctx) : -1;

    if (level < 0) {
        return reply_error(n, q->id, "no_backlight: this node cannot read the backlight");
    }
    reply_head(&w, n, q->id, 1);
    ncbor_w_text(&w, "level");
    ncbor_w_uint(&w, (uint64_t)level);
    return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
}

/* ------------------------------------------------------------ input.touch（觸控校準） */

static int rpc_calibration_get(node *n, const rpc_req *q)
{
    ncbor_w w;

    if (!n->cfg.touch_calibration) {
        return reply_error(n, q->id, "no_calibration: this node does not calibrate its touch");
    }
    reply_head(&w, n, q->id, 4);
    ncbor_w_text(&w, "swap");
    ncbor_w_bool(&w, n->tcal.swap);
    ncbor_w_text(&w, "flip_x");
    ncbor_w_bool(&w, n->tcal.flip_x);
    ncbor_w_text(&w, "flip_y");
    ncbor_w_bool(&w, n->tcal.flip_y);
    ncbor_w_text(&w, "stored");
    ncbor_w_bool(&w, n->tcal_stored);
    return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
}

static int rpc_calibration_set(node *n, const rpc_req *q)
{
    ncbor_r r;
    uint64_t pairs, i;
    int got[3] = {0, 0, 0}, val[3] = {0, 0, 0};
    uint8_t b[EW_TCAL_STORE_LEN];
    ew_tcal c;

    if (!n->cfg.touch_calibration) {
        return reply_error(n, q->id, "no_calibration: this node does not calibrate its touch");
    }
    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) { return reply_error(n, q->id, "bad_args: args is not a map"); }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        int which = -1;
        if (ncbor_r_text(&r, &k, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(k, kl, "swap")) { which = 0; }
        else if (ncbor_text_is(k, kl, "flip_x")) { which = 1; }
        else if (ncbor_text_is(k, kl, "flip_y")) { which = 2; }
        if (which >= 0) {
            if (ncbor_r_bool(&r, &val[which]) != 0) { return reply_error(n, q->id, "bad_args: swap, flip_x and flip_y must be booleans"); }
            got[which] = 1;
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (!got[0] || !got[1] || !got[2]) {
        return reply_ok_flag(n, q->id, 0, "bad_calibration: swap, flip_x and flip_y are all required");
    }
    c.swap = val[0] != 0; c.flip_x = val[1] != 0; c.flip_y = val[2] != 0;
    ew_tcal_pack(&c, b);
    if (n->plat.store_put(n->plat.ctx, "tcal", b, sizeof(b)) != 0) {
        return reply_ok_flag(n, q->id, 0, "store_failed: the board could not save the calibration");   /* 現值不變 */
    }
    n->tcal = c;
    n->tcal_stored = 1;
    return reply_ok_flag(n, q->id, 1, NULL);
}

static int rpc_calibration_reset(node *n, const rpc_req *q)
{
    static const uint8_t cleared[EW_TCAL_STORE_LEN] = {0u, 0u};   /* 版本 0＝沒有存過（ew_tcal_unpack 不認） */

    if (!n->cfg.touch_calibration) {
        return reply_error(n, q->id, "no_calibration: this node does not calibrate its touch");
    }
    if (n->plat.store_put(n->plat.ctx, "tcal", cleared, sizeof(cleared)) != 0) {
        return reply_ok_flag(n, q->id, 0, "store_failed: the board could not clear the calibration");
    }
    n->tcal = ew_tcal_default();
    n->tcal_stored = 0;
    return reply_ok_flag(n, q->id, 1, NULL);
}

/* ------------------------------------------------------------ audio.mic／audio.speaker 串流版（lite 節點） */

#define AUDIO_CHUNK_SAMPLES 1600u
#define AUDIO_CHUNK_BYTES   (AUDIO_CHUNK_SAMPLES * 2u)
#define AUDIO_READ_TIMEOUT_DEFAULT_MS 1000u
#define AUDIO_READ_TIMEOUT_MAX_MS     30000u     /* what the contract allows in `timeout_ms` */
#define AUDIO_READ_WAIT_MAX_MS        5000u      /* what one call really waits: a longer one is answered with `timeout: true` after this, the caller asks again. The link is not served while the driver blocks */
#define AUDIO_REC_MAX_S_MAX 3600u
#define AUDIO_LEVEL_MS 1000u
#define AUDIO_SPK_IDLE_MS 500u
#define AUDIO_CHUNK_BYTES_MAX 8192u

/* audio.mic 與 audio.speaker 的 ended 數據點（MicEnded：max、error；SpeakerEnded：done、preempted、error）。 */
static int publish_ended(node *n, const char *kind, const char *why)
{
    ncbor_w w;

    ncbor_w_init(&w, n->out, sizeof(n->out));
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "why");
    ncbor_w_text(&w, why);
    return publish_data(n, kind, "ended", n->out, w.len);
}

/* The recording is over without `mic.stop`: the driver is closed, and the Hub is told why once (the next read says not_recording, a `stop` is still ok: rec_ended_sent). */
static void rec_end(node *n, const char *why)
{
    n->rec_ended_sent = 1;
    n->rec_active = 0;
    (void)n->plat.mic_stop(n->plat.ctx);
    (void)publish_ended(n, "audio.mic", why);
}

/* The playback is over: the driver is closed and the next one starts at chunk 0. why = NULL: the caller asked for it (`stop`), nobody has to be told. */
static void spk_end(node *n, const char *why)
{
    n->spk_active = 0;
    n->spk_expect_seq = 0u;
    if (n->plat.speaker_stop != NULL) {
        (void)n->plat.speaker_stop(n->plat.ctx);
    }
    if (why != NULL) {
        (void)publish_ended(n, "audio.speaker", why);
    }
}

/* The end of a streaming playback is that no chunk comes any more. Called by the round and at every speaker call, with the lock held. */
static void spk_tick(node *n)
{
    if (n->spk_active && (uint32_t)(now(n) - n->spk_last_ms) >= AUDIO_SPK_IDLE_MS) {
        spk_end(n, "done");
    }
}

/* The link is gone, and with it the only one who reads the microphone or feeds the speaker: neither stays open. There is nobody to tell. */
static void audio_drop(node *n)
{
    if (n->rec_active) {
        n->rec_active = 0;
        n->rec_ended_sent = 0;
        (void)n->plat.mic_stop(n->plat.ctx);
    }
    if (n->spk_active) {
        spk_end(n, NULL);
    }
}

/* 錄音中的音量數據點（最多一秒一則，由呼叫端節流）。 */
static int publish_mic_level(node *n, int level, uint32_t elapsed_ms)
{
    ncbor_w w;

    ncbor_w_init(&w, n->out, sizeof(n->out));
    ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "level");
    ncbor_w_int(&w, (int64_t)level);
    ncbor_w_text(&w, "seconds");
    ncbor_w_f64(&w, (double)elapsed_ms / 1000.0);
    return publish_data(n, "audio.mic", "level", n->out, w.len);
}

/* 錄音到期或該報 level：mic 相關入口與 run_cycle 共用。持鎖呼叫（和 publish_button 一族同）。
 * 到期：發布 ended、停平台錄音、清 rec_active（Hub 下一次 read 會拿到 not_recording）。 */
static void rec_tick(node *n)
{
    uint32_t t;

    if (!n->rec_active) {
        return;
    }
    t = now(n);
    if (!n->rec_ended_sent && (uint32_t)(t - n->rec_t0) >= n->rec_max_s * 1000u) {
        rec_end(n, "max");
    } else if (n->rec_active && (uint32_t)(t - n->rec_last_level_ms) >= AUDIO_LEVEL_MS) {
        int level = 0;
        if (n->plat.mic_level != NULL && n->plat.mic_level(n->plat.ctx, &level) == 0 &&
            level >= 0 && level <= 100) {
            n->rec_last_level_ms = t;
            (void)publish_mic_level(n, level, t - n->rec_t0);
        }
    }
}

static int rpc_mic_start(node *n, const rpc_req *q)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t v = 0;
    int have = 0;
    char err[96];

    if (!mic_streams(n)) {
        return reply_error(n, q->id, "no_microphone: this node cannot record");
    }
    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) { return reply_error(n, q->id, "bad_args: args is not a map"); }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ncbor_r_text(&r, &k, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(k, kl, "max_seconds")) {
            if (ncbor_r_int(&r, &v) != 0) { return reply_error(n, q->id, "bad_args: max_seconds"); }
            have = 1;
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (!have) {
        v = 30;
    }
    if (v < 1 || v > (int64_t)AUDIO_REC_MAX_S_MAX) {
        snprintf(err, sizeof(err), "bad_args: max_seconds must be an integer from 1 to %u (got %lld)", AUDIO_REC_MAX_S_MAX, (long long)v);
        return reply_ok_flag(n, q->id, 0, err);
    }
    rec_tick(n);   /* 上一段到期沒清的，先結掉（ended 已發布），再開新的 */
    if (n->rec_active) {
        return reply_ok_flag(n, q->id, 0, "busy: a recording is going on");
    }
    if (n->spk_active) {
        spk_end(n, "preempted");             /* the microphone and the speaker share one line on some boards: the recording takes it */
    }
    if (n->plat.mic_start(n->plat.ctx, (uint32_t)v) != 0) {
        return reply_ok_flag(n, q->id, 0, "unavailable: the microphone cannot be opened");
    }
    n->rec_active = 1;
    n->rec_ended_sent = 0;
    n->rec_t0 = now(n);
    n->rec_max_s = (uint32_t)v;
    n->rec_last_level_ms = n->rec_t0;
    {
        ncbor_w w;
        reply_head(&w, n, q->id, 2);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        ncbor_w_text(&w, "max_seconds");
        ncbor_w_uint(&w, (uint64_t)v);
        if (w.overflow) {
            return reply_error(n, q->id, "internal: reply buffer");
        }
        return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
    }
}

static int rpc_mic_read(node *n, const rpc_req *q)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t v = (int64_t)AUDIO_READ_TIMEOUT_DEFAULT_MS;
    int16_t pcm[AUDIO_CHUNK_SAMPLES];
    int got;
    char err[96];

    if (n->plat.mic_read == NULL) {
        return reply_error(n, q->id, "no_microphone: this node cannot record");
    }
    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) { return reply_error(n, q->id, "bad_args: args is not a map"); }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ncbor_r_text(&r, &k, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(k, kl, "timeout_ms")) {
            if (ncbor_r_int(&r, &v) != 0) { return reply_error(n, q->id, "bad_args: timeout_ms"); }
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (v < 0 || v > (int64_t)AUDIO_READ_TIMEOUT_MAX_MS) {
        snprintf(err, sizeof(err), "bad_args: timeout_ms must be an integer from 0 to %u (got %lld)", AUDIO_READ_TIMEOUT_MAX_MS, (long long)v);
        return reply_ok_flag(n, q->id, 0, err);
    }
    rec_tick(n);
    if (!n->rec_active) {
        return reply_ok_flag(n, q->id, 0, "not_recording: nothing was started");
    }
    got = n->plat.mic_read(n->plat.ctx, pcm, v < (int64_t)AUDIO_READ_WAIT_MAX_MS ? (uint32_t)v : AUDIO_READ_WAIT_MAX_MS);
    if (got < 0) {
        rec_end(n, "error");
        return reply_ok_flag(n, q->id, 0, "mic_failed: the microphone failed");
    }
    {
        ncbor_w w;
        reply_head(&w, n, q->id, 2u);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        if (got > 0) {
            ncbor_w_text(&w, "pcm");
            ncbor_w_bytes(&w, (const uint8_t *)pcm, (size_t)got * 2u);
        } else {
            ncbor_w_text(&w, "timeout");
            ncbor_w_bool(&w, 1);
        }
        if (w.overflow) {
            return reply_error(n, q->id, "internal: reply buffer");
        }
        return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
    }
}

static int rpc_mic_stop(node *n, const rpc_req *q)
{
    rec_tick(n);
    if (!n->rec_active && !n->rec_ended_sent) {
        return reply_ok_flag(n, q->id, 0, "not_recording: nothing was started");
    }
    /* 自動停過的（ended 已發布）： Hub 手上的塊就是全部，這裡只回 ok。 */
    n->rec_active = 0;
    if (n->plat.mic_stop != NULL) {
        n->plat.mic_stop(n->plat.ctx);
    }
    return reply_ok_flag(n, q->id, 1, NULL);
}

static int rpc_speaker_play(node *n, const rpc_req *q)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t volume = -1;
    int have_blob = 0;

    if (!speaker_streams(n)) {
        return reply_error(n, q->id, "no_speaker: this node cannot play");
    }
    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) { return reply_error(n, q->id, "bad_args: args is not a map"); }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ncbor_r_text(&r, &k, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(k, kl, "volume")) {
            if (ncbor_r_int(&r, &volume) != 0) { return reply_error(n, q->id, "bad_args: volume"); }
        } else if (ncbor_text_is(k, kl, "blob")) {
            have_blob = 1;
            if (ncbor_r_skip(&r) != 0) { return reply_error(n, q->id, "bad_args"); }
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (n->rec_active) {
        return reply_ok_flag(n, q->id, 0, "busy: a recording is going on");
    }
    if (volume >= 0) {
        if (volume > 100) {
            return reply_ok_flag(n, q->id, 0, "bad_args: volume must be an integer from 0 to 100");
        }
        if (n->plat.speaker_set_volume != NULL) {
            n->plat.speaker_set_volume(n->plat.ctx, (int)volume);
        }
    }
    if (have_blob) {
        /* 串流節點沒有裝置端 blob 倉：帶 handle 的 play 到不了這裡（Hub 的 take 會先把它展開成位元組而對不上契約）。
         * 真送到的話，明確拒絕，不吞。 */
        return reply_ok_flag(n, q->id, 0, "no_such_blob: streaming nodes take chunks, not handles");
    }
    spk_tick(n);
    n->spk_expect_seq = 0;
    return reply_ok_flag(n, q->id, 1, NULL);
}

static int rpc_speaker_chunk(node *n, const rpc_req *q)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t seq = -1;
    const uint8_t *pcm = NULL;
    size_t pcm_len = 0;

    if (!speaker_streams(n)) {
        return reply_error(n, q->id, "no_speaker: this node cannot play");
    }
    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) { return reply_error(n, q->id, "bad_args: args is not a map"); }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ncbor_r_text(&r, &k, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(k, kl, "seq")) {
            if (ncbor_r_int(&r, &seq) != 0) { return reply_error(n, q->id, "bad_args: seq"); }
        } else if (ncbor_text_is(k, kl, "pcm")) {
            if (ncbor_r_bytes(&r, &pcm, &pcm_len) != 0) { return reply_error(n, q->id, "bad_args: pcm"); }
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (seq < 0 || pcm == NULL || pcm_len == 0u || (pcm_len & 1u) != 0u || pcm_len > AUDIO_CHUNK_BYTES_MAX) {
        return reply_ok_flag(n, q->id, 0, "bad_chunk: pcm must be whole samples, 2 to 8192 bytes");
    }
    if (n->rec_active) {
        return reply_ok_flag(n, q->id, 0, "busy: a recording is going on");
    }
    spk_tick(n);
    if ((uint64_t)seq != (uint64_t)n->spk_expect_seq) {
        char err[96];
        snprintf(err, sizeof(err), "bad_seq: expected chunk %lu (got %lld)", (unsigned long)n->spk_expect_seq, (long long)seq);
        return reply_ok_flag(n, q->id, 0, err);
    }
    if (n->plat.speaker_chunk(n->plat.ctx, (const int16_t *)pcm, pcm_len / 2u) != 0) {
        spk_end(n, "error");
        return reply_ok_flag(n, q->id, 0, "speaker_failed: the speaker failed");
    }
    n->spk_expect_seq++;
    n->spk_active = 1;
    n->spk_last_ms = now(n);                 /* after the driver took it: a driver that blocks while it plays does not use up the idle time */
    {
        ncbor_w w;
        reply_head(&w, n, q->id, 2);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        ncbor_w_text(&w, "received");
        ncbor_w_uint(&w, (uint64_t)n->spk_expect_seq);
        if (w.overflow) {
            return reply_error(n, q->id, "internal: reply buffer");
        }
        return publish(n, WEAVE_TOPIC_RPC_REPLY, n->out, w.len, NULL, 0u, NULL);
    }
}

static int rpc_speaker_stop(node *n, const rpc_req *q)
{
    spk_end(n, NULL);
    return reply_ok_flag(n, q->id, 1, NULL);
}

static int rpc_speaker_volume(node *n, const rpc_req *q)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t v = -1;
    char err[96];

    if (n->plat.speaker_set_volume == NULL) {
        return reply_error(n, q->id, "no_speaker: this node cannot play");
    }
    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) { return reply_error(n, q->id, "bad_args: args is not a map"); }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ncbor_r_text(&r, &k, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(k, kl, "percent")) {
            if (ncbor_r_int(&r, &v) != 0) { return reply_error(n, q->id, "bad_args: percent"); }
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (v < 0 || v > 100) {
        snprintf(err, sizeof(err), "bad_args: percent must be an integer from 0 to 100 (got %lld)", (long long)v);
        return reply_ok_flag(n, q->id, 0, err);
    }
    n->plat.speaker_set_volume(n->plat.ctx, (int)v);
    return reply_ok_flag(n, q->id, 1, NULL);
}

/* ------------------------------------------------------------ actuator.led／audio.tone（簡單輸出） */

/* color 是不是能力 spec 的 colors 清單裡的一個（spec 是 CBOR map，colors 是文字陣列） */
static int led_color_allowed(const node_cap_desc *cap, const char *color, size_t len)
{
    ncbor_r r;
    uint64_t pairs, i, j, count;

    ncbor_r_init(&r, cap->spec, cap->spec_len);
    if (ncbor_r_map(&r, &pairs) != 0) { return 0; }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ncbor_r_text(&r, &k, &kl) != 0) { return 0; }
        if (ncbor_text_is(k, kl, "colors")) {
            if (ncbor_r_array(&r, &count) != 0) { return 0; }
            for (j = 0; j < count; ++j) {
                const char *s;
                size_t sl;
                if (ncbor_r_text(&r, &s, &sl) != 0) { return 0; }
                if (sl == len && memcmp(s, color, len) == 0) { return 1; }
            }
            return 0;
        }
        if (ncbor_r_skip(&r) != 0) { return 0; }
    }
    return 0;
}

static int rpc_led_set(node *n, const rpc_req *q, const node_cap_desc *cap)
{
    ncbor_r r;
    uint64_t pairs, i;
    const char *color = NULL;
    size_t color_len = 0;
    int on = 0, have_on = 0;
    char name[24], err[96];

    if (n->plat.led_set == NULL) {
        return reply_error(n, q->id, "no_led: this node cannot drive the LED");
    }
    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) { return reply_error(n, q->id, "bad_args: args is not a map"); }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ncbor_r_text(&r, &k, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(k, kl, "color")) {
            if (ncbor_r_text(&r, &color, &color_len) != 0) { return reply_error(n, q->id, "bad_args: color must be text"); }
        } else if (ncbor_text_is(k, kl, "on")) {
            if (ncbor_r_bool(&r, &on) != 0) { return reply_error(n, q->id, "bad_args: on must be a boolean"); }
            have_on = 1;
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (color == NULL || !have_on) {
        return reply_error(n, q->id, "bad_args: color and on are required");
    }
    if (color_len >= sizeof(name) || !led_color_allowed(cap, color, color_len)) {
        snprintf(err, sizeof(err), "bad_color: this LED has no color \"%.*s\"", (int)(color_len < 20u ? color_len : 20u), color);
        return reply_error(n, q->id, err);
    }
    memcpy(name, color, color_len);
    name[color_len] = '\0';
    if (n->plat.led_set(n->plat.ctx, name, on != 0) != 0) {
        return reply_error(n, q->id, "led_failed: the board could not drive the LED");
    }
    return reply_ok_flag(n, q->id, 1, NULL);   /* 契約的結果只有 ok（沒有 error 欄位），失敗一律走錯誤回覆 */
}

static int rpc_tone_play(node *n, const rpc_req *q)
{
    ncbor_r r;
    uint64_t pairs, i;
    int64_t hz = -1, ms = -1;
    char err[112];

    if (n->plat.tone_play == NULL) {
        return reply_error(n, q->id, "no_tone: this node has no buzzer");
    }
    ncbor_r_init(&r, q->args, q->args_len);
    if (ncbor_r_map(&r, &pairs) != 0) { return reply_error(n, q->id, "bad_args: args is not a map"); }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ncbor_r_text(&r, &k, &kl) != 0) { return reply_error(n, q->id, "bad_args"); }
        if (ncbor_text_is(k, kl, "hz")) {
            if (ncbor_r_int(&r, &hz) != 0) { return reply_error(n, q->id, "bad_args: hz must be an integer"); }
        } else if (ncbor_text_is(k, kl, "ms")) {
            if (ncbor_r_int(&r, &ms) != 0) { return reply_error(n, q->id, "bad_args: ms must be an integer"); }
        } else if (ncbor_r_skip(&r) != 0) {
            return reply_error(n, q->id, "bad_args");
        }
    }
    if (hz < NODE_TONE_HZ_MIN || hz > NODE_TONE_HZ_MAX || ms < 1 || ms > NODE_TONE_MS_MAX) {
        snprintf(err, sizeof(err), "bad_tone: hz must be %d to %d and ms 1 to %d (got hz %lld, ms %lld)", NODE_TONE_HZ_MIN,
                 NODE_TONE_HZ_MAX, NODE_TONE_MS_MAX, (long long)hz, (long long)ms);
        return reply_error(n, q->id, err);
    }
    if (n->plat.tone_play(n->plat.ctx, (int)hz, (int)ms) != 0) {
        return reply_error(n, q->id, "tone_failed: the board could not play the tone");
    }
    return reply_ok_flag(n, q->id, 1, NULL);
}

/* 網路 RPC 與本機呼叫共用的 dispatch：q 已解好。本機呼叫（call_origin＝LOCAL）遇到不認識的能力或方法回 not_supported，遠端照舊 no_such_method。 */
static int dispatch_req(node *n, const rpc_req *q)
{
    const node_board *b = n->cfg.board;
    const node_cap_desc *sleep_cap = cap_of_kind(n, "node.sleep");
    char msg[100];

    {
        const node_cap_desc *fw_cap = cap_of_kind(n, "sys.firmware");
        if (fw_cap != NULL && strcmp(q->cap, fw_cap->id) == 0) {
            if (n->call_origin == NODE_ORIGIN_REMOTE && !peer_may(n, fw_cap->kind, q->method)) {
                return reply_error(n, q->id, "denied: this node has no key, its peer may not change the firmware");
            }
            if (strcmp(q->method, "status") == 0) { return rpc_fw_status(n, q); }
            if (strcmp(q->method, "begin") == 0) { return rpc_fw_begin(n, q); }
            if (strcmp(q->method, "chunk") == 0) { return rpc_fw_chunk(n, q); }
            if (strcmp(q->method, "finish") == 0) { return rpc_fw_finish(n, q); }
            if (strcmp(q->method, "abort") == 0) { return rpc_fw_abort(n, q); }
            if (strcmp(q->method, "restart") == 0) { return rpc_fw_restart(n, q); }
            if (strcmp(q->method, "rescue") == 0) { return rpc_fw_rescue(n, q); }
            if (strcmp(q->method, "last_crash") == 0) { return rpc_fw_last_crash(n, q); }
            if (strcmp(q->method, "ack_crash") == 0) { return rpc_fw_ack_crash(n, q); }
            if (strcmp(q->method, "trial_log") == 0) { return rpc_fw_trial_log(n, q); }
            if (strcmp(q->method, "ack_trial_log") == 0) { return rpc_fw_ack_trial_log(n, q); }
        }
    }
    {
        const node_cap_desc *dbg_cap = cap_of_kind(n, "sys.debug");
        if (dbg_cap != NULL && strcmp(q->cap, dbg_cap->id) == 0) {
            if (n->call_origin == NODE_ORIGIN_REMOTE && !peer_may(n, dbg_cap->kind, q->method)) {
                return reply_error(n, q->id, "denied: this node has no key, its peer may not use Debug Mode");
            }
            if (strcmp(q->method, "status") == 0) { return rpc_debug_status(n, q); }
            if (strcmp(q->method, "enable") == 0) { return rpc_debug_enable(n, q); }
            if (strcmp(q->method, "disable") == 0) { return rpc_debug_disable(n, q); }
            if (strcmp(q->method, "log") == 0) { return rpc_debug_log(n, q); }
            if (strcmp(q->method, "ack_log") == 0) { return rpc_debug_ack_log(n, q); }
        }
    }
    {
        const node_cap_desc *clock_cap = cap_of_kind(n, "sys.clock");
        if (clock_cap != NULL && strcmp(q->cap, clock_cap->id) == 0 && strcmp(q->method, "now") == 0) {
            return rpc_clock_now(n, q);
        }
    }
    {
        const node_cap_desc *log_cap = cap_of_kind(n, "sys.log");
        if (log_cap != NULL && strcmp(q->cap, log_cap->id) == 0 && strcmp(q->method, "tail") == 0) {
            return rpc_log_tail(n, q);
        }
    }
    {
        static const char *const ext_kinds[] = {"ui.widget", "sys.install"};
        unsigned e;
        for (e = 0; e < sizeof(ext_kinds) / sizeof(ext_kinds[0]); ++e) {
            const node_cap_desc *x_cap = cap_of_kind(n, ext_kinds[e]);
            if (x_cap != NULL && strcmp(q->cap, x_cap->id) == 0) {
                const int rc = rpc_ext(n, q, ext_kinds[e]);
                if (rc != 1) {
                    return rc;                /* 1＝平台不支援這個方法：往下走，回 no_such_method／not_supported */
                }
            }
        }
    }
    {
        const node_cap_desc *bl_cap = cap_of_kind(n, "display.backlight");
        if (bl_cap != NULL && strcmp(q->cap, bl_cap->id) == 0) {
            if (strcmp(q->method, "set") == 0) { return rpc_backlight_set(n, q, bl_cap); }
            if (strcmp(q->method, "get") == 0) { return rpc_backlight_get(n, q); }
            if (strcmp(q->method, "off") == 0) { return rpc_backlight_off(n, q); }
            if (strcmp(q->method, "wake") == 0) { return rpc_backlight_wake(n, q); }
            if (strcmp(q->method, "idle") == 0) { return rpc_backlight_idle(n, q); }
        }
    }
    {
        const node_cap_desc *led_cap = cap_of_kind(n, "actuator.led");
        const node_cap_desc *tone_cap = cap_of_kind(n, "audio.tone");
        if (led_cap != NULL && strcmp(q->cap, led_cap->id) == 0 && strcmp(q->method, "set") == 0) { return rpc_led_set(n, q, led_cap); }
        if (tone_cap != NULL && strcmp(q->cap, tone_cap->id) == 0 && strcmp(q->method, "play") == 0) { return rpc_tone_play(n, q); }
    {
        const node_cap_desc *mic_cap = cap_of_kind(n, "audio.mic");
        if (mic_cap != NULL && strcmp(q->cap, mic_cap->id) == 0) {
            if (strcmp(q->method, "start") == 0) { return rpc_mic_start(n, q); }
            if (strcmp(q->method, "read") == 0) { return rpc_mic_read(n, q); }
            if (strcmp(q->method, "stop") == 0) { return rpc_mic_stop(n, q); }
        }
    }
    {
        const node_cap_desc *spk_cap = cap_of_kind(n, "audio.speaker");
        if (spk_cap != NULL && strcmp(q->cap, spk_cap->id) == 0) {
            if (strcmp(q->method, "play") == 0) { return rpc_speaker_play(n, q); }
            if (strcmp(q->method, "chunk") == 0) { return rpc_speaker_chunk(n, q); }
            if (strcmp(q->method, "stop") == 0) { return rpc_speaker_stop(n, q); }
            if (strcmp(q->method, "set_volume") == 0) { return rpc_speaker_volume(n, q); }
        }
    }
    }
    {
        const node_cap_desc *touch_cap = cap_of_kind(n, "input.touch");
        if (touch_cap != NULL && strcmp(q->cap, touch_cap->id) == 0) {
            if (strcmp(q->method, "calibration_get") == 0) { return rpc_calibration_get(n, q); }
            if (strcmp(q->method, "calibration_set") == 0) { return rpc_calibration_set(n, q); }
            if (strcmp(q->method, "calibration_reset") == 0) { return rpc_calibration_reset(n, q); }
        }
    }
    if (has_screen(b) && strcmp(q->cap, b->screen_cap_id) == 0) {
        if (strcmp(q->method, "show") == 0) { return rpc_show(n, q); }
        if (strcmp(q->method, "snapshot") == 0 && has_picture(n)) { return rpc_snapshot(n, q); }
    } else if (sleep_cap != NULL && strcmp(q->cap, sleep_cap->id) == 0) {
        if (strcmp(q->method, "hint") == 0) { return rpc_hint(n, q); }
        if (strcmp(q->method, "status") == 0) { return rpc_status(n, q); }
        if (strcmp(q->method, "hold") == 0) { return rpc_hold(n, q); }
        if (strcmp(q->method, "settled") == 0) { return rpc_settled(n, q); }
    }
    snprintf(msg, sizeof(msg), "%s: %.30s.%.30s", n->call_origin == NODE_ORIGIN_LOCAL ? "not_supported" : "no_such_method", q->cap, q->method);
    return reply_error(n, q->id, msg);
}

static int dispatch_rpc(node *n)
{
    rpc_req q;

    n->call_origin = NODE_ORIGIN_REMOTE;
    if (n->cur_overflow) {
        if (parse_rpc(n->cur_payload, n->cur_len, &q, 1) == 0) {
            return reply_error(n, q.id, "too_large: request does not fit in this node's receive buffer");
        }
        return 0;
    }
    if (parse_rpc(n->cur_payload, n->cur_len, &q, 0) != 0 || q.args == NULL) {
        if (parse_rpc(n->cur_payload, n->cur_len, &q, 1) == 0) {
            return reply_error(n, q.id, "bad_request: unreadable RPC");
        }
        return 0;
    }
    return dispatch_req(n, &q);
}

/* ------------------------------------------------------------ 向別的節點與 Hub 借能力（裝置上的 app 的呼叫與訂閱） */

/* 交出去的呼叫結束了（回覆、失敗或逾時）：把這一格空出來並告訴系統層。持鎖。 */
static void remote_finish(node *n, unsigned i, int ok, const uint8_t *res, size_t res_len, const char *error)
{
    const uint32_t token = n->rp[i].token;

    n->rp[i] = n->rp[--n->nrp];
    if (n->plat.remote_done != NULL) {
        n->plat.remote_done(n->plat.ctx, token, ok, res, res_len, error);
    }
}

/* 連線結束：還沒回覆的呼叫一律以 offline 結束（系統層保證每個交出去的 token 正好結束一次）。持鎖。 */
static void remote_fail_all(node *n)
{
    while (n->nrp > 0u) {
        remote_finish(n, n->nrp - 1u, 0, NULL, 0u, "offline: the link to the Hub closed before the answer came");
    }
}

/* 把一個請求編成 RpcRequest 或 SUBSCRIBE／UNSUBSCRIBE 送出（持鎖，在 n->out 裡編）。回 0 或 -1。 */
static int remote_send(node *n, const node_remote_req *q)
{
    static const uint8_t empty_map[] = {0xa0};
    ncbor_w w;
    bl_msg_header h;
    const int has_app = q->app_id != NULL && q->app_id[0] != '\0';
    uint16_t id = 0u;

    if (q->op == NODE_REMOTE_SUBSCRIBE || q->op == NODE_REMOTE_UNSUBSCRIBE) {
        memset(&h, 0, sizeof(h));
        h.cmd = q->op == NODE_REMOTE_SUBSCRIBE ? BORROWLINK_MSG_SUBSCRIBE : BORROWLINK_MSG_UNSUBSCRIBE;
        h.source_node_id = q->node;
        h.topic = q->topic;
        h.lease_seconds = 0u;                                  /* 連線結束就失效：重連之後由系統層重新訂閱 */
        h.queue_policy = q->latest ? BORROWLINK_QUEUE_LATEST : BORROWLINK_QUEUE_ONLINE_ONLY;
        return send_msg(n, &h, NULL, 0u, NULL, 0u, NULL);
    }
    ncbor_w_init(&w, n->out, sizeof(n->out));
    ncbor_w_map(&w, has_app ? 6 : 5);
    ncbor_w_text(&w, "id");
    ncbor_w_uint(&w, n->rpc_seq + 1u);
    ncbor_w_text(&w, "to");
    ncbor_w_uint(&w, q->node);
    ncbor_w_text(&w, "cap");
    ncbor_w_text(&w, q->cap);
    ncbor_w_text(&w, "method");
    ncbor_w_text(&w, q->method);
    ncbor_w_text(&w, "args");
    ncbor_w_raw(&w, q->args != NULL && q->args_len > 0u ? q->args : empty_map, q->args != NULL && q->args_len > 0u ? q->args_len : sizeof(empty_map));
    if (has_app) {
        ncbor_w_text(&w, "app");
        ncbor_w_map(&w, 3);
        ncbor_w_text(&w, "id");
        ncbor_w_text(&w, q->app_id);
        ncbor_w_text(&w, "version");
        ncbor_w_text(&w, q->app_version != NULL ? q->app_version : "");
        ncbor_w_text(&w, "contract_version");
        ncbor_w_uint(&w, q->app_contract);
    }
    if (w.overflow) {
        return -2;                                             /* 請求太大（n->out 放不下） */
    }
    if (publish(n, WEAVE_TOPIC_RPC_REQUEST, n->out, w.len, NULL, 0u, &id) != 0) {
        return -1;
    }
    ++n->rpc_seq;
    n->rp[n->nrp].token = q->token;
    n->rp[n->nrp].id = n->rpc_seq;
    n->rp[n->nrp].t0 = now(n);
    ++n->nrp;
    return 0;
}

/* 主迴圈每一圈：先讓逾時的呼叫結束，再把系統層排著的請求送出去（一圈最多幾個，免得塞住收訊）。 */
static void remote_flush(node *n)
{
    unsigned guard, i;

    if (n->plat.remote_next == NULL) {
        return;
    }
    lock_(n);
    for (i = 0; i < n->nrp;) {
        if ((uint32_t)(now(n) - n->rp[i].t0) >= NODE_REMOTE_TIMEOUT_MS) {
            remote_finish(n, i, 0, NULL, 0u, "timeout: the Hub did not answer");
        } else {
            ++i;
        }
    }
    unlock_(n);
    for (guard = 0; guard < 4u && n->nrp < NODE_REMOTE_PENDING; ++guard) {
        node_remote_req q;
        int rc;

        memset(&q, 0, sizeof(q));
        if (!n->plat.remote_next(n->plat.ctx, &q)) {
            break;
        }
        lock_(n);
        rc = remote_send(n, &q);
        if (rc != 0 && q.op == NODE_REMOTE_CALL && n->plat.remote_done != NULL) {
            n->plat.remote_done(n->plat.ctx, q.token, 0, NULL, 0u, rc == -2 ? "too_large: the request does not fit in the node's send buffer" : "offline: the request could not be sent");
        }
        unlock_(n);
        if (rc == -1) {
            break;                                             /* 送不出去：連線有問題，主迴圈會發現 */
        }
    }
}

/* 一則 rpc_reply：找到等它的呼叫，把結果交還系統層。持鎖。 */
static void remote_reply(node *n)
{
    ncbor_r r;
    uint64_t pairs, i, id = 0;
    int ok = 0, have_id = 0;
    const uint8_t *res = NULL;
    size_t res_len = 0u;
    char err[96];

    err[0] = '\0';
    ncbor_r_init(&r, n->cur_payload, n->cur_len);
    if (!n->cur_overflow && ncbor_r_map(&r, &pairs) == 0) {
        for (i = 0; i < pairs; ++i) {
            const char *k;
            size_t kl;

            if (ncbor_r_text(&r, &k, &kl) != 0) {
                break;
            }
            if (ncbor_text_is(k, kl, "id")) {
                have_id = ncbor_r_uint(&r, &id) == 0;
            } else if (ncbor_text_is(k, kl, "ok")) {
                (void)ncbor_r_bool(&r, &ok);
            } else if (ncbor_text_is(k, kl, "result")) {
                const size_t start = r.pos;
                if (ncbor_r_skip(&r) != 0) {
                    break;
                }
                res = n->cur_payload + start;
                res_len = r.pos - start;
            } else if (ncbor_text_is(k, kl, "error")) {
                const char *v;
                size_t vl;
                if (ncbor_r_text(&r, &v, &vl) != 0) {
                    break;
                }
                copy_trunc(err, sizeof(err), v, vl);
            } else if (ncbor_r_skip(&r) != 0) {
                break;
            }
        }
    } else if (n->cur_overflow) {                              /* 回覆太大：只讀得出 id（它在最前面） */
        ncbor_r_init(&r, n->cur_payload, n->cur_len);
        if (ncbor_r_map(&r, &pairs) == 0 && pairs > 0u) {
            const char *k;
            size_t kl;
            if (ncbor_r_text(&r, &k, &kl) == 0 && ncbor_text_is(k, kl, "id")) {
                have_id = ncbor_r_uint(&r, &id) == 0;
            }
        }
        for (i = 0; have_id && i < n->nrp; ++i) {
            if (n->rp[i].id == id) {
                remote_finish(n, (unsigned)i, 0, NULL, 0u, "too_large: the answer does not fit in the node's receive buffer");
                return;
            }
        }
        return;
    }
    if (!have_id) {
        return;
    }
    for (i = 0; i < n->nrp; ++i) {
        if (n->rp[i].id == id) {
            if (ok && res != NULL) {
                remote_finish(n, (unsigned)i, 1, res, res_len, NULL);
            } else {
                remote_finish(n, (unsigned)i, 0, NULL, 0u, err[0] != '\0' ? err : "unknown_error");
            }
            return;
        }
    }
}

/* 處理剛收完的一則 DELIVER（先 ACK 它）。回傳 0 或 -1（送不出去＝連線有問題）。 */
static int handle_deliver(node *n)
{
    uint16_t topic = n->cur.topic;
    uint16_t id = n->cur.id;
    int rc = 0;

    n->deliver_ready = 0;
    n->deliver_t = now(n);
    lock_(n);                                /* 處理一則收到的訊息全程持鎖（回覆用到共用的 n->out）；收訊本身（pump）不在鎖內 */
    if (send_ack(n, id) != 0) {
        unlock_(n);
        return -1;
    }
    if (topic == WEAVE_TOPIC_AUTH) {
        if (n->cur_len <= sizeof(n->auth_chal) && !n->cur_overflow) {
            memcpy(n->auth_chal, n->cur_payload, n->cur_len);
            n->auth_chal_len = n->cur_len;
            n->auth_chal_ready = 1;
        }
    } else if (!n->peer_ok) {
        /* Nothing but the authentication is taken from a peer that has not proved the key: do_auth waits for the hello's ACK and for the challenge with the same pump that
         * delivers requests, so without this a peer that only opened a session had every method of the node for those seconds (firmware, apps, Debug Mode, the log). */
    } else if (topic == WEAVE_TOPIC_RPC_REQUEST && n->opened && !n->finished) {
        rc = dispatch_rpc(n);
    } else if (topic == WEAVE_TOPIC_RPC_REPLY && n->opened && !n->finished) {
        remote_reply(n);                         /* 這個節點的 app 發出的呼叫的回覆 */
    } else if (topic >= WEAVE_TOPIC_DATA_FIRST && n->plat.remote_data != NULL && n->opened && !n->finished && !n->cur_overflow) {
        n->plat.remote_data(n->plat.ctx, n->cur.source_node_id, topic, n->cur_payload, n->cur_len);   /* 訂閱了的別的節點的數據點 */
    }
    unlock_(n);
    return rc;
}

/* ------------------------------------------------------------ 一次醒來 */

static uint32_t backoff_seconds(const node *n)
{
    uint32_t s = n->cfg.backoff_base_s;
    uint32_t k;

    for (k = 1; k < n->failures && s < n->cfg.backoff_max_s; ++k) {
        s *= 2u;
    }
    return s < n->cfg.backoff_max_s ? s : n->cfg.backoff_max_s;
}

/* 有線待命時多久之後自己再跑一輪（秒；0＝不跑）。
 * 和深睡用同一個「下次醒來」：這一輪算出來的 result.sleep_seconds（app 的 hint、沒人理就是上次的間隔、
 * 連線失敗就是 backoff_seconds 的指數退避），待命時再被 standby_checkin_s 封頂；下限是 min_sleep_s，
 * 所以不管設定多小、失敗幾次都不會變成緊密迴圈。 */
static uint32_t standby_due_s(const node *n)
{
    uint32_t due = n->result.sleep_seconds;

    if (n->cfg.standby_checkin_s == 0u) {
        return 0u;
    }
    if (due == 0u || due > n->cfg.standby_checkin_s) {
        due = n->cfg.standby_checkin_s;
    }
    return due < n->cfg.min_sleep_s ? n->cfg.min_sleep_s : due;
}

/* 離線標記占的位置（draw_offline_marker 同一塊）；螢幕比標記還小就是空的。 */
static node_rect marker_rect(const node_board *b)
{
    node_rect r;

    r.x = b->scene.width - 12; r.y = 2; r.w = MARKER_SIZE; r.h = MARKER_SIZE;
    if (r.x < 0 || b->scene.height < 2 + MARKER_SIZE) {
        r.x = 0; r.y = 0; r.w = 0; r.h = 0;
    }
    return r;
}

/* 殘影債的帳本是刷新層唯一的一份（node_refresh.h）：不是發光螢幕、板子宣告了 ghost_hard、帳本放得下、而且平台給了帶指示的 display_present_ex 才有；沒有帳本＝不支援局部，一律整頁。 */
static int ghost_active(const node *n)
{
    return n->ghost_ok && n->plat.display_present_ex != NULL;
}

/* 目前生效的門檻：板子宣告的 ghost_low、ghost_hard 乘上使用者的「殘影清除」比例；沒有帳本時是 0（hard＝0＝不支援局部）。 */
static void ghost_limits_of(const node *n, unsigned *low, unsigned *hard)
{
    unsigned pct = n->ghost_scale_pct != 0u ? n->ghost_scale_pct : 100u;

    *low = ghost_active(n) ? node_ghost_limit(n->cfg.board->ghost_low, pct) : 0u;
    *hard = ghost_active(n) ? node_ghost_limit(n->cfg.board->ghost_hard, pct) : 0u;
}

void node_ghost_limits(const node *n, unsigned *low, unsigned *hard)
{
    ghost_limits_of(n, low, hard);
}

void node_set_ghost_scale(node *n, unsigned pct)
{
    if (n != NULL) {
        n->ghost_scale_pct = pct;
    }
}

void node_set_quick_start(node *n, int on)
{
    if (n != NULL) {
        n->slow_start = on == 0;
    }
}

static unsigned ghost_max_now(const node *n)
{
    unsigned all = 0u, touched = 0u;
    node_rect none;

    none.x = 0; none.y = 0; none.w = 0; none.h = 0;
    if (n->ghost_ok) {
        node_ghost_summary(&n->ghost, &none, &all, &touched);
    }
    return all;
}

/* 帳本的記帳：帳本在這裡改（整個刷新層只有這一個地方改帳本），這一輪的結果也在這裡記下刷新之後的債。
 * 什麼時候：present_with 把畫面交給面板之後、persist_commit 把舊畫面（n->base）換掉之前。按了鍵的人等的是面板開始動；記帳要走過每個改變的像素（800×480 大面積約 70 ms），而這一次刷新用不到它：決策、
 * 給面板與 log 的債（plan 的 ghost_max）都是記帳前的。整個過程都持鎖，中間沒有人看得到還沒記的帳；這時候斷電，帳本本來就只在 RAM，下次開機靠 fbmark 認出來。
 * 局部：外框內新舊畫面不同的像素記債（old＝面板上的舊畫面，沒有就 NULL：外框內每個像素都算）；整頁（含快速整頁）：覆蓋的區域歸零。
 * 失敗的刷新一樣記、不用回補：面板上是什麼不確定時（panel_unsure）下一次一定整頁，帳本隨它歸零。 */
static void ghost_account(node *n, const node_refresh_plan *p, const uint8_t *old_packed, const node_rect *changed)
{
    if (n->ghost_ok && p->mode == NODE_PRESENT_FULL) {
        node_ghost_clear_rect(&n->ghost, &p->rect);
    } else if (n->ghost_ok && p->mode == NODE_PRESENT_PARTIAL) {
        if (old_packed != NULL) {
            node_ghost_add_diff_packed(&n->ghost, old_packed, bpp_of(n->cfg.board), n->fb, changed);
        } else {
            node_ghost_add_rect(&n->ghost, changed);
        }
    }
    n->result.ghost_max = ghost_max_now(n);
}

/* The panel shows the picture `mark` since `t` (lock held). A refresh that failed counts too: what the panel shows then is not known, and nobody may be left without a way to press. */
static void lit_add(node *n, uint32_t mark, uint32_t t)
{
    if (n->lit_n > 0u && n->lit[n->lit_n - 1u].mark == mark) {
        return;                                          /* the same picture again (the status bar, a wash): it is there since the first time */
    }
    if (n->lit_n == NODE_LIT_KEEP) {
        memmove(&n->lit[0], &n->lit[1], sizeof(n->lit[0]) * (NODE_LIT_KEEP - 1u));
        --n->lit_n;
    }
    n->lit[n->lit_n].mark = mark;
    n->lit[n->lit_n].t = t;
    ++n->lit_n;
}

/* The end of a refresh that was not waited for (lock held): 1 = still moving. The baseline was committed when the picture was handed over (the marker in the store says "behind" until the next flush, so a power loss
 * in the middle is a full refresh at the next boot); a refresh that failed makes the panel unsure, exactly as a failed one that was waited for. */
static int panel_settle(node *n, int wait)
{
    uint32_t ended;
    int rc;

    if (!n->panel_open) {
        return 0;
    }
    ended = now(n);
    rc = n->plat.display_settle(n->plat.ctx, wait, &ended);
    if (rc > 0) {
        return 1;
    }
    n->panel_open = 0;
    n->lat.t_end = ended;
    lit_add(n, n->mark_open, ended);
    if (rc < 0) {
        n->panel_unsure = 1;
    }
    return 0;
}

/* 照 plan 把 framebuffer 交給面板（整頁或局部），並記下這一次刷新：失敗＝面板上是什麼不確定，下一次一定整頁。殘影債的帳由呼叫端接著用 ghost_account 記。
 * with_marker：離線標記只畫在交給面板的這一次，刷完還回去（framebuffer 還是乾淨的）。 */
static void present_with(node *n, const node_refresh_plan *p, int with_marker)
{
    const node_board *b = n->cfg.board;
    node_present info;
    uint8_t under[MARKER_SIZE * MARKER_SIZE];
    int rc;

    info.partial = p->mode == NODE_PRESENT_PARTIAL;
    info.rect = p->rect;
    info.ghost = p->ghost_max;
    info.fast = p->mode == NODE_PRESENT_FULL && p->fast;
    info.late_end = n->slow_start;
    info.nowait = n->handing && !with_marker && n->plat.display_present_ex != NULL;
    (void)panel_settle(n, 1);                            /* a refresh in flight ends first: how it ended belongs to it, not to this one */
    n->mark_open = n->mark;
    n->lat.t_start = now(n);
    n->lat.t_draw = n->draw_ms != 0u ? n->draw_ms : n->lat.t_start;
    n->draw_ms = 0u;
    logf_(n, "epd plan mode=%s why=%s rect=%d,%d,%d,%d area=%u%% debt=%u%s", p->mode == NODE_PRESENT_PARTIAL ? "partial" : "full",
          node_refresh_why_name(p->why), p->rect.x, p->rect.y, p->rect.w, p->rect.h, p->area_pct, p->ghost_max, info.fast ? " fast" : "");
    if (with_marker) {
        /* 標記只畫在交給面板的這一次；底下的像素先存起來，刷新完還回去，framebuffer 還是乾淨的 */
        draw_offline_marker(n, n->fb, under);
    }
    if (n->plat.display_present_ex != NULL) {
        rc = n->plat.display_present_ex(n->plat.ctx, n->fb, b->scene.width, b->scene.height, &info);
    } else {
        rc = n->plat.display_present(n->plat.ctx, n->fb, b->scene.width, b->scene.height);
    }
    if (with_marker) {
        undraw_offline_marker(n, n->fb, under);
    }
    n->panel_unsure = rc != 0;
    n->panel_open = info.nowait && rc == 0;
    n->lat.t_end = now(n);
    if (!n->panel_open) {
        lit_add(n, n->mark_open, n->lat.t_end);
    }
    n->lat.partial = info.partial;
    n->lat.why = p->why;
    n->lat.fast = info.fast;
    n->lat.area_pct = p->area_pct;
    n->lat.ghost = p->ghost_max;
    n->lat.rect = p->rect;
    ++n->lat.seq;
    n->result.presented = 1;
    n->result.present_mode = p->mode;
    n->result.present_rect = p->rect;
}

/* A whole-page refresh at once (the screen is on and the connection is open: the picture of the app goes to the panel without waiting for the end of the round). It is a refresh like any other, so it
 * does what present_cycle does around it: the marker is written before the panel moves, then the debt of the page is paid and the baseline becomes what the panel shows. */
static void present_full(node *n)
{
    const node_board *b = n->cfg.board;
    node_refresh_plan p;

    p.mode = NODE_PRESENT_FULL;
    p.rect.x = 0; p.rect.y = 0; p.rect.w = b->scene.width; p.rect.h = b->scene.height;
    p.why = NODE_WHY_NO_PARTIAL;
    p.fast = 0;
    p.area_pct = 100u;
    p.ghost_max = 0u;
    persist_mark(n);
    present_with(n, &p, 0);
    ghost_account(n, &p, NULL, &p.rect);
    persist_commit(n);
}

/* node_refresh_decide 的板子相關輸入：兩個呼叫端共用，欄位一個都不能漏（沒設的欄位是垃圾）。changed 要先填好：這一次碰到的格子的債用它查。 */
static void refresh_in_board(node *n, node_refresh_in *in)
{
    const node_board *b = n->cfg.board;

    ghost_limits_of(n, &in->ghost_low, &in->ghost_hard);
    in->ghost_max = 0u; in->ghost_touched = 0u;
    if (ghost_active(n)) {
        node_ghost_summary(&n->ghost, &in->changed, &in->ghost_max, &in->ghost_touched);
    }
    in->big_pct = 0u;
    in->partial_area_pct = b->partial_area_pct;
    in->clean_fast = b->clean_fast;
}

void node_last_present(node *n, node_present_stat *out)
{
    memset(out, 0, sizeof(*out));
    if (n != NULL) {
        lock_(n);
        *out = n->lat;
        unlock_(n);
    }
}

static void present_cycle(node *n);

/* The picture that waited for the panel is a new picture again (lock held). */
static void due_take(node *n)
{
    if (n->present_due) {
        n->present_due = 0;
        n->fb_dirty = 1;
        n->refresh_req = refresh_stronger(n->refresh_req, n->due_req);
        n->due_req = NODE_REFRESH_AUTO;
    }
}

/* ... and goes out like any (lock held) */
static void present_waiting(node *n)
{
    due_take(n);
    present_cycle(n);
    n->fb_dirty = 0;
    n->refresh_req = NODE_REFRESH_AUTO;
}

/* 連不上 Hub 連續失敗到門檻：在右上角畫離線標記。畫面本身沒有變，所以只要驅動標記那一小塊（支援局部刷新、舊畫面可信的話）。 */
static void present_offline_marker(node *n)
{
    const node_board *b = n->cfg.board;
    node_refresh_in in;
    node_refresh_plan p;

    if (!has_picture(n)) {
        return;
    }
    if (n->present_due) {                               /* a local picture is still waiting for the panel: it goes first, then the panel is what RAM says */
        present_waiting(n);
    }
    (void)panel_settle(n, 1);
    in.req = NODE_REFRESH_AUTO;
    /* 舊畫面可信＝面板上就是 RAM 裡的 framebuffer：電子紙、這次開機還原過、上次刷新成功、這一輪沒有未上屏的新場景 */
    in.have_baseline = !b->emissive && n->fb_live && !n->panel_unsure && !n->fb_dirty;
    in.changed = marker_rect(b);
    in.width = b->scene.width; in.height = b->scene.height;
    in.partial_clean = 0;                               /* 標記本來就是局部、而且不是新內容：不在這裡洗白（洗白留給下一次有場景的醒來） */
    refresh_in_board(n, &in);
    p = node_refresh_decide(&in);
    if (p.mode == NODE_PRESENT_SKIP) {                  /* 螢幕小到放不下標記：沒東西可畫 */
        return;
    }
    persist_mark(n);
    present_with(n, &p, 1);
    ghost_account(n, &p, NULL, &in.changed);            /* there is no old picture to compare: every pixel of the marker counts as changed */
    if (!n->fb_dirty) {
        persist_commit(n);                              /* the picture did not change, the ledger did: the store catches up with both at the next flush */
    } else {
        n->panel_unsure = 1;                            /* the panel shows the new scene plus the marker, the baseline is still the old picture: the next present cannot trust it */
    }
}

/* The accounts of one refresh of present_cycle; the old picture is still in n->base (it is replaced after the refresh). Without an old picture every pixel of the outline counts. */
static void cycle_account(node *n, const node_refresh_plan *p, int have_old, const node_rect *changed)
{
    ghost_account(n, p, have_old ? n->base : NULL, changed);     /* partial: only the changed outline counts, nothing outside it changed */
    if (have_old && n->offline) {
        node_rect m = marker_rect(n->cfg.board);

        ghost_account(n, p, NULL, &m);                   /* a new scene that also erases the marker: the change of the marker is not in the picture difference, count it apart */
    }
}

/* End of a round (or a local show): decide whether the panel moves and how (rules in node_refresh.h): compare with the picture of the panel that is in RAM (n->base), nothing changed = no
 * refresh. Order: diff and decision, the marker, the refresh, and only when the panel was told: the ghost accounting (it needs the old picture), then the baseline is replaced by the new picture.
 * What a person waits for is the panel starting to move, so nothing that is not needed for that comes before it. (node_set_quick_start(0) puts the accounting back before the marker.) Nothing in here reads or writes
 * flash except the one-byte marker that is written before the first refresh after a flush (persist_mark); the picture itself reaches the store later (node_persist_flush). */
static void present_cycle(node *n)
{
    const node_board *b = n->cfg.board;
    node_refresh_in in;
    node_refresh_plan p;
    node_rect none;
    int have_old = 0;                                    /* the diff was against the old picture (the ghost accounting needs the old pixels) */
    /* partial_clean: this round has not refreshed the panel yet (when an early refresh was a partial one it must not be followed by a full one right away), what the panel shows is trusted and
     * the debt of the whole screen reached the low threshold: even without a new scene (or with an unchanged one) take the decision once, so that a full refresh washes the stains. */
    int clean_ok = b->partial_clean && !n->result.presented;
    int clean_due = 0, slow;
    uint32_t t0, t_diff, t_plan, t_mark, t_shown, t_ghost;

    if (!has_picture(n)) {                               /* n->offline is still counted and stored; there is no panel, or no picture, to put the marker on */
        return;
    }
    due_take(n);                                         /* a local picture still waits for the panel: it is part of what is drawn now */
    (void)panel_settle(n, 1);                            /* what is compared below is the picture the panel really has (a failed refresh makes it unsure) */
    if (clean_ok && ghost_active(n) && !b->emissive && !n->panel_unsure) {
        unsigned low, hard;

        ghost_limits_of(n, &low, &hard);
        clean_due = ghost_max_now(n) >= (low == 0u ? 1u : low);
    }
    if (!n->fb_dirty && !n->offline && !clean_due) {
        return;
    }
    t0 = now(n);
    none.x = 0; none.y = 0; none.w = 0; none.h = 0;
    in.req = n->fb_dirty ? n->refresh_req : NODE_REFRESH_AUTO;
    in.have_baseline = 0;
    in.changed = none;
    in.width = b->scene.width; in.height = b->scene.height;
    in.partial_clean = clean_ok;
    if (!b->emissive && !n->panel_unsure) {              /* an emissive screen does not compare (nothing to save by not redrawing, no trusted picture); when unsure: full */
        if (!n->fb_dirty) {
            in.have_baseline = 1;                        /* no new scene (it just came back online): what is in RAM is what is on the panel */
        } else if (n->stage != NULL && n->base_valid) {  /* the picture of the panel is known: compare with it */
            in.have_baseline = 1;
            have_old = 1;
            (void)node_fb_diff_packed(n->base, bpp_of(b), n->fb, b->scene.width, b->scene.height, &in.changed);
        }
    }
    t_diff = now(n);
    if (n->offline) {                                    /* the offline marker is still on the panel: erase it with this one */
        node_rect m = marker_rect(b);

        in.changed = node_rect_union(&in.changed, &m);
    }
    refresh_in_board(n, &in);
    p = node_refresh_decide(&in);
    if (p.mode == NODE_PRESENT_SKIP) {
        logf_(n, "epd skip unchanged debt=%u", p.ghost_max);
        if (n->lit_n > 0u) {                             /* not one pixel is different: the panel showed this picture already */
            n->lit[n->lit_n - 1u].mark = n->mark;
        }
        if (!n->result.presented) {                      /* an earlier refresh of this round did happen (an early one during a hold): the result records that one, not the "unchanged" that came after */
            n->result.present_mode = NODE_PRESENT_SKIP;
            n->result.ghost_max = ghost_max_now(n);
        }
        return;
    }
    t_plan = now(n);
    slow = n->slow_start;                                /* once: another task may throw the switch in between, and this refresh is counted exactly one time */
    if (slow) {
        cycle_account(n, &p, have_old, &in.changed);
    }
    persist_mark(n);                                     /* from here the store is behind the panel: written before the panel moves, so a power loss in the refresh is found at the next boot */
    t_mark = now(n);
    present_with(n, &p, 0);
    t_shown = now(n);
    if (!slow) {
        cycle_account(n, &p, have_old, &in.changed);
    }
    t_ghost = now(n);
    persist_commit(n);                                   /* the picture and the ledger as they are now are the baseline; flash is written later */
    /* with the quick start off the accounting is in `mark`, and `ghost` is 0 */
    logf_(n, "epd cycle diff=%ums plan=%ums mark=%ums | after the refresh ghost=%ums pack=%ums", (unsigned)(t_diff - t0), (unsigned)(t_plan - t_diff), (unsigned)(t_mark - t_plan),
          (unsigned)(t_ghost - t_shown), (unsigned)(now(n) - t_ghost));
}

/* ---- Persistence flush (see "The picture of the panel in RAM, and its persistence"). Never called with the lock held. */

int node_persist_pending(node *n)
{
    return n->stage != NULL && n->persist_dirty;     /* a hint read without the lock: the power loop asks every tick, it must not wait for a present (which holds the lock for the whole refresh) */
}

int node_persist_flush(node *n)
{
    const node_board *b = n->cfg.board;
    static const uint8_t zero = 0u;
    size_t pk = packed_size(b), sz = store_bytes(b);
    unsigned gen;
    uint32_t t0, t_snap, t_write;
    int rc;

    lock_(n);
    if (n->stage == NULL || !n->persist_dirty) {
        unlock_(n);
        return 0;
    }
    if (n->persist_busy) {
        unlock_(n);
        return -1;
    }
    if (!n->base_valid) {                    /* no picture was ever presented or restored: nothing to write, the store keeps what it has */
        n->persist_dirty = 0;
        unlock_(n);
        return 0;
    }
    n->persist_busy = 1;
    t0 = now(n);
    memcpy(n->stage, n->base, pk);           /* a snapshot taken between two presents (a present holds the lock): the picture and the ledger are from the same moment */
    if (sz > pk) {
        node_ghost_pack(&n->ghost, n->stage + pk);
    }
    gen = n->persist_gen;
    t_snap = now(n);
    unlock_(n);

    rc = n->plat.store_put(n->plat.ctx, "fb", n->stage, sz);   /* the slow part: flash erase and write, without the lock */
    t_write = now(n);

    lock_(n);
    n->persist_busy = 0;
    if (rc != 0) {
        logf_(n, "fb: the store refused the picture (%d), the flush will be tried again", rc);
    } else if (n->persist_gen == gen) {      /* no present ran meanwhile: the store is the panel again, the marker can go */
        n->persist_dirty = 0;
        if (n->store_stale && n->plat.store_put(n->plat.ctx, "fbmark", &zero, 1u) == 0) {
            n->store_stale = 0;
        }
    }                                        /* else: a present ran while we wrote; it set the dirty flag again and the marker stays until the next flush */
    logf_(n, "epd persist: %u bytes snapshot=%ums write=%ums rc=%d%s", (unsigned)sz, (unsigned)(t_snap - t0), (unsigned)(t_write - t_snap), rc,
          n->persist_gen != gen ? " (a refresh ran meanwhile, still dirty)" : "");
    unlock_(n);
    return rc == 0 ? 0 : -1;
}

/* ---- Why a round did not connect (woke.fail_log), and the trial image that never confirms
 *
 * A round that fails is noted with its reason and how long it ran: RAM only (a flash write per failure would be a stall for everybody who reads flash, for a number the Hub needs once), the oldest is
 * dropped when the table is full, and the table is cleared when a woke has carried it to the Hub. `failures` (persistent) counts rounds; this says what each of the last few was.
 *
 * The trial state has one owner here: node_core is the only place that marks an image valid (ota_mark_valid, after the Hub accepted the first announcement), so it is also the only place that can say
 * "this image has not managed to, for long enough". The platform gives the numbers (node_config.trial_*) and the clock and the permission to restart; it does not decide.
 */
#define NODE_TRIAL_ROUNDS 3u             /* the rounds of a trial on a sleeping platform that cannot wait between them (plat.wait_ms NULL) */

/* Is a failed round evidence that THIS IMAGE cannot do what the old one did? Only when the network was there: the round got as far as joining a known access point that the scan saw, getting an IP, the session, the
 * authentication or the announcement. A wrong password is the environment's (the old image fails the same); nothing in range (scan), a host that is off or unreachable (hub_connect), a link that dropped later, and a
 * round whose step nobody said are not evidence. */
static int trial_evidence(int code, int step)
{
    if (code == WEAVE_FAILCODE_WIFI_AUTH) {
        return 0;
    }
    switch (step) {
    case WEAVE_FAILSTEP_JOIN:
    case WEAVE_FAILSTEP_IP:
    case WEAVE_FAILSTEP_SESSION:
    case WEAVE_FAILSTEP_AUTH:
    case WEAVE_FAILSTEP_ANNOUNCE:
        return 1;
    default:
        return 0;
    }
}

/* What a piece of evidence is about, in the two words the owner is told (the design has no third): the network side (an access point that the scan saw would not take us, or gave no address) or the host side (the session,
 * the authentication, the announcement). The log line carries the word; the old image shows it. */
static int trial_why_of(int step)
{
    return (step == WEAVE_FAILSTEP_JOIN || step == WEAVE_FAILSTEP_IP) ? NODE_TRIAL_WHY_AP : NODE_TRIAL_WHY_HOST;
}

/* Between two rounds this node sleeps, and a sleep is a restart: what is in RAM is gone. The other nodes only wait. */
static int sleeps(const node *n)
{
    return n->cfg.deep && !n->cfg.awake_forever;
}

static const char *trial_why_word(int why)
{
    return why == NODE_TRIAL_WHY_AP ? NODE_TRIAL_WHY_AP_WORD : NODE_TRIAL_WHY_HOST_WORD;      /* nothing counted (the owner's own answer) is "the host": the image had not been to it */
}

/* A round failed while the image is on trial: if it is evidence, its window counts once (the first evidence of each window; more rounds of the same window are the same window). Noted whatever trial_windows says: the reason
 * is told however the trial ends. */
static void trial_note(node *n, int code, int step)
{
    uint32_t window;

    if (!n->fw_pending || !trial_evidence(code, step)) {
        return;
    }
    window = n->plat.net_window != NULL ? n->plat.net_window(n->plat.ctx) : ++n->trial_seq;
    if (n->trial_bad == 0u || window != n->trial_window) {
        ++n->trial_bad;
        n->trial_window = window;
    }
    n->trial_why = trial_why_of(step);
}

static void fail_note(node *n)
{
    int code = n->fail_code;

    if (code < 0 || code >= (int)WEAVE_FAILCODE__COUNT) {
        code = WEAVE_FAILCODE_OTHER;
    }
    n->fail_code = WEAVE_FAILCODE_OTHER;
    if (n->fail_n == NODE_FAIL_LOG) {
        memmove(&n->fail_log[0], &n->fail_log[1], (NODE_FAIL_LOG - 1u) * sizeof(n->fail_log[0]));
        --n->fail_n;
    }
    n->fail_log[n->fail_n].code = (uint8_t)code;
    n->fail_log[n->fail_n].step = (uint8_t)(n->fail_step > 0 && n->fail_step < (int)WEAVE_FAILSTEP__COUNT ? n->fail_step : WEAVE_FAILSTEP_UNKNOWN);
    n->fail_log[n->fail_n].raw = (int32_t)n->fail_raw;
    n->fail_step = WEAVE_FAILSTEP_UNKNOWN;
    n->fail_raw = 0;
    n->fail_log[n->fail_n].ms = (uint32_t)(now(n) - n->t_start);
    ++n->fail_n;
    trial_note(n, code, n->fail_log[n->fail_n - 1u].step);
}

/* A round failed while the image is still on trial: when the evidence has shown in enough different windows, restart (planned) so that the bootloader goes back to the old image. */
static void trial_check(node *n)
{
    const uint32_t need = n->cfg.trial_windows;

    if (need == 0u || !n->fw_pending || n->plat.restart == NULL || n->trial_bad < need) {
        return;
    }
    if (n->plat.trial_busy != NULL && n->plat.trial_busy(n->plat.ctx) != 0) {
        return;                              /* the owner is using the device: not under his finger; the next failed round asks again */
    }
    lock_(n);
    logf_(n, NODE_TRIAL_BACK_TAG "%s %u sync windows had the network and this image failed on it", trial_why_word(n->trial_why), (unsigned)n->trial_bad);
    state_save(n);
    unlock_(n);
    node_present_finish(n);
    (void)node_persist_flush(n);             /* the picture must reach the store before the reboot (the old image restores it) */
    n->plat.restart(n->plat.ctx);            /* planned: the trial boot log writes what is left (plat.restart is wrapped by it); does not return on a device */
}

int node_on_trial(node *n)
{
    int v;

    lock_(n);
    v = n->fw_pending;
    unlock_(n);
    return v;
}

#define TRIAL_UNKEPT "the %s accepted this image, but the bootloader could not be told to keep it"

/* The one place that tells the bootloader that the image is good, for the Hub's answer and for the owner's. 0 = it stays. Otherwise the image is on trial as before, and everybody who asks hears that (node_on_trial,
 * node_ota_view.pending_verify, sys.firmware.status): the next restart takes it back. It is told again when the Hub accepts the next announcement. */
static int trial_keep(node *n, const char *who)
{
    const int rc = n->plat.ota_mark_valid(n->plat.ctx);

    lock_(n);
    if (rc == 0) {
        n->fw_pending = 0;                   /* only now "updated" is true */
    } else {
        n->trial_unkept = n->fw_pending;
        logf_(n, "trial: " TRIAL_UNKEPT, who);
    }
    unlock_(n);
    return rc;
}

/* A sleeping node whose image is still on trial after a round: 1 = another round follows in this boot (after a pause), 0 = it may sleep. When the trial has cost trial_awake_s it goes back here, by a planned restart: the
 * sleep would send it back as well, but without a word. What the evidence says decides about the reason only; without any, "the host" is what the image has not been to. */
static int trial_stays_awake(node *n)
{
    const uint32_t awake = (uint32_t)(now(n) - n->trial_t0) / 1000u;
    uint32_t left, pause;

    if (!sleeps(n) || !n->fw_pending || n->plat.ota_mark_valid == NULL || n->plat.restart == NULL) {
        return 0;
    }
    ++n->trial_rounds;
    if (awake >= n->cfg.trial_awake_s || (n->plat.wait_ms == NULL && n->trial_rounds >= NODE_TRIAL_ROUNDS)) {
        lock_(n);
        if (n->trial_unkept) {
            logf_(n, NODE_TRIAL_BACK_TAG "%s " TRIAL_UNKEPT " (%u s)", trial_why_word(NODE_TRIAL_WHY_HOST), "Hub", (unsigned)awake);
        } else {
            logf_(n, NODE_TRIAL_BACK_TAG "%s %u rounds in %u s did not reach the Hub", trial_why_word(n->trial_why), (unsigned)n->trial_rounds, (unsigned)awake);
        }
        state_save(n);
        unlock_(n);
        node_present_finish(n);
        (void)node_persist_flush(n);
        n->plat.restart(n->plat.ctx);        /* does not return on a device */
        return 0;
    }
    left = n->cfg.trial_awake_s - awake;
    pause = n->cfg.backoff_base_s < left ? n->cfg.backoff_base_s : left;
    logf_(n, "trial: %s, staying awake (a sleep would send this image back), again in %u s", n->trial_unkept ? "not kept yet" : "not at the Hub yet", (unsigned)(n->plat.wait_ms != NULL ? pause : 0u));
    if (n->plat.wait_ms != NULL) {
        const uint32_t t0 = now(n);
        while ((uint32_t)(now(n) - t0) < pause * 1000u) {
            n->plat.wait_ms(n->plat.ctx, pause * 1000u - (uint32_t)(now(n) - t0));
        }
    }
    return 1;
}

int node_trial_accept(node *n)
{
    int on_trial;

    lock_(n);
    on_trial = n->fw_pending && n->plat.ota_mark_valid != NULL;
    unlock_(n);
    if (!on_trial) {
        return -1;
    }
    if (trial_keep(n, "owner") != 0) {       /* the bootloader is told the image is good, as the first accepted session would */
        return -2;
    }
    lock_(n);
    logf_(n, "trial: the owner kept the new image (not at the Hub yet)");
    unlock_(n);
    return 0;
}

int node_trial_revert(node *n)
{
    int on_trial;

    lock_(n);
    on_trial = n->fw_pending && n->plat.restart != NULL;
    if (on_trial) {
        logf_(n, NODE_TRIAL_BACK_TAG "%s the owner chose the old image", trial_why_word(n->trial_why));
        state_save(n);
    }
    unlock_(n);
    if (!on_trial) {
        return -1;
    }
    node_present_finish(n);
    (void)node_persist_flush(n);
    n->plat.restart(n->plat.ctx);            /* does not return on a device */
    return 0;
}

/* The last "trial: back why=<word>" of the unacknowledged trial boot log, scanned a page at a time (a line can be cut by a page: the scanner keeps the line it is in). */
int node_trial_back(node *n, char *why, size_t cap, uint32_t *id)
{
    char line[96];
    size_t ll = 0u;
    uint32_t off = 0u;
    int rc, found = 0, first = 1;
    const size_t tag = strlen(NODE_TRIAL_BACK_TAG);

    if (n->plat.trial_read == NULL || why == NULL || cap < 8u) {
        return 0;
    }
    why[0] = '\0';
    lock_(n);
    for (;;) {
        size_t i;

        rc = n->plat.trial_read(n->plat.ctx, off, n->log_text, sizeof(n->log_text), &n->trial);
        if (rc != 1) {
            break;
        }
        if (first) {
            if (id != NULL) {
                *id = n->trial.id;
            }
            first = 0;
        }
        for (i = 0; i < n->trial.len && i < sizeof(n->log_text); ++i) {
            const char c = n->log_text[i];

            if (c == '\n') {
                char *at;

                line[ll] = '\0';
                at = strstr(line, NODE_TRIAL_BACK_TAG);
                if (at != NULL) {
                    size_t k = 0u;

                    at += tag;
                    while (at[k] >= 'a' && at[k] <= 'z' && k < cap - 1u) {
                        why[k] = at[k];
                        ++k;
                    }
                    why[k] = '\0';
                    found = k > 0u;
                }
                ll = 0u;
            } else if (ll < sizeof(line) - 1u) {
                line[ll++] = c;
            }
        }
        if (!n->trial.more || n->trial.next <= off) {
            break;
        }
        off = n->trial.next;
    }
    unlock_(n);
    return rc < 0 ? -1 : (found ? 1 : 0);
}

static void link_down(node *n)
{
    /* 連線沒了就沒有人會再送下一塊：半份 OTA 要在這裡放掉（abort＝關掉平台端開著的寫入）。
     * 2026-11-19 真機：OTA 中途連線被 RESET，ota_active 在下一輪開頭被直接歸零，卻沒有呼叫 ota_abort，
     * 平台（Molt 的 PushUpdate）那邊還開著上一份，之後每次 begin 都被判「忙碌」拒絕，只有重開機才清得掉。 */
    ota_drop(n, 1);
    audio_drop(n);
    n->plat.net_close(n->plat.ctx);
    n->opened = 0;
    n->peer_ok = 0;
    remote_fail_all(n);                      /* 還在等回覆的呼叫：連線沒了，不會有回覆了 */
    if (n->link_up) {
        n->link_up = 0;
        if (n->plat.hub_link != NULL) {
            n->plat.hub_link(n->plat.ctx, 0);
        }
    }
}

/* 連不上（或認證、宣告失敗）：失敗次數加一、指數退避；畫面保留，超過門檻才畫一次離線標記。 */
static void finish_failed_locked(node *n)
{
    link_down(n);
    fail_note(n);
    n->failures = n->failures < 65535u ? n->failures + 1u : 65535u;
    if (n->failures >= n->cfg.offline_after && !n->offline) {
        n->offline = 1;
        present_offline_marker(n);
    }
    n->result.sleep_seconds = backoff_seconds(n);
    n->result.connected = 0;
    state_save(n);
}

static void finish_failed(node *n)
{
    lock_(n);
    finish_failed_locked(n);
    unlock_(n);
    trial_check(n);                          /* outside the lock: a restart that returns (the Linux build, the tests) must not hold it */
}

static int session_start(node *n)
{
    bl_driver_config dc;
    bl_driver_ops ops;
    uint16_t xid = 0;

    memset(&dc, 0, sizeof(dc));
    dc.session.role = BL_ROLE_INITIATOR;
    dc.session.profile = BORROWLINK_PROFILE_MESSAGE;
    dc.session.delivery = BORROWLINK_DELIVERY_RELIABLE;
    dc.session.node_id = n->node_id;
    dc.session.max_rx_payload = NODE_MY_MAX_RX;
    if (n->plat.transport_max_frame != NULL) {              /* BLE：MTU 小，兩邊都照小 frame 切 */
        uint16_t cap = n->plat.transport_max_frame(n->plat.ctx);
        const uint16_t fits = (uint16_t)(sizeof(n->in) - BORROWLINK_BINDING_HEADER_SIZE - BORROWLINK_FRAME_HEADER_SIZE);     /* one whole record in one net_recv */

        if (cap > fits) {
            cap = fits;
        }
        if (cap != 0u && cap < dc.session.max_rx_payload) {
            dc.session.max_rx_payload = cap < 15u ? 15u : cap;   /* tx 暫存至少要裝下 HELLO（15＋3） */
        }
    }
    dc.session.max_message_size = NODE_RPC_MAX + 4096u;     /* 比緩衝大：太大的請求由 overflow 旗標回錯誤，不是 RESET */
    dc.session.handshake_timeout_ms = 5000u;
    dc.tx_buf = n->tx; dc.tx_buf_size = sizeof(n->tx);
    if (dc.session.max_rx_payload < NODE_MY_MAX_RX &&                        /* tx 跟著切小：tx_buf 照大的配，只用小的 */
        (size_t)dc.session.max_rx_payload + 3u < dc.tx_buf_size) {
        dc.tx_buf_size = (size_t)dc.session.max_rx_payload + 3u;
    }
    dc.wire_buf = n->wire; dc.wire_buf_size = sizeof(n->wire);
    dc.rx_buf = n->rx; dc.rx_buf_size = sizeof(n->rx);
    memset(&ops, 0, sizeof(ops));
    ops.send = hook_send;
    ops.on_open = hook_open;
    ops.on_msg = hook_msg;
    ops.on_end = hook_end;
    n->opened = 0; n->finished = 0; n->deliver_ready = 0; n->in_len = n->in_off = 0u;
    n->peer_ok = n->cfg.key == NULL;         /* a node with a key serves nobody until do_auth has seen the Hub's proof */
    n->auth_chal_ready = 0; n->cur_len = 0u;
    if (bl_driver_init(&n->drv, &dc, &ops, n) != BL_OK || bl_msg_client_init(&n->client, n->pending, NODE_MSG_WINDOW) != BL_OK) {
        return -1;
    }
    if (n->plat.random(n->plat.ctx, &xid, sizeof(xid)) != 0) {
        return -1;
    }
    if (xid == 0u) {
        xid = 1u;
    }
    if (bl_driver_start(&n->drv, xid, now(n)) != BL_OK) {
        return -1;
    }
    return wait_until(n, is_open, 5000) == 0 ? 0 : -1;
}

static int holding(node *n)
{
    return n->hold_until != 0u && (int32_t)(n->hold_until - now(n)) > 0;
}

/* 螢幕亮著就不收尾這一輪（cfg.battery_mode，owner 裁示 R10）：連線與 app 一直開著（觸控、畫面、RPC 照常流動），不深睡；
 * 螢幕一滅（閒置到時或 off）才收尾，之後照常睡。和供電來源無關：USB 的 SOF 會因主機自動 suspend 而時有時無，
 * 「有沒有 USB」不能決定螢幕亮著時睡不睡（2026-11-21 真機：插著 USB 也每輪重連、畫面不動）。
 * 電池與 USB 的差別只剩閒置永不（0）在電池上封頂（node_idle_effective_s）。 */
static int screen_hold_active(const node *n)
{
    return n->cfg.battery_mode && sleeps(n) && n->plat.screen_is_on != NULL &&
           n->plat.screen_is_on(n->plat.ctx);
}

/* 會睡的螢幕：這一輪還會繼續醒著（sleep.hold 生效中、不是 OTA 中）、而且有新畫面還沒上屏，就不要等到收尾才刷——
 * Hub 換頁時（按鍵）會對會睡的節點送 hold，連線會再開幾十秒，收尾要等到那之後，電子紙的整頁刷新（約 20 秒）才開始，
 * 使用者就等了「hold＋刷新」那麼久（2026-11-23 真機：按鍵後將近一分鐘才換頁）。
 * 條件不認得任何板子：只看 hold、有沒有新畫面、請求有沒有停下來（見 present_settle_ms）。螢幕亮著的 hold 另有 screen_hold_active 那一條路。
 * 沒有 hold 的一般醒來不經過這裡：照舊在收尾時刷（show 回覆之後 linger 一下就收尾，不會多等）。
 * 不睡的節點（awake_forever）沒有收尾，畫面只能從這裡上屏；自己發光的螢幕刷新不花時間，不必等請求停下來（Hub 一直送的動態畫面才看得到）。 */
static int early_present_due(node *n)
{
    if (!n->fb_dirty || n->ota_active || !(n->cfg.awake_forever || holding(n))) {
        return 0;
    }
    return (n->cfg.awake_forever && n->cfg.board->emissive) || (uint32_t)(now(n) - n->deliver_t) >= n->cfg.present_settle_ms;
}

/* 收尾的等待（答覆之後的 linger、沒人理的 wait）從這個時間起算：螢幕剛滅的那一刻比答覆或醒來的時間新就以它為準，
 * 讓 app 在螢幕滅了之後還有一段時間回最後的 hint／畫面。 */
static uint32_t round_ref(const node *n, uint32_t base)
{
    return (n->hold_t != 0u && (int32_t)(n->hold_t - base) > 0) ? n->hold_t : base;
}

static int link_finished(const node *n) { return n->finished; }

/* 把還在途中的 ACK 收完，關掉我們這個方向並等 Hub 也關（最多各 1 秒），然後放掉 TCP。 */
static void close_session(node *n)
{
    (void)wait_until(n, none_pending, 1000);
    if (!n->finished) {
        (void)bl_driver_close(&n->drv);
        (void)wait_until(n, link_finished, 1000);
    }
    link_down(n);
}

static uint32_t clamp_sleep(node *n, uint32_t want)
{
    uint32_t awake = since(n, n->t_start) / 1000u;
    uint32_t s = want > awake ? want - awake : 1u;
    uint32_t floor_s = want < n->cfg.min_sleep_s ? want : n->cfg.min_sleep_s;

    return s < floor_s ? floor_s : s;
}

/* The callbacks every round uses without asking whether they are there (node_core.h names them): a platform that lacks one is refused at the start and does not crash in its first round. */
static int platform_complete(const node_board *b, const node_platform *p)
{
    return p->net_connect != NULL && p->net_send != NULL && p->net_recv != NULL && p->net_close != NULL && p->now_ms != NULL && p->random != NULL && p->store_get != NULL && p->store_put != NULL &&
           p->wake_reason != NULL && p->deep_sleep != NULL && (!has_screen(b) || p->display_present != NULL || p->display_present_ex != NULL || (b->emissive && p->display_rows != NULL));
}

int node_init(node *n, const node_config *cfg, const node_platform *plat, uint8_t *fb, size_t fb_size)
{
    unsigned i, topic = WEAVE_TOPIC_DATA_FIRST;
    size_t px;
    int rows = 0;

    if (n == NULL || cfg == NULL || plat == NULL || cfg->board == NULL || cfg->name == NULL || cfg->board->ncaps > NODE_MAX_CAPS || !platform_complete(cfg->board, plat)) {
        return -1;
    }
    px = has_screen(cfg->board) ? (size_t)cfg->board->scene.width * (size_t)cfg->board->scene.height : 0u;
    if (has_screen(cfg->board) && (fb == NULL || px == 0u)) {
        return -1;
    }
    if (fb_size < px || (has_screen(cfg->board) && plat->display_present == NULL && plat->display_present_ex == NULL)) {      /* no room for the picture: it goes to the panel in pieces, if the platform can take them */
        rows = (int)((fb_size < px ? fb_size : px) / (size_t)cfg->board->scene.width);
        if (!cfg->board->emissive || plat->display_rows == NULL || rows == 0) {
            return -1;
        }
    } else if (px > NODE_FB_MAX) {
        return -1;
    }
    memset(n, 0, sizeof(*n));
    n->cfg = *cfg;
    n->plat = *plat;
    n->fb = fb;
    n->fb_size = px;
    n->fb_spare = rows == 0 ? fb_size - px : 0u;
    n->band_rows = rows;
    persist_setup(n);
    n->node_id = node_id_for_name(cfg->name);
    n->ghost_ok = has_screen(cfg->board) && !cfg->board->emissive && cfg->board->ghost_hard != 0u &&
                  node_ghost_init(&n->ghost, cfg->board->scene.width, cfg->board->scene.height) == 0;   /* 帳本放不下的螢幕當作不支援局部 */
    tcal_load(n);
    for (i = 0; i < cfg->board->ncaps; ++i) {
        n->topic_base[i] = (uint16_t)topic;
        topic += cfg->board->caps[i].ndata;
    }
    {   /* 開機時印一行：從遠端 log 一眼看出 OTA 有沒有生效、有沒有被回滾 */
        char slot[24], image[40];
        int pending, rejected;

        fw_identity(n, slot, sizeof(slot), &pending, image, sizeof(image), &rejected);
        n->trial_bad = 0u;                         /* a trial image counts the windows that showed evidence from this boot */
        n->trial_window = 0u;
        n->trial_seq = 0u;
        n->trial_t0 = now(n);
        n->trial_rounds = 0u;
        n->trial_unkept = 0;
        n->trial_why = NODE_TRIAL_WHY_NONE;
        n->fail_n = 0u;
        n->fail_code = WEAVE_FAILCODE_OTHER;
        n->fail_step = WEAVE_FAILSTEP_UNKNOWN;
        n->fail_raw = 0;
        n->fw_pending = pending != 0;              /* until ota_mark_valid: the update is not confirmed (node_ota_view.pending_verify) */
        logf_(n, "firmware: fw_version=%s slot=%s image=%s pending_verify=%d previous_update_rejected=%d",
              cfg->fw_version != NULL ? cfg->fw_version : "unknown", slot, image, pending, rejected);
    }
    return 0;
}

static int node_cycle_once(node *n)
{
    uint8_t rnd[8];
    int reason;
    size_t mlen;
    int mrc;

    if (n->plat.net_gate != NULL && n->plat.net_gate(n->plat.ctx, NODE_GATE_WAIT_MS) == 0) {
        return 0;                            /* the platform's link is off on purpose: there is no round (nothing is started, nothing is counted); the caller asks again */
    }
    lock_(n);                                /* 一輪開頭：重設結果與狀態、從存檔還原畫面（和 node_local_call 共用這些） */
    memset(&n->result, 0, sizeof(n->result));
    n->answered = 0; n->answer_t = 0u; n->answer_sleep_s = 0u; n->fb_dirty = 0; n->refresh_req = NODE_REFRESH_AUTO; n->hold_until = 0u; n->hint_set = 0; n->hub_settled = 0;
    ota_drop(n, 1);                             /* 上一輪若在 OTA 中途結束，平台端那份先收掉再歸零旗標 */
    n->ota_active = 0; n->ota_restart = 0; n->ota_finished = 0; n->ota_rescue = 0; n->wired_again = 0; n->hold_t = 0u;
    n->t_start = now(n);
    reason = n->plat.wake_reason(n->plat.ctx);
    if (n->checkin_pending) {
        reason = NODE_WAKE_TIMER;                /* 有線待命時間到了自己醒來的：和深睡的定時醒來是同一件事 */
        n->checkin_pending = 0;
    }
    n->result.wake_reason = reason;
    state_load(n);
    if (!n->fb_live) {
        fb_restore(n);                       /* 新開機：從存檔還原（沒存檔就是空白色）；同一次開機的下一輪沿用 RAM 裡的，它就是面板上的畫面 */
        n->fb_live = 1;
    }
    if (n->plat.random(n->plat.ctx, rnd, sizeof(rnd)) != 0) {
        unlock_(n);
        return -1;
    }
    hex_of(rnd, 8, n->boot_id);
    memcpy(n->result.boot_id, n->boot_id, sizeof(n->boot_id));
    unlock_(n);

    if (n->plat.net_connect(n->plat.ctx) != 0) {
        n->fail_code = n->plat.net_fail != NULL ? n->plat.net_fail(n->plat.ctx) : WEAVE_FAILCODE_OTHER;
        if (n->plat.net_fail_detail != NULL) {
            int step = WEAVE_FAILSTEP_UNKNOWN, raw = 0;

            if (n->plat.net_fail_detail(n->plat.ctx, &step, &raw) == 0) {
                n->fail_step = step;
                n->fail_raw = raw;
            }
        }
        logf_(n, "cycle: cannot reach the hub (failure %u)", (unsigned)(n->failures + 1u));
        finish_failed(n);
        goto sleep_now;
    }
    if (session_start(n) != 0) {
        n->fail_code = WEAVE_FAILCODE_SESSION;
        n->fail_step = WEAVE_FAILSTEP_SESSION;
        logf_(n, "cycle: BorrowLink session did not open");
        finish_failed(n);
        goto sleep_now;
    }
    if (n->cfg.key != NULL && do_auth(n) != 0) {
        n->fail_code = WEAVE_FAILCODE_HUB_AUTH;
        n->fail_step = WEAVE_FAILSTEP_AUTH;
        finish_failed(n);
        goto sleep_now;
    }
    lock_(n);                                /* manifest 建在共用的 n->out：建好與送出在同一把鎖內，等 ACK 才放掉 */
    mlen = build_manifest(n, n->out, sizeof(n->out));
    mrc = mlen == 0u ? -1 : publish_begin(n, WEAVE_TOPIC_MANIFEST, n->out, mlen);
    unlock_(n);
    if (mrc != 0 || publish_finish(n, 5000) != 0) {
        n->fail_code = WEAVE_FAILCODE_HUB_NAK;
        n->fail_step = WEAVE_FAILSTEP_ANNOUNCE;
        logf_(n, "cycle: manifest was not accepted");
        finish_failed(n);
        goto sleep_now;
    }
    n->result.connected = 1;
    n->link_up = 1;
    if (n->plat.hub_link != NULL) {
        n->plat.hub_link(n->plat.ctx, 1);      /* 宣告被接受：向 Hub 借能力的請求從現在起送得出去 */
    }
    if (n->plat.ota_mark_valid != NULL) {
        (void)trial_keep(n, "Hub");            /* 新版第一次連上並宣告成功：取消 bootloader 回滾；沒寫成就照舊算試用中（Hub 問 sys.firmware.status 看得到 pending） */
    }
    lock_(n);
    if (sleeps(n) && publish_woke(n, reason) != 0) {   /* failures／offline 是「連上之前」的值 */
        n->fail_code = WEAVE_FAILCODE_LINK_LOST;
        n->fail_step = WEAVE_FAILSTEP_LINK;
        unlock_(n);
        finish_failed(n);
        goto sleep_now;
    }
    n->failures = 0u;                        /* 連上了 */
    n->rounds_ok = n->rounds_ok + 1u;
    if (publish_sensors(n) != 0 ||
        (reason == NODE_WAKE_BUTTON && publish_wake_button(n))) {
        n->fail_code = WEAVE_FAILCODE_LINK_LOST;
        n->fail_step = WEAVE_FAILSTEP_LINK;
        unlock_(n);
        finish_failed(n);
        goto sleep_now;
    }
    n->t_wake = now(n);
    unlock_(n);

    /* ---- 等 app：show 或 hint 到了就答覆、睡；awake_forever 則一直服務到連線結束 */
    for (;;) {
        uint32_t t;
        int hold;
        int pr, b;

        if (n->deliver_ready && handle_deliver(n) != 0) {
            break;
        }
        hold = screen_hold_active(n);
        lock_(n);
        if (hold && n->fb_dirty) {
            present_full(n);                     /* 連線一直開著：app 的畫面立刻上屏，不等收尾（收尾之後螢幕早就滅了） */
            n->fb_dirty = 0;
            n->refresh_req = NODE_REFRESH_AUTO;
            unlock_(n);
        } else if (early_present_due(n)) {
            /* 和收尾時同一套決策（和存檔比、沒變不刷、refresh 參數、局部或整頁）。這一刷會阻塞主迴圈到面板刷完：
             * 阻塞中到的 show 留在接收緩衝，回來後處理、再等一輪 settle，所以連續的 show 只會刷最後一張；
             * 阻塞中的按鍵由平台在等面板的時候繼續取樣、事件排隊（板子層的事，見 board_keys.cpp 的 keys_sample）。 */
            present_cycle(n);
            n->fb_dirty = 0;
            n->refresh_req = NODE_REFRESH_AUTO;
            n->offline = 0;                      /* 離線標記跟著這次刷新擦掉了（present_cycle 把它的外框併進去） */
            unlock_(n);
        } else {
            unlock_(n);
        }
        /* 時間一定要在 handle_deliver 之後才讀：begin 會把 ota_last 設成「現在」，若 t 是更早讀的，
         * (t - ota_last) 在無號數下會繞成超大值，馬上被當成 OTA 閒置逾時而丟掉（2026-11-17 真機 begin 後 2ms
         * 就逾時；主機測試 test_ota_downloads_verifies_and_reboots 偶發失敗同一個原因）。 */
        t = now(n);
        if (n->answered && n->answer_t == 0u) {
            n->answer_t = t != 0u ? t : 1u;
        }
        if (n->ota_restart) {
            break;
        }
        if (!n->cfg.awake_forever && !holding(n)) {
            if (n->ota_active) {
                if ((int32_t)(t - n->ota_last) >= (int32_t)n->cfg.ota_idle_ms) {   /* 有號差：容許 ota_last 比 t 新 */
                    /* 2026-11-17 真機抓到一次 begin 後 2ms 就進這裡（壞包首 chunk 回 ota_not_started）：
                     * 照程式邏輯不該發生（槽才剛開、沒重開機、沒新週期），先把當下數值印出來，
                     * 下次重現時直接看是 last 陳舊、t 跳變還是 idle_ms 不對。 */
                    logf_(n, "ota: idle timeout, keeping current firmware (t=%lu last=%lu idle_ms=%lu active=%d)",
                           (unsigned long)t, (unsigned long)n->ota_last, (unsigned long)n->cfg.ota_idle_ms,
                           n->ota_active ? 1 : 0);
                    ota_drop(n, 1);
                    if (!n->answered) {
                        n->answered = 1;
                        n->answer_t = t != 0u ? t : 1u;
                    }
                }
            } else if (hold) {
                n->hold_t = t != 0u ? t : 1u;    /* 螢幕亮著：不收尾，等它滅 */
            } else if (n->answered && (t - round_ref(n, n->answer_t)) >= n->cfg.linger_ms) {
                break;
            } else if (!n->answered && (t - round_ref(n, n->t_wake)) >= n->cfg.wait_ms) {
                break;
            }
        }
        /* 按鈕與觸控是「盡力而為」的事件：OTA 收韌體時不輪詢它們。每個事件要送出一則訊息（BLE 上是兩個 frame、
         * 各占一次 indication 的來回），觸控抖動時主迴圈被自己的送出佇列拖慢，每圈只收得下一個 frame，
         * Hub 一塊 8 個 frame 外加 app 的 show 就塞爆節點的接收佇列、掉 frame、seq 斷號、節點 RESET（2026-11-19 真機：
         * 兩次都死在第 4 塊）。OTA 結束後再輪詢，事件不會丟（平台那邊保留）。 */
        if (!n->ota_active && n->plat.poll_key != NULL) {
            int key = 0;

            if (n->plat.poll_key(n->plat.ctx, &key, &b) != 0) {
                lock_(n);
                (void)publish_button_at(n, key, b);
                unlock_(n);
            }
        } else if (!n->ota_active && n->plat.poll_button != NULL && (b = n->plat.poll_button(n->plat.ctx)) != 0) {
            lock_(n);
            (void)publish_button(n, b);
            unlock_(n);
        }
        if (!n->ota_active && n->plat.poll_touch != NULL) {
            int kind = 0, x = 0, y = 0;
            if (n->plat.poll_touch(n->plat.ctx, &kind, &x, &y) != 0 && kind != 0) {
                lock_(n);
                (void)publish_touch(n, kind, x, y);
                unlock_(n);
            }
        }
        if (!n->ota_active && n->rec_active) {
            /* 串流錄音中：到期自動停＋發布 ended，每秒發布一次 level（和觸控同一條理由：OTA 收韌體時不做）。 */
            lock_(n);
            rec_tick(n);
            unlock_(n);
        }
        if (!n->ota_active && n->spk_active) {       /* 串流播音中：沒有下一塊了就是播完（ended＝done） */
            lock_(n);
            spk_tick(n);
            unlock_(n);
        }
        if (!n->ota_active) {
            remote_flush(n);                     /* 裝置上的 app 排著的呼叫與訂閱（OTA 收韌體時不送：和按鍵、觸控同一個理由） */
        }
        if (n->plat.screen_poll != NULL) {
            int on = 0, why = 0;
            if (n->plat.screen_poll(n->plat.ctx, &on, &why) != 0) {
                lock_(n);
                (void)publish_screen_state(n, on, why);
                unlock_(n);
            }
        }
        pr = pump(n, 50);
        (void)bl_driver_tick(&n->drv, now(n));
        if (pr == -1 || n->finished) {
            n->finished = 1;
            break;
        }
    }

    if (n->ota_restart) {
        int go = 1;

        close_session(n);
        lock_(n);
        state_save(n);
        unlock_(n);
        node_present_finish(n);
        (void)node_persist_flush(n);             /* the picture must reach the store before the reboot (the new firmware restores it) */
        n->result.connected = 1;
        n->result.sleep_seconds = 1u;
        if (n->ota_rescue) {
            n->ota_rescue = 0;
            /* 救援：回覆早就送出了，現在才切開機分區；沒切成就不重開機（重開只會回到同一個映像），留 log 讓 weave device log 看得到 */
            if (n->plat.ota_boot_factory == NULL || n->plat.ota_boot_factory(n->plat.ctx) != 0) {
                logf_(n, "rescue: could not point the boot partition at factory, staying on this image");
                go = 0;
            }
        }
        if (go && n->plat.restart != NULL) {
            n->plat.restart(n->plat.ctx);       /* 裝置上不返回；Linux 版返回後照 sleep_now 走 */
        }
        goto sleep_now;
    }
    if (n->cfg.awake_forever) {
        link_down(n);
        lock_(n);
        if (n->fb_dirty) {                       /* 連線在請求停下來之前就斷了：已經回 ok 的畫面還是要上屏，下一輪從頭開始就沒有它了 */
            present_cycle(n);
            n->fb_dirty = 0;
            n->offline = 0;
        }
        unlock_(n);
        n->result.answered = n->answered;
        return 0;
    }
    if (!n->answered && !n->finished) {          /* 沒人理我 */
        n->missed = n->missed < 65535u ? n->missed + 1u : 65535u;
        n->result.sleep_seconds = n->last_interval;
        close_session(n);
    } else if (!n->answered) {                  /* 連線中途斷了、還沒有人答覆 */
        n->fail_code = WEAVE_FAILCODE_LINK_LOST;
        n->fail_step = WEAVE_FAILSTEP_LINK;
        finish_failed(n);
        goto sleep_now;
    } else {
        uint32_t want = n->answer_sleep_s != 0u ? n->answer_sleep_s : n->cfg.default_interval_s;

        n->result.answered = 1;
        n->missed = 0u;
        n->last_interval = want;
        n->result.sleep_seconds = want;
        close_session(n);
        lock_(n);
        present_cycle(n);                        /* 新場景：和存檔比，沒變就不刷新；回來了但畫面沒變而面板上有離線標記：把它擦掉 */
        n->offline = 0;
        n->result.sleep_seconds = clamp_sleep(n, want);
        unlock_(n);
    }
    lock_(n);
    n->result.connected = 1;
    state_save(n);
    unlock_(n);

sleep_now:
    n->result.missed = n->missed;
    n->result.failures = n->failures;
    n->result.offline = n->offline;
    /* 有線待命（A）：USB 接著就不要深睡——深睡時原生 USB 消失，host 無從喚醒。
     * 改在這裡等序列魔術字／按鈕；USB 離開才照原本的間隔深睡。 */
    if (sleeps(n) && n->plat.wired_present != NULL && n->plat.wired_wait != NULL &&
        n->plat.wired_present(n->plat.ctx)) {
        logf_(n, "wired standby: usb present, not deep sleeping");
        /* SOF 暫時消失（最常見：host 把閒置序列埠 suspend）不要立刻深睡，否則桌上插著線
         * 也會掉線，還得按鍵才回得來。給 5 分鐘寬限：一直沒回來才睡（無電池時真拔線反正斷電）。 */
        uint32_t absent_since = 0;
        int absent = 0;
        const uint32_t standby_start = now(n);
        const uint32_t due_s = standby_due_s(n);
        for (;;) {
            int r = n->plat.wired_wait(n->plat.ctx, 250);
            if (r == 1) {
                if (absent) {
                    logf_(n, "wired standby: usb is back after %lu ms", (unsigned long)(now(n) - absent_since));
                }
                n->wired_again = 1;
                return 0;
            }
            if (due_s != 0u && (uint64_t)(uint32_t)(now(n) - standby_start) >= (uint64_t)due_s * 1000u) {
                /* 定時 check-in：連上 Hub、宣告，讓 Hub 有機會推 OTA 和新畫面，做完回到待命（失敗的話下一次等得更久） */
                logf_(n, "wired standby: check-in due after %lu s", (unsigned long)due_s);
                n->wired_again = 1;
                n->checkin_pending = 1;
                return 0;
            }
            if (r < 0 || !n->plat.wired_present(n->plat.ctx)) {
                /* 寬限用實際經過的時間算，不是數 wired_wait 被呼叫幾次：平台的 wired_wait 一旦在 USB 消失時
                 * 立刻回 -1（不等滿 timeout），計次的寬限會在幾毫秒內耗盡（2026-11-19 真機：關螢幕後板子深睡，
                 * 5 分鐘寬限形同虛設）。 */
                if (!absent) {
                    absent = 1;
                    absent_since = now(n);
                    logf_(n, "wired standby: usb absent, waiting up to 300 s before deep sleep");
                }
                if ((uint32_t)(now(n) - absent_since) >= 300u * 1000u) {
                    break;
                }
                continue;
            }
            if (absent) {
                logf_(n, "wired standby: usb is back after %lu ms", (unsigned long)(now(n) - absent_since));
                absent = 0;
            }
        }
        logf_(n, "wired standby: usb gone, deep sleeping");
    }
    /* 螢幕待命：這一輪結束了（連線中途斷了、連不上），但螢幕還亮著——使用者正看著，不能就這樣深睡把螢幕關掉（USB 的 SOF 掉了也一樣）。
     * 留在這裡等：觸控、按鈕、新的 BLE link 叫醒就再跑一輪；定時 check-in 到了也自己再跑一輪（重連；失敗照退避，不緊密迴圈）；
     * 螢幕滅了（閒置到時，平台在 wired_wait 裡顧）才睡。 */
    if (sleeps(n) && n->plat.wired_wait != NULL && screen_hold_active(n)) {
        const uint32_t standby_start = now(n);
        const uint32_t due_s = standby_due_s(n);

        logf_(n, "screen standby: on battery with the screen on, not deep sleeping");
        (void)node_persist_flush(n);         /* waiting for the next touch: the idle moment to bring the store up to date */
        while (screen_hold_active(n)) {
            if (n->plat.wired_wait(n->plat.ctx, 250) == 1) {
                n->wired_again = 1;
                return 0;
            }
            if (due_s != 0u && (uint64_t)(uint32_t)(now(n) - standby_start) >= (uint64_t)due_s * 1000u) {
                logf_(n, "screen standby: check-in due after %lu s", (unsigned long)due_s);
                n->wired_again = 1;
                n->checkin_pending = 1;
                return 0;
            }
        }
        logf_(n, "screen standby: screen is off, deep sleeping");
    }
    if (trial_stays_awake(n)) {
        n->wired_again = 1;
        return 0;
    }
    node_present_finish(n);
    (void)node_persist_flush(n);             /* RAM does not survive a deep sleep: the picture and its ledger go to the store first */
    n->plat.deep_sleep(n->plat.ctx, n->result.sleep_seconds);
    if (sleeps(n)) {
        lock_(n);
        n->fb_live = 0;                      /* 裝置上不會返回；主機版返回就是「睡過一覺」：下一輪照新開機從存檔還原。不睡的節點只是等了一下，RAM 裡的還是面板上的畫面 */
        unlock_(n);
    }
    return 0;
}

int node_run_cycle(node *n)
{
    int rc = 0;

    for (;;) {
        rc = node_cycle_once(n);
        if (rc != 0 || !n->wired_again) {
            return rc;
        }
        n->wired_again = 0;                     /* 有線喚醒：在同一次開機裡再跑一輪完整循環 */
    }
}

/* ------------------------------------------------------------ 本機入口（node_local_call／node_local_sample） */

/* 攔截到的回覆 {id, ok, result|error} → 呼叫端要的 result map（失敗時 {ok=false, error=text}）。在 buf 原地改寫。 */
static int local_reply_to_result(uint8_t *buf, size_t len, size_t cap, size_t *out_len)
{
    ncbor_r r;
    uint64_t pairs, i;
    int ok = 0;
    size_t res_off = 0u, res_len = 0u;
    char err[128];

    err[0] = '\0';
    ncbor_r_init(&r, buf, len);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;

        if (ncbor_r_text(&r, &k, &kl) != 0) { return -1; }
        if (ncbor_text_is(k, kl, "ok")) {
            if (ncbor_r_bool(&r, &ok) != 0) { return -1; }
        } else if (ncbor_text_is(k, kl, "result")) {
            res_off = r.pos;
            if (ncbor_r_skip(&r) != 0) { return -1; }
            res_len = r.pos - res_off;
        } else if (ncbor_text_is(k, kl, "error")) {
            const char *v;
            size_t vl;

            if (ncbor_r_text(&r, &v, &vl) != 0) { return -1; }
            copy_trunc(err, sizeof(err), v, vl);
        } else if (ncbor_r_skip(&r) != 0) {
            return -1;
        }
    }
    if (ok && res_len != 0u) {
        memmove(buf, buf + res_off, res_len);
        *out_len = res_len;
        return 0;
    }
    {
        ncbor_w w;

        ncbor_w_init(&w, buf, cap);
        ncbor_w_map(&w, 2);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 0);
        ncbor_w_text(&w, "error");
        ncbor_w_text(&w, err[0] != '\0' ? err : "internal: no result");
        if (w.overflow) {
            return -1;
        }
        *out_len = w.len;
    }
    return 0;
}

/* 本機畫好的畫面（draw_ms＝畫好的時間）交給面板；不等面板的時候，面板還在動就先留著。 */
static void local_hand(node *n)
{
    n->handing = n->present_nowait && n->plat.display_settle != NULL;
    if (n->handing && panel_settle(n, 0)) {  /* the panel still moves: the picture stays in the framebuffer and a newer one may replace it; nobody waits */
        n->handing = 0;
        n->fb_dirty = 0;
        n->due_req = refresh_stronger(n->due_req, n->refresh_req);
        n->refresh_req = NODE_REFRESH_AUTO;
        n->present_due = 1;
        return;
    }
    if (!n->state_valid) {
        state_load(n);                       /* 之後要 state_save：不能把沒讀過的零值寫回去 */
    }
    present_cycle(n);
    n->handing = 0;
    n->fb_dirty = 0;
    n->refresh_req = NODE_REFRESH_AUTO;
    n->offline = 0;
    state_save(n);
}

/* 畫面剛在本機改了（持鎖）：當場上屏（照 node_refresh_decide 決定整頁或局部），不等一輪結束。沒改就什麼都不做。 */
static void local_present(node *n)
{
    if (!n->fb_dirty) {
        return;
    }
    n->mark = n->mark_next;
    n->draw_ms = now(n);                     /* 畫面剛畫進 framebuffer：之後是比對、存檔、刷新（量測互動延遲用） */
    local_hand(n);
}

void node_present_nowait(node *n, int on)
{
    if (n->present_nowait == (on != 0)) {
        return;                              /* only the task that shows local pictures sets it: no lock to look */
    }
    lock_(n);
    n->present_nowait = on != 0;
    unlock_(n);
}

void node_show_mark(node *n, uint32_t mark) { n->mark_next = mark; }     /* the task that shows local pictures sets it and shows: no lock */

int node_shown_at(node *n, uint32_t t, uint32_t *mark)
{
    unsigned i;

    lock_(n);
    (void)panel_settle(n, 0);                            /* a refresh that ended meanwhile is on the list */
    i = n->lit_n;
    while (i > 0u && (int32_t)(n->lit[i - 1u].t - t) > 0) {
        --i;
    }
    *mark = i > 0u ? n->lit[i - 1u].mark : 0u;
    i = n->lit_n;
    unlock_(n);
    return i > 0u ? 0 : -1;
}

int node_panel_moving(node *n)
{
    int r;

    if (!n->panel_open) {
        return 0;
    }
    lock_(n);
    r = panel_settle(n, 0);
    unlock_(n);
    return r;
}

int node_present_due(node *n) { return n->present_due; }     /* a hint read without the lock: only the task that shows local pictures sets it */

void node_present_due_now(node *n)
{
    lock_(n);
    if (n->present_due && !panel_settle(n, 0)) {
        due_take(n);
        local_hand(n);                                        /* draw_ms is still when it was drawn: the time it waited shows */
    }
    unlock_(n);
}

void node_present_finish(node *n)
{
    lock_(n);
    if (n->present_due) {
        present_waiting(n);
    }
    (void)panel_settle(n, 1);
    unlock_(n);
}

int node_local_call(node *n, const char *cap_id, const char *method, const uint8_t *args, size_t args_len,
                    uint8_t *out, size_t out_cap, size_t *out_len)
{
    static const uint8_t EMPTY_MAP[] = {0xA0};
    rpc_req q;
    int rc;
    int bad;

    if (out_len != NULL) {
        *out_len = 0u;
    }
    if (n == NULL || n->cfg.board == NULL || cap_id == NULL || method == NULL || out == NULL || out_len == NULL ||
        strlen(cap_id) >= sizeof(q.cap) || strlen(method) >= sizeof(q.method)) {
        return -1;
    }
    if (args == NULL || args_len == 0u) {
        args = EMPTY_MAP;
        args_len = sizeof(EMPTY_MAP);
    }
    memset(&q, 0, sizeof(q));
    q.id = 0u;
    copy_trunc(q.cap, sizeof(q.cap), cap_id, strlen(cap_id));
    copy_trunc(q.method, sizeof(q.method), method, strlen(method));
    q.args = args;
    q.args_len = args_len;

    lock_(n);
    if (!n->fb_live) {
        fb_restore(n);                       /* 和一輪開頭一樣：新開機先把面板上的畫面還原回 framebuffer（比對與局部刷新要靠它） */
        n->fb_live = 1;
    }
    n->call_origin = NODE_ORIGIN_LOCAL;
    n->cap_buf = out;
    n->cap_cap = out_cap;
    n->cap_len = 0u;
    n->cap_overflow = 0;
    rc = dispatch_req(n, &q);
    bad = rc != 0 || n->cap_overflow || n->cap_len == 0u;
    n->cap_buf = NULL;
    n->call_origin = NODE_ORIGIN_REMOTE;
    local_present(n);
    if (!bad) {
        bad = local_reply_to_result(out, n->cap_len, out_cap, out_len) != 0;
    }
    unlock_(n);
    return bad ? -1 : 0;
}

int node_local_paint(node *n, void (*paint)(void *ctx, uint8_t *fb, int w, int h), void *ctx)
{
    if (n == NULL || n->fb == NULL || paint == NULL) {
        return -1;
    }
    lock_(n);
    if (!n->fb_live) {
        fb_restore(n);
        n->fb_live = 1;
    }
    paint(ctx, n->fb, n->cfg.board->scene.width, n->cfg.board->scene.height);
    n->fb_dirty = 1;
    local_present(n);
    unlock_(n);
    return 0;
}

int node_request_rescue(node *n)
{
    int rc;

    if (n == NULL || n->plat.ota_boot_factory == NULL) {
        return -1;
    }
    lock_(n);
    ota_drop(n, 0);
    logf_(n, "rescue: requested on the device, rebooting into the factory image");
    unlock_(n);
    node_present_finish(n);
    (void)node_persist_flush(n);
    rc = n->plat.ota_boot_factory(n->plat.ctx);
    if (rc != 0) {
        lock_(n);
        logf_(n, "rescue: could not point the boot partition at factory, staying on this image");
        unlock_(n);
        return -1;
    }
    if (n->plat.restart != NULL) {
        n->plat.restart(n->plat.ctx);           /* 裝置上不返回 */
    }
    return 0;
}

int node_hub_settled(node *n)
{
    int v;

    lock_(n);
    v = n->hub_settled;
    unlock_(n);
    return v;
}

uint32_t node_rounds_ok(node *n)
{
    uint32_t v;

    lock_(n);
    v = n->rounds_ok;
    unlock_(n);
    return v;
}

void node_hub_settled_clear(node *n)
{
    lock_(n);
    n->hub_settled = 0;
    unlock_(n);
}

int node_local_sample(node *n)
{
    int rc;

    if (n == NULL || n->plat.on_publish == NULL) {
        return -1;
    }
    lock_(n);
    rc = sample_sensors(n, 0);
    unlock_(n);
    return rc;
}
