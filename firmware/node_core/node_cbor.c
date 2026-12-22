#include "node_cbor.h"

#include <string.h>

#define MAX_DEPTH 32

static void put(ncbor_w *w, const void *b, size_t n)
{
    if (w->overflow || w->len + n > w->cap) {
        w->overflow = 1;
        return;
    }
    memcpy(w->buf + w->len, b, n);
    w->len += n;
}

static void head(ncbor_w *w, unsigned major, uint64_t v)
{
    uint8_t b[9];
    size_t n;

    if (v < 24) {
        b[0] = (uint8_t)(major << 5 | v); n = 1;
    } else if (v < 0x100) {
        b[0] = (uint8_t)(major << 5 | 24); b[1] = (uint8_t)v; n = 2;
    } else if (v < 0x10000) {
        b[0] = (uint8_t)(major << 5 | 25); b[1] = (uint8_t)(v >> 8); b[2] = (uint8_t)v; n = 3;
    } else if (v < 0x100000000ull) {
        b[0] = (uint8_t)(major << 5 | 26);
        b[1] = (uint8_t)(v >> 24); b[2] = (uint8_t)(v >> 16); b[3] = (uint8_t)(v >> 8); b[4] = (uint8_t)v; n = 5;
    } else {
        int i;
        b[0] = (uint8_t)(major << 5 | 27);
        for (i = 0; i < 8; ++i) {
            b[1 + i] = (uint8_t)(v >> (56 - 8 * i));
        }
        n = 9;
    }
    put(w, b, n);
}

void ncbor_w_init(ncbor_w *w, uint8_t *buf, size_t cap)
{
    w->buf = buf; w->cap = cap; w->len = 0; w->overflow = 0;
}
void ncbor_w_uint(ncbor_w *w, uint64_t v) { head(w, 0, v); }
void ncbor_w_int(ncbor_w *w, int64_t v)
{
    if (v >= 0) {
        head(w, 0, (uint64_t)v);
    } else {
        head(w, 1, (uint64_t)(-1 - v));
    }
}
void ncbor_w_textn(ncbor_w *w, const char *s, size_t n) { head(w, 3, n); put(w, s, n); }
void ncbor_w_text(ncbor_w *w, const char *s) { ncbor_w_textn(w, s, strlen(s)); }

/* How many bytes the well-formed UTF-8 sequence at s has (1 to 4), 0 = none starts here: a byte that cannot begin one, one that is cut short, an overlong form, a surrogate, a value above U+10FFFF. */
static size_t utf8_seq(const unsigned char *s, size_t n)
{
    const unsigned c = s[0];
    size_t need, k;

    if (c < 0x80u) {
        return 1u;
    }
    if (c >= 0xc2u && c <= 0xdfu) {
        need = 2u;
    } else if (c >= 0xe0u && c <= 0xefu) {
        need = 3u;
    } else if (c >= 0xf0u && c <= 0xf4u) {
        need = 4u;
    } else {
        return 0u;
    }
    if (need > n) {
        return 0u;
    }
    for (k = 1u; k < need; ++k) {
        if ((s[k] & 0xc0u) != 0x80u) {
            return 0u;
        }
    }
    if ((c == 0xe0u && s[1] < 0xa0u) || (c == 0xedu && s[1] > 0x9fu) || (c == 0xf0u && s[1] < 0x90u) || (c == 0xf4u && s[1] > 0x8fu)) {
        return 0u;
    }
    return need;
}

void ncbor_w_text_lossy(ncbor_w *w, const char *s, size_t n)
{
    static const uint8_t mark = '?';
    const unsigned char *p = (const unsigned char *)s;
    size_t i = 0u;

    head(w, 3, n);
    while (i < n) {
        const size_t k = utf8_seq(p + i, n - i);

        if (k == 0u) {
            put(w, &mark, 1);
            ++i;
        } else {
            put(w, p + i, k);
            i += k;
        }
    }
}

size_t ncbor_text_cut(const char *s, size_t n, size_t max)
{
    size_t k = max;

    if (n <= max) {
        return n;
    }
    while (k > 0u && max - k < 3u && ((unsigned char)s[k] & 0xc0u) == 0x80u) {      /* the first byte that is left out is inside a character: that one goes as a whole */
        --k;
    }
    return k;
}

void ncbor_w_bytes(ncbor_w *w, const uint8_t *b, size_t n) { head(w, 2, n); put(w, b, n); }
void ncbor_w_bytes_head(ncbor_w *w, size_t n) { head(w, 2, n); }
void ncbor_w_bool(ncbor_w *w, int v) { uint8_t b = v ? 0xf5 : 0xf4; put(w, &b, 1); }
void ncbor_w_array(ncbor_w *w, uint64_t count) { head(w, 4, count); }
void ncbor_w_map(ncbor_w *w, uint64_t count) { head(w, 5, count); }
void ncbor_w_raw(ncbor_w *w, const uint8_t *b, size_t n) { put(w, b, n); }
void ncbor_w_f64(ncbor_w *w, double v)
{
    uint8_t b[9];
    uint64_t u;
    int i;

    memcpy(&u, &v, sizeof(u));
    b[0] = 0xfb;
    for (i = 0; i < 8; ++i) {
        b[1 + i] = (uint8_t)(u >> (56 - 8 * i));
    }
    put(w, b, 9);
}

/* ------------------------------------------------------------ 讀 */

void ncbor_r_init(ncbor_r *r, const uint8_t *p, size_t n)
{
    r->p = p; r->n = n; r->pos = 0; r->err = 0;
}

static int fail(ncbor_r *r) { r->err = 1; return -1; }

/* 讀一個標頭：major、info 引數；不定長度與保留值都算失敗 */
static int rhead(ncbor_r *r, unsigned *major, uint64_t *arg, unsigned *info_out)
{
    unsigned ib, info;
    size_t extra, i;
    uint64_t v = 0;

    if (r->err || r->pos >= r->n) {
        return fail(r);
    }
    ib = r->p[r->pos++];
    *major = ib >> 5;
    info = ib & 0x1f;
    if (info_out != NULL) {
        *info_out = info;
    }
    if (info < 24) {
        *arg = info;
        return 0;
    }
    if (info > 27) {
        return fail(r);
    }
    extra = (size_t)1 << (info - 24);
    if (r->pos + extra > r->n) {
        return fail(r);
    }
    for (i = 0; i < extra; ++i) {
        v = (v << 8) | r->p[r->pos++];
    }
    *arg = v;
    return 0;
}

int ncbor_r_map(ncbor_r *r, uint64_t *pairs)
{
    unsigned m;
    if (rhead(r, &m, pairs, NULL) != 0 || m != 5 || *pairs > r->n) {
        return fail(r);
    }
    return 0;
}

int ncbor_r_array(ncbor_r *r, uint64_t *count)
{
    unsigned m;
    if (rhead(r, &m, count, NULL) != 0 || m != 4 || *count > r->n) {
        return fail(r);
    }
    return 0;
}

int ncbor_r_uint(ncbor_r *r, uint64_t *v)
{
    unsigned m;
    if (rhead(r, &m, v, NULL) != 0 || m != 0) {
        return fail(r);
    }
    return 0;
}

int ncbor_r_int(ncbor_r *r, int64_t *v)
{
    unsigned m;
    uint64_t a;
    if (rhead(r, &m, &a, NULL) != 0 || m > 1) {
        return fail(r);
    }
    if (a > (uint64_t)INT64_MAX) {
        *v = m == 0 ? INT64_MAX : INT64_MIN;
    } else {
        *v = m == 0 ? (int64_t)a : -1 - (int64_t)a;
    }
    return 0;
}

int ncbor_r_bool(ncbor_r *r, int *v)
{
    if (r->err || r->pos >= r->n) {
        return fail(r);
    }
    if (r->p[r->pos] == 0xf4 || r->p[r->pos] == 0xf5) {
        *v = r->p[r->pos++] == 0xf5;
        return 0;
    }
    return fail(r);
}

static double half(uint16_t h)
{
    int e = (h >> 10) & 0x1f, m = h & 0x3ff;
    double v;
    if (e == 0) {
        v = m * (1.0 / 16777216.0);
    } else if (e == 31) {
        v = m ? 0.0 : 1e300 * 1e300;
    } else {
        v = (1.0 + m / 1024.0);
        e -= 15;
        while (e > 0) { v *= 2.0; --e; }
        while (e < 0) { v /= 2.0; ++e; }
    }
    return (h & 0x8000) ? -v : v;
}

int ncbor_r_num(ncbor_r *r, double *v)
{
    unsigned m, info;
    uint64_t a;
    size_t save = r->pos;

    if (r->err || r->pos >= r->n) {
        return fail(r);
    }
    if (rhead(r, &m, &a, &info) != 0) {
        return -1;
    }
    if (m == 0) { *v = (double)a; return 0; }
    if (m == 1) { *v = -1.0 - (double)a; return 0; }
    if (m == 7 && info == 25) { *v = half((uint16_t)a); return 0; }
    if (m == 7 && info == 26) {
        uint32_t u = (uint32_t)a; float f;
        memcpy(&f, &u, sizeof(f));
        *v = (double)f;
        return 0;
    }
    if (m == 7 && info == 27) { memcpy(v, &a, sizeof(*v)); return 0; }
    r->pos = save;
    return fail(r);
}

static int rstr(ncbor_r *r, unsigned want, const uint8_t **p, size_t *len)
{
    unsigned m;
    uint64_t n;
    if (rhead(r, &m, &n, NULL) != 0 || m != want || n > r->n - r->pos) {
        return fail(r);
    }
    *p = r->p + r->pos;
    *len = (size_t)n;
    r->pos += (size_t)n;
    return 0;
}

int ncbor_r_text(ncbor_r *r, const char **s, size_t *len)
{
    const uint8_t *p = NULL;
    int rc = rstr(r, 3, &p, len);
    *s = (const char *)p;
    return rc;
}

int ncbor_r_bytes(ncbor_r *r, const uint8_t **b, size_t *len) { return rstr(r, 2, b, len); }

static int skip(ncbor_r *r, int depth)
{
    unsigned m, info;
    uint64_t a, i;

    if (depth > MAX_DEPTH) {
        return fail(r);
    }
    if (rhead(r, &m, &a, &info) != 0) {
        return -1;
    }
    switch (m) {
    case 0: case 1: return 0;
    case 2: case 3:
        if (a > r->n - r->pos) { return fail(r); }
        r->pos += (size_t)a;
        return 0;
    case 4: case 5:
        if (a > r->n) { return fail(r); }
        for (i = 0; i < (m == 5 ? a * 2 : a); ++i) {
            if (skip(r, depth + 1) != 0) { return -1; }
        }
        return 0;
    case 7: return (info == 20 || info == 21 || info == 22 || (info >= 25 && info <= 27)) ? 0 : fail(r);
    default: return fail(r);
    }
}

int ncbor_r_skip(ncbor_r *r) { return skip(r, 0); }

int ncbor_text_is(const char *s, size_t len, const char *lit)
{
    return strlen(lit) == len && memcmp(s, lit, len) == 0;
}
