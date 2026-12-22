/* The USB debug line protocol, the device's side (portable pure code: no allocation, no time source, no lock; the buffers are the caller's). The host's side is link/usbdebug.py; tests/test_ew_usbdbg.py runs
 * one against the other.
 *
 * The line is the serial console the log goes out on, so everything is a line of text that no log line looks like, and every frame carries its own CRC:
 *
 *   host to device     @ewq <id:8 hex> <seq:hex> <m|e> <base64> <crc:8 hex>       a request (CBOR), up to EW_UD_REQ_DATA bytes a frame; m = more frames follow, e = the last one
 *   device to host     @ewa <id> <seq> <ok|bad> <crc>                             every request frame is answered with one of these before the host sends the next (that is the flow control: the
 *                                                                                 driver's receive ring is small and drops what does not fit)
 *   device to host     @ewr <id> <seq> <m|e><r|p> <base64> <crc>                  the reply; r = the bytes as they are, p = PackBits (a screen is mostly runs)
 *
 * The CRC (CRC-32, the zlib one) covers the line from the '@' up to the space before it. A frame the device sends starts with a line break too: it may cut a log line that is half written, never the other way
 * round, because the driver takes one frame as one piece (EW_UD_REPLY_LINE bytes at most, which has to fit the transmit ring). */
#ifndef EW_USBDBG_H
#define EW_USBDBG_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EW_UD_REQ_DATA 720u              /* bytes of a request in one frame (the host's side holds the same number) */
#define EW_UD_LINE 1200u                 /* the receive line: a request frame is at most 960 base64 characters and about 40 more */
#define EW_UD_REPLY_DATA 480u            /* encoded bytes in one reply frame */
#define EW_UD_REPLY_LINE 700u            /* the longest line the device sends, line breaks included */

enum { EW_UD_NONE = 0, EW_UD_MORE = 1, EW_UD_DONE = 2, EW_UD_BAD = 3 };

typedef struct {
    char line[EW_UD_LINE];
    size_t n;
    int over;                            /* the line did not fit: it is dropped up to its end */
    uint8_t *req;                        /* the request that is being put together */
    size_t req_cap, req_len;
    uint32_t id;
    uint32_t seq;                        /* the next frame expected */
    int open;                            /* frames are missing still */
} ew_ud_rx;

void ew_ud_rx_init(ew_ud_rx *r, uint8_t *req, size_t cap);
/* One byte from the line. EW_UD_NONE: nothing yet (or a line that is not ours). EW_UD_MORE: a frame was taken (r->id; acknowledge r->seq - 1). EW_UD_DONE: the last frame was taken, the request is r->req[0 .. r->req_len).
 * EW_UD_BAD: one of our lines, damaged, out of order or too big: say so and the host sends it again. */
int ew_ud_feed(ew_ud_rx *r, uint8_t b);

/* The acknowledgement line. Returns its length, 0 when cap is too small. */
size_t ew_ud_ack(char *out, size_t cap, uint32_t id, uint32_t seq, int ok);

typedef struct {
    uint32_t id;
    const uint8_t *data;                 /* the caller keeps it until the last line went out */
    size_t len, pos;
    uint32_t seq;
    int active;
} ew_ud_tx;

void ew_ud_tx_begin(ew_ud_tx *t, uint32_t id, const uint8_t *data, size_t len);
/* The next line of the reply (cap at least EW_UD_REPLY_LINE). 0 = all of it went out. */
size_t ew_ud_tx_next(ew_ud_tx *t, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
