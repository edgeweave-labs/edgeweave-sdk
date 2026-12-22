/* The USB debug line protocol: see ew_usbdbg.h. */
#include "ew_usbdbg.h"

#include <stdio.h>
#include <string.h>

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static uint32_t crc32_of(const char *p, size_t n)
{
    uint32_t c = 0xffffffffu;
    size_t i;
    int k;

    for (i = 0; i < n; ++i) {
        c ^= (uint8_t)p[i];
        for (k = 0; k < 8; ++k) {
            c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
        }
    }
    return ~c;
}

static int b64_value(char c)
{
    if (c >= 'A' && c <= 'Z') { return c - 'A'; }
    if (c >= 'a' && c <= 'z') { return c - 'a' + 26; }
    if (c >= '0' && c <= '9') { return c - '0' + 52; }
    return c == '+' ? 62 : (c == '/' ? 63 : -1);
}

/* Returns the number of bytes, or -1: not base64, or more than cap. */
static int b64_decode(const char *s, size_t n, uint8_t *out, size_t cap)
{
    size_t i, at = 0;

    if (n % 4u != 0u) {
        return -1;
    }
    for (i = 0; i < n; i += 4u) {
        const int pad = i + 4u == n ? (s[i + 3] == '=') + (s[i + 3] == '=' && s[i + 2] == '=') : 0;
        const int a = b64_value(s[i]), b = b64_value(s[i + 1]);
        const int c = pad == 2 ? 0 : b64_value(s[i + 2]), d = pad >= 1 ? 0 : b64_value(s[i + 3]);
        uint32_t v;

        if (a < 0 || b < 0 || c < 0 || d < 0 || at + 3u - (size_t)pad > cap) {
            return -1;
        }
        v = ((uint32_t)a << 18) | ((uint32_t)b << 12) | ((uint32_t)c << 6) | (uint32_t)d;
        out[at++] = (uint8_t)(v >> 16);
        if (pad < 2) { out[at++] = (uint8_t)(v >> 8); }
        if (pad < 1) { out[at++] = (uint8_t)v; }
    }
    return (int)at;
}

static size_t b64_encode(const uint8_t *p, size_t n, char *out)
{
    size_t i, at = 0;

    for (i = 0; i < n; i += 3u) {
        const uint32_t v = ((uint32_t)p[i] << 16) | (i + 1u < n ? (uint32_t)p[i + 1u] << 8 : 0u) | (i + 2u < n ? (uint32_t)p[i + 2u] : 0u);

        out[at++] = B64[(v >> 18) & 63u];
        out[at++] = B64[(v >> 12) & 63u];
        out[at++] = i + 1u < n ? B64[(v >> 6) & 63u] : '=';
        out[at++] = i + 2u < n ? B64[v & 63u] : '=';
    }
    return at;
}

/* `digits` hex digits exactly (0 = one to eight of them), then a space or the end. Moves *p behind the space. */
static int hex_field(const char **p, const char *end, int digits, uint32_t *v)
{
    int k = 0;

    *v = 0u;
    while (*p < end && **p != ' ') {
        const char c = **p;
        const int d = c >= '0' && c <= '9' ? c - '0' : (c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1);

        if (d < 0 || ++k > 8) {
            return -1;
        }
        *v = (*v << 4) | (uint32_t)d;
        ++*p;
    }
    if (*p < end) {
        ++*p;
    }
    return k > 0 && (digits == 0 || k == digits) ? 0 : -1;
}

void ew_ud_rx_init(ew_ud_rx *r, uint8_t *req, size_t cap)
{
    memset(r, 0, sizeof(*r));
    r->req = req;
    r->req_cap = cap;
}

static int take_line(ew_ud_rx *r)
{
    const char *p = r->line + 5, *end, *b64;
    uint32_t id, seq, crc;
    const char *tail;
    int last, got;

    if (r->n < 5u || memcmp(r->line, "@ewq ", 5) != 0) {
        return EW_UD_NONE;
    }
    if (r->n < 16u || r->line[r->n - 9u] != ' ') {
        return EW_UD_BAD;
    }
    end = r->line + r->n - 9u;                               /* the CRC covers the line up to here */
    tail = end + 1;
    if (hex_field(&tail, r->line + r->n, 8, &crc) != 0 || crc != crc32_of(r->line, (size_t)(end - r->line))) {
        return EW_UD_BAD;
    }
    if (hex_field(&p, end, 8, &id) != 0 || hex_field(&p, end, 0, &seq) != 0 || end - p < 2 || (p[0] != 'm' && p[0] != 'e') || p[1] != ' ') {
        return EW_UD_BAD;
    }
    last = p[0] == 'e';
    b64 = p + 2;
    if (seq == 0u && !(r->open && r->id == id && r->seq > 0u)) {      /* the first frame of a new request; whatever was open is given up (the host moved on) */
        r->id = id;
        r->seq = 0u;
        r->req_len = 0u;
        r->open = 1;
    }
    if (!r->open || r->id != id) {
        return EW_UD_BAD;
    }
    if (seq + 1u == r->seq && !last) {                       /* it is here already: only its acknowledgement was lost */
        return EW_UD_MORE;
    }
    if (seq != r->seq) {
        return EW_UD_BAD;
    }
    got = b64_decode(b64, (size_t)(end - b64), r->req + r->req_len, r->req_cap - r->req_len);
    if (got < 0) {
        return EW_UD_BAD;
    }
    r->req_len += (size_t)got;
    ++r->seq;
    if (last) {
        r->open = 0;
        return EW_UD_DONE;
    }
    return EW_UD_MORE;
}

int ew_ud_feed(ew_ud_rx *r, uint8_t b)
{
    int rc = EW_UD_NONE;

    if (b != '\n') {
        if (r->n >= sizeof(r->line)) {
            r->over = 1;
        } else {
            r->line[r->n++] = (char)b;
        }
        return EW_UD_NONE;
    }
    if (!r->over) {
        if (r->n > 0u && r->line[r->n - 1u] == '\r') {
            --r->n;
        }
        rc = take_line(r);
    }
    r->n = 0u;
    r->over = 0;
    return rc;
}

/* "\n" + head + " " + crc + "\n" around a line that starts at out + 1 and is n characters long. */
static size_t seal(char *out, size_t cap, size_t n)
{
    int k;

    out[0] = '\n';
    k = snprintf(out + 1u + n, cap - 1u - n, " %08lx\n", (unsigned long)crc32_of(out + 1, n));
    return k > 0 && (size_t)k < cap - 1u - n ? 1u + n + (size_t)k : 0u;
}

size_t ew_ud_ack(char *out, size_t cap, uint32_t id, uint32_t seq, int ok)
{
    int n;

    if (cap < 64u) {
        return 0u;
    }
    n = snprintf(out + 1, cap - 1u, "@ewa %08lx %lx %s", (unsigned long)id, (unsigned long)seq, ok ? "ok" : "bad");
    return n > 0 ? seal(out, cap, (size_t)n) : 0u;
}

void ew_ud_tx_begin(ew_ud_tx *t, uint32_t id, const uint8_t *data, size_t len)
{
    memset(t, 0, sizeof(*t));
    t->id = id;
    t->data = data;
    t->len = len;
    t->active = 1;
}

/* PackBits: as much of p as fits in cap encoded bytes. *used = the bytes of p that went in. */
static size_t packbits(const uint8_t *p, size_t n, uint8_t *out, size_t cap, size_t *used)
{
    size_t i = 0, at = 0;

    while (i < n) {
        size_t run = 1;

        while (run < 128u && i + run < n && p[i + run] == p[i]) {
            ++run;
        }
        if (run >= 3u || i + run == n) {                     /* a run (or the last bytes) */
            if (at + 2u > cap) {
                break;
            }
            if (run == 1u) {
                out[at++] = 0u;
                out[at++] = p[i];
            } else {
                out[at++] = (uint8_t)(257u - run);
                out[at++] = p[i];
            }
            i += run;
        } else {                                             /* literals up to the next run of three */
            size_t lit = 0;

            while (lit < 128u && i + lit < n && !(i + lit + 2u < n && p[i + lit] == p[i + lit + 1u] && p[i + lit] == p[i + lit + 2u])) {
                ++lit;
            }
            if (at + 2u > cap) {
                break;
            }
            if (lit > cap - at - 1u) {
                lit = cap - at - 1u;
            }
            out[at++] = (uint8_t)(lit - 1u);
            memcpy(out + at, p + i, lit);
            at += lit;
            i += lit;
        }
    }
    *used = i;
    return at;
}

size_t ew_ud_tx_next(ew_ud_tx *t, char *out, size_t cap)
{
    uint8_t enc[EW_UD_REPLY_DATA];
    const uint8_t *src = enc;
    size_t used = 0, n, left, at;
    char how = 'p';
    int k;

    if (!t->active || cap < EW_UD_REPLY_LINE) {
        return 0u;
    }
    left = t->len - t->pos;
    n = left > 0u ? packbits(t->data + t->pos, left, enc, sizeof(enc), &used) : 0u;
    if (used <= n) {                                         /* packing gained nothing: the bytes as they are */
        how = 'r';
        src = t->data + t->pos;
        used = n = left < EW_UD_REPLY_DATA ? left : EW_UD_REPLY_DATA;
    }
    k = snprintf(out + 1, cap - 1u, "@ewr %08lx %lx %c%c ", (unsigned long)t->id, (unsigned long)t->seq, t->pos + used == t->len ? 'e' : 'm', how);
    if (k <= 0) {
        return 0u;
    }
    at = (size_t)k + b64_encode(src, n, out + 1 + k);
    t->pos += used;
    ++t->seq;
    t->active = t->pos < t->len;
    return seal(out, cap, at);
}
