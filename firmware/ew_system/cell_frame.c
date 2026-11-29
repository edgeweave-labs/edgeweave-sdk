#include "cell_frame.h"

#include <string.h>

static uint8_t checksum(const uint8_t h[4])
{
    const unsigned s = (unsigned)h[0] + h[1] + h[2];
    return (uint8_t)(((s >> 8) ^ s ^ 0x03u) & 0xFFu);
}

size_t ew_cell_frame_put(uint8_t *out, size_t cap, int type, uint8_t seq, const uint8_t *payload, size_t n)
{
    const size_t total = EW_CELL_FRAME_HEADER + n;

    if (total > EW_CELL_FRAME_MAX || total > cap) {
        return 0;
    }
    out[0] = (uint8_t)(n & 0xFFu);
    out[1] = (uint8_t)(((seq & 0x0Fu) << 4) | ((n >> 8) & 0x0Fu));
    out[2] = (uint8_t)((type & 0x03) << 2);
    out[3] = checksum(out);
    if (n > 0) {
        memcpy(out + EW_CELL_FRAME_HEADER, payload, n);
    }
    return total;
}

int ew_cell_frame_header_get(const uint8_t h[4], ew_cell_fhdr *out)
{
    if (h[3] != checksum(h)) {
        return -1;
    }
    out->len = (uint16_t)(h[0] | ((h[1] & 0x0Fu) << 8));
    out->seq = (uint8_t)(h[1] >> 4);
    out->type = (uint8_t)((h[2] >> 2) & 0x03u);
    out->cont = (uint8_t)((h[2] >> 1) & 0x01u);
    out->xoff = (uint8_t)(h[2] & 0x01u);
    return 0;
}

void ew_cell_rx_init(ew_cell_rx *rx)
{
    memset(rx, 0, sizeof(*rx));
}

/* The frame in buf does not begin where it was thought to: forget its first byte and look at what is left from the next one. */
static void resync(ew_cell_rx *rx)
{
    ++rx->dropped;
    rx->have = (uint16_t)(rx->have - 1u);
    rx->want = 0;
    if (rx->have > 0) {
        memmove(rx->buf, rx->buf + 1, rx->have);
    }
}

void ew_cell_rx_feed(ew_cell_rx *rx, const uint8_t *in, size_t n, ew_cell_frame_fn fn, void *ctx)
{
    while (n > 0 || (rx->have >= EW_CELL_FRAME_HEADER && rx->want == 0) || (rx->want != 0 && rx->have >= rx->want)) {
        if (rx->want == 0 && rx->have >= EW_CELL_FRAME_HEADER) {                  /* the header is here: is it one? */
            ew_cell_fhdr h;
            if (ew_cell_frame_header_get(rx->buf, &h) != 0 || EW_CELL_FRAME_HEADER + (size_t)h.len > EW_CELL_FRAME_MAX) {
                resync(rx);
                continue;
            }
            rx->want = (uint16_t)(EW_CELL_FRAME_HEADER + h.len);
        }
        if (rx->want != 0 && rx->have >= rx->want) {                              /* a whole frame */
            ew_cell_fhdr h;
            (void)ew_cell_frame_header_get(rx->buf, &h);
            if (fn != NULL) {
                fn(ctx, h.type, rx->buf + EW_CELL_FRAME_HEADER, h.len);
            }
            rx->have = 0;
            rx->want = 0;
            continue;
        }
        if (n == 0) {
            break;
        }
        {
            const size_t room = (rx->want != 0 ? (size_t)rx->want : (size_t)EW_CELL_FRAME_HEADER) - rx->have;
            const size_t take = n < room ? n : room;
            memcpy(rx->buf + rx->have, in, take);
            rx->have = (uint16_t)(rx->have + take);
            in += take;
            n -= take;
        }
    }
}
