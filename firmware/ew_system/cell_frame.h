/* The frame of the cellular module's UART link (portable, pure: bytes in, bytes out, no clock, no allocation).
 *
 * The module's UART carries two things at once: the text of its AT channel and the Ethernet frames of its network port. Each piece travels in a frame with a 4 byte header; the module's own firmware defines it,
 * and a host that talks to it must put the same header on every piece it sends and take the same header off every piece it receives.
 *
 *   byte 0   length[7:0]
 *   byte 1   sequence[7:4], length[11:8]
 *   byte 2   type[3:2] (0 Ethernet, 1 AT text), continue[1], flow control[0] (1 = the sender asks the other not to send)
 *   byte 3   checksum = ((s >> 8) ^ s ^ 0x03) & 0xFF, s = byte 0 + byte 1 + byte 2
 *
 * A frame is the header and `length` bytes of payload, at most EW_CELL_FRAME_MAX in all. The reader gets bytes in whatever pieces the UART delivers them, so ew_cell_rx puts frames together and, when the
 * header does not check or promises more than a frame can hold, throws one byte away and looks again (the link is a byte stream; there is no other mark of where a frame begins).
 * The sequence number is the sender's own count and is not checked here. */
#ifndef EW_CELL_FRAME_H
#define EW_CELL_FRAME_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EW_CELL_FRAME_HEADER 4u
#define EW_CELL_FRAME_MAX 1600u        /* header and payload together */

enum { EW_CELL_FT_ETHERNET = 0, EW_CELL_FT_AT = 1 };

typedef struct {
    uint16_t len;
    uint8_t seq;
    uint8_t type;
    uint8_t cont;
    uint8_t xoff;
} ew_cell_fhdr;

/* Writes the header and the payload into out: returns the bytes written, or 0 when they do not fit in cap or the frame would be longer than EW_CELL_FRAME_MAX. */
size_t ew_cell_frame_put(uint8_t *out, size_t cap, int type, uint8_t seq, const uint8_t *payload, size_t n);

/* Reads a header (4 bytes): 0, or -1 when the checksum is wrong. */
int ew_cell_frame_header_get(const uint8_t h[4], ew_cell_fhdr *out);

/* The reader. One per link; the buffer holds the frame being put together. */
typedef struct {
    uint8_t buf[EW_CELL_FRAME_MAX];
    uint16_t have;                     /* bytes of the frame in buf */
    uint16_t want;                     /* the whole frame's length once the header has been read, else 0 */
    unsigned dropped;                  /* bytes thrown away because no frame began there */
} ew_cell_rx;

typedef void (*ew_cell_frame_fn)(void *ctx, int type, const uint8_t *payload, size_t n);

void ew_cell_rx_init(ew_cell_rx *rx);
/* Takes n bytes from the link; calls fn once for each frame that is complete (the payload is valid during the call only). */
void ew_cell_rx_feed(ew_cell_rx *rx, const uint8_t *in, size_t n, ew_cell_frame_fn fn, void *ctx);

#ifdef __cplusplus
}
#endif
#endif
