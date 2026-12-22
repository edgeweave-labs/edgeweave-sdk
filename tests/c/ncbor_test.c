/* node_cbor.c writer/reader symmetry: exact wire bytes for every writer, round-trips
 * through the readers, r_skip per type, truncation locking err, and ncbor_text_is.
 * The wire format is the cross-end contract with contract/cbor.py. Driven by tests/test_ncbor.py. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "node_cbor.h"

static int failures;

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL %s\n", what);
        failures++;
    }
}

static void expect_bytes(const char *what, const uint8_t *got, size_t got_len,
                         const uint8_t *want, size_t want_len)
{
    if (got_len != want_len || memcmp(got, want, want_len) != 0) {
        size_t i;
        printf("FAIL %s: got len %u [", what, (unsigned)got_len);
        for (i = 0; i < got_len; ++i) { printf("%02x", got[i]); }
        printf("] want len %u [", (unsigned)want_len);
        for (i = 0; i < want_len; ++i) { printf("%02x", want[i]); }
        printf("]\n");
        failures++;
    }
}

static void test_w_int(void)
{
    static const struct { int64_t v; uint8_t bytes[9]; size_t len; } cases[] = {
        {0, {0x00}, 1},
        {1, {0x01}, 1},
        {23, {0x17}, 1},
        {24, {0x18, 0x18}, 2},
        {255, {0x18, 0xff}, 2},
        {256, {0x19, 0x01, 0x00}, 3},
        {65535, {0x19, 0xff, 0xff}, 3},
        {65536, {0x1a, 0x00, 0x01, 0x00, 0x00}, 5},
        {4294967295LL, {0x1a, 0xff, 0xff, 0xff, 0xff}, 5},
        {4294967296LL, {0x1b, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00}, 9},
        {INT64_MAX, {0x1b, 0x7f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff}, 9},
        {-1, {0x20}, 1},
        {-24, {0x37}, 1},
        {-25, {0x38, 0x18}, 2},
        {-256, {0x38, 0xff}, 2},
        {-257, {0x39, 0x01, 0x00}, 3},
        {INT64_MIN, {0x3b, 0x7f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff}, 9},
    };
    uint8_t buf[64];
    size_t i;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        ncbor_w w;
        ncbor_r r;
        int64_t back = 0;
        ncbor_w_init(&w, buf, sizeof(buf));
        ncbor_w_int(&w, cases[i].v);
        expect_bytes("w_int bytes", buf, w.len, cases[i].bytes, cases[i].len);
        check(w.overflow == 0, "w_int no overflow");
        ncbor_r_init(&r, buf, w.len);
        check(ncbor_r_int(&r, &back) == 0 && back == cases[i].v, "w_int/r_int round-trip");
        check(r.pos == r.n && r.err == 0, "r_int consumes input");
    }
}

static void test_w_uint_and_r_int_clamp(void)
{
    uint8_t buf[64];
    ncbor_w w;
    ncbor_r r;
    uint64_t u = 0;
    int64_t v = 0;

    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_uint(&w, UINT64_MAX);
    {
        static const uint8_t want[9] = {0x1b, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        expect_bytes("w_uint UINT64_MAX", buf, w.len, want, sizeof(want));
    }
    ncbor_r_init(&r, buf, w.len);
    check(ncbor_r_uint(&r, &u) == 0 && u == UINT64_MAX, "r_uint UINT64_MAX");

    /* r_int clamps out-of-int64 arguments to the nearer boundary (node_cbor.h:41) */
    {
        static const uint8_t big_pos[9] = {0x1b, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        ncbor_r_init(&r, big_pos, sizeof(big_pos));
        check(ncbor_r_int(&r, &v) == 0 && v == INT64_MAX, "r_int clamps 2^63 to INT64_MAX");
    }
    {
        static const uint8_t big_all[9] = {0x1b, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        ncbor_r_init(&r, big_all, sizeof(big_all));
        check(ncbor_r_int(&r, &v) == 0 && v == INT64_MAX, "r_int clamps UINT64_MAX to INT64_MAX");
    }
    {
        static const uint8_t big_neg[9] = {0x3b, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        ncbor_r_init(&r, big_neg, sizeof(big_neg));
        check(ncbor_r_int(&r, &v) == 0 && v == INT64_MIN, "r_int clamps below INT64_MIN");
    }
    {
        static const uint8_t exact_min[9] = {0x3b, 0x7f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        ncbor_r_init(&r, exact_min, sizeof(exact_min));
        check(ncbor_r_int(&r, &v) == 0 && v == INT64_MIN, "r_int exact INT64_MIN");
    }
    /* wrong major type is an error, and locks the reader */
    {
        static const uint8_t neg[1] = {0x20};
        ncbor_r_init(&r, neg, sizeof(neg));
        check(ncbor_r_uint(&r, &u) == -1 && r.err == 1, "r_uint rejects negative major");
        check(ncbor_r_int(&r, &v) == -1, "err locks later reads (r_int after bad r_uint)");
    }
}

static void test_text_and_bytes(void)
{
    uint8_t buf[128];
    ncbor_w w;
    ncbor_r r;
    const char *s = NULL;
    const uint8_t *b = NULL;
    size_t len = 0, i;

    /* textn keeps an embedded NUL */
    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_textn(&w, "a\0b", 3);
    {
        static const uint8_t want[4] = {0x63, 'a', 0x00, 'b'};
        expect_bytes("w_textn embedded NUL", buf, w.len, want, sizeof(want));
    }
    ncbor_r_init(&r, buf, w.len);
    check(ncbor_r_text(&r, &s, &len) == 0 && len == 3 && memcmp(s, "a\0b", 3) == 0, "r_text embedded NUL");

    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_text(&w, "hello");
    ncbor_r_init(&r, buf, w.len);
    check(ncbor_r_text(&r, &s, &len) == 0 && len == 5 && ncbor_text_is(s, len, "hello") == 1, "w_text/r_text hello");

    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_text(&w, "");
    check(w.len == 1 && buf[0] == 0x60, "w_text empty");
    ncbor_r_init(&r, buf, w.len);
    check(ncbor_r_text(&r, &s, &len) == 0 && len == 0, "r_text empty");

    {
        static const uint8_t payload[3] = {0x00, 0x01, 0xff};
        static const uint8_t want[4] = {0x43, 0x00, 0x01, 0xff};
        ncbor_w_init(&w, buf, sizeof(buf));
        ncbor_w_bytes(&w, payload, sizeof(payload));
        expect_bytes("w_bytes", buf, w.len, want, sizeof(want));
        ncbor_r_init(&r, buf, w.len);
        check(ncbor_r_bytes(&r, &b, &len) == 0 && len == 3 && memcmp(b, payload, 3) == 0, "r_bytes payload");
    }

    /* bytes_head + raw is the same encoding as w_bytes, split in two writes */
    {
        static const uint8_t payload[3] = {9, 8, 7};
        static const uint8_t want[4] = {0x43, 9, 8, 7};
        ncbor_w_init(&w, buf, sizeof(buf));
        ncbor_w_bytes_head(&w, sizeof(payload));
        check(w.len == 1 && buf[0] == 0x43, "w_bytes_head writes only the head");
        ncbor_w_raw(&w, payload, sizeof(payload));
        expect_bytes("w_bytes_head+w_raw", buf, w.len, want, sizeof(want));
        ncbor_r_init(&r, buf, w.len);
        check(ncbor_r_bytes(&r, &b, &len) == 0 && len == 3 && memcmp(b, payload, 3) == 0, "r_bytes after head+raw");
    }

    /* a 24-byte payload needs the two-byte head */
    {
        uint8_t payload[24];
        for (i = 0; i < sizeof(payload); ++i) { payload[i] = (uint8_t)i; }
        ncbor_w_init(&w, buf, sizeof(buf));
        ncbor_w_bytes(&w, payload, sizeof(payload));
        check(w.len == 26 && buf[0] == 0x58 && buf[1] == 0x18, "w_bytes 24 head is 0x58 0x18");
        ncbor_r_init(&r, buf, w.len);
        check(ncbor_r_bytes(&r, &b, &len) == 0 && len == 24 && memcmp(b, payload, 24) == 0, "r_bytes 24");
    }
}

static void test_bool_f64_array_map(void)
{
    uint8_t buf[128];
    ncbor_w w;
    ncbor_r r;
    int bv = -1;
    double dv = 0;
    uint64_t count = 999;
    const char *s = NULL;
    size_t len = 0;

    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_bool(&w, 1);
    ncbor_w_bool(&w, 0);
    ncbor_w_bool(&w, 7);
    {
        static const uint8_t want[3] = {0xf5, 0xf4, 0xf5};
        expect_bytes("w_bool true/false/nonzero", buf, w.len, want, sizeof(want));
    }
    ncbor_r_init(&r, buf, w.len);
    check(ncbor_r_bool(&r, &bv) == 0 && bv == 1, "r_bool true");
    check(ncbor_r_bool(&r, &bv) == 0 && bv == 0, "r_bool false");
    check(ncbor_r_bool(&r, &bv) == 0 && bv == 1, "r_bool third");
    {
        static const uint8_t not_bool[1] = {0x01};
        ncbor_r_init(&r, not_bool, sizeof(not_bool));
        check(ncbor_r_bool(&r, &bv) == -1 && r.err == 1, "r_bool rejects an integer");
    }

    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_f64(&w, 1.5);
    {
        static const uint8_t want[9] = {0xfb, 0x3f, 0xf8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        expect_bytes("w_f64 1.5", buf, w.len, want, sizeof(want));
    }
    ncbor_r_init(&r, buf, w.len);
    check(ncbor_r_num(&r, &dv) == 0 && dv == 1.5, "r_num f64 1.5");

    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_f64(&w, -2.5);
    ncbor_r_init(&r, buf, w.len);
    check(ncbor_r_num(&r, &dv) == 0 && dv == -2.5, "w_f64/r_num -2.5");

    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_array(&w, 3);
    ncbor_w_uint(&w, 1);
    ncbor_w_text(&w, "x");
    ncbor_w_int(&w, -2);
    ncbor_r_init(&r, buf, w.len);
    check(ncbor_r_array(&r, &count) == 0 && count == 3, "r_array count 3");
    {
        uint64_t u = 0;
        int64_t v = 0;
        check(ncbor_r_uint(&r, &u) == 0 && u == 1, "array element uint");
        check(ncbor_r_text(&r, &s, &len) == 0 && ncbor_text_is(s, len, "x") == 1, "array element text");
        check(ncbor_r_int(&r, &v) == 0 && v == -2, "array element int");
    }

    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "k");
    ncbor_w_uint(&w, 42);
    ncbor_r_init(&r, buf, w.len);
    check(ncbor_r_map(&r, &count) == 0 && count == 1, "r_map pairs 1");
    {
        uint64_t u = 0;
        check(ncbor_r_text(&r, &s, &len) == 0 && ncbor_text_is(s, len, "k") == 1, "map key");
        check(ncbor_r_uint(&r, &u) == 0 && u == 42, "map value");
    }
}

static void check_num(const char *what, const uint8_t *bytes, size_t n, double want)
{
    ncbor_r r;
    double v = 1e30;
    ncbor_r_init(&r, bytes, n);
    if (ncbor_r_num(&r, &v) != 0 || v != want || r.pos != r.n) {
        printf("FAIL %s: got %.17g want %.17g (rc/pos %u/%u)\n", what, v, want, (unsigned)r.pos, (unsigned)r.n);
        failures++;
    }
}

static void test_r_num_encodings(void)
{
    static const uint8_t u0[1] = {0x00};
    static const uint8_t u42[2] = {0x18, 0x2a};
    static const uint8_t neg5[1] = {0x24};
    static const uint8_t half15[3] = {0xf9, 0x3e, 0x00};
    static const uint8_t half05[3] = {0xf9, 0x38, 0x00};
    static const uint8_t half_neg1[3] = {0xf9, 0xbc, 0x00};
    static const uint8_t half_sub[3] = {0xf9, 0x00, 0x01};
    static const uint8_t f32_15[5] = {0xfa, 0x3f, 0xc0, 0x00, 0x00};
    static const uint8_t f32_neg25[5] = {0xfa, 0xc0, 0x20, 0x00, 0x00};
    static const uint8_t f64_15[9] = {0xfb, 0x3f, 0xf8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

    check_num("r_num uint 0", u0, sizeof(u0), 0.0);
    check_num("r_num uint 42", u42, sizeof(u42), 42.0);
    check_num("r_num int -5", neg5, sizeof(neg5), -5.0);
    check_num("r_num float16 1.5", half15, sizeof(half15), 1.5);
    check_num("r_num float16 0.5", half05, sizeof(half05), 0.5);
    check_num("r_num float16 -1", half_neg1, sizeof(half_neg1), -1.0);
    check_num("r_num float16 subnormal 2^-24", half_sub, sizeof(half_sub), 1.0 / 16777216.0);
    check_num("r_num float32 1.5", f32_15, sizeof(f32_15), 1.5);
    check_num("r_num float32 -2.5", f32_neg25, sizeof(f32_neg25), -2.5);
    check_num("r_num float64 1.5", f64_15, sizeof(f64_15), 1.5);

    {
        static const uint8_t text[4] = {0x63, 'a', 'b', 'c'};
        ncbor_r r;
        double v = 0;
        ncbor_r_init(&r, text, sizeof(text));
        check(ncbor_r_num(&r, &v) == -1 && r.err == 1, "r_num rejects text major");
    }
}

static void test_skip_every_type(void)
{
    uint8_t buf[256];
    ncbor_w w;
    ncbor_r r;
    static const uint8_t half15[3] = {0xf9, 0x3e, 0x00};
    static const uint8_t f32_15[5] = {0xfa, 0x3f, 0xc0, 0x00, 0x00};
    static const uint8_t null_byte[1] = {0xf6};
    static const uint8_t three[3] = {1, 2, 3};
    int i, items = 0;

    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_uint(&w, 7);                                   /* 1: uint */
    ncbor_w_int(&w, -9);                                   /* 2: int */
    ncbor_w_text(&w, "skipme");                            /* 3: text */
    ncbor_w_bytes(&w, three, sizeof(three));               /* 4: bytes */
    ncbor_w_bool(&w, 1);                                   /* 5: bool */
    ncbor_w_f64(&w, 2.5);                                  /* 6: float64 */
    ncbor_w_raw(&w, half15, sizeof(half15));               /* 7: float16 */
    ncbor_w_raw(&w, f32_15, sizeof(f32_15));               /* 8: float32 */
    ncbor_w_raw(&w, null_byte, sizeof(null_byte));         /* 9: null (simple) */
    ncbor_w_array(&w, 2);                                  /* 10: nested array */
    ncbor_w_uint(&w, 1);
    ncbor_w_array(&w, 1);
    ncbor_w_text(&w, "nested");
    ncbor_w_map(&w, 1);                                    /* 11: map */
    ncbor_w_text(&w, "k");
    ncbor_w_int(&w, -3);

    ncbor_r_init(&r, buf, w.len);
    for (i = 0; i < 11; ++i) {
        if (ncbor_r_skip(&r) != 0) {
            printf("FAIL r_skip item %d\n", i + 1);
            failures++;
            break;
        }
        items++;
    }
    check(items == 11 && r.err == 0 && r.pos == r.n, "r_skip walks uint/int/text/bytes/bool/f16/f32/f64/null/array/map");

    /* a nested array that runs past the end fails the skip */
    {
        ncbor_w_init(&w, buf, sizeof(buf));
        ncbor_w_array(&w, 2);
        ncbor_w_uint(&w, 1);
        ncbor_r_init(&r, buf, w.len);
        check(ncbor_r_skip(&r) == -1 && r.err == 1, "r_skip truncated nested array");
    }
}

static void test_truncated_locks_err(void)
{
    ncbor_r r;
    uint64_t u = 0;
    int64_t v = 0;
    double dv = 0;
    const char *s = NULL;
    const uint8_t *b = NULL;
    size_t len = 0;

    {   /* text claims 5 bytes, only 2 present */
        static const uint8_t in[3] = {0x65, 'h', 'i'};
        ncbor_r_init(&r, in, sizeof(in));
        check(ncbor_r_text(&r, &s, &len) == -1 && r.err == 1, "truncated text fails");
        check(ncbor_r_uint(&r, &u) == -1, "err locked after truncated text (r_uint)");
        check(ncbor_r_skip(&r) == -1, "err locked after truncated text (r_skip)");
    }
    {   /* argument byte missing */
        static const uint8_t in[1] = {0x18};
        ncbor_r_init(&r, in, sizeof(in));
        check(ncbor_r_uint(&r, &u) == -1 && r.err == 1, "truncated uint head");
    }
    {
        static const uint8_t in[3] = {0x1b, 0x00, 0x01};
        ncbor_r_init(&r, in, sizeof(in));
        check(ncbor_r_uint(&r, &u) == -1 && r.err == 1, "truncated uint64 head");
    }
    {
        static const uint8_t in[1] = {0x00};
        ncbor_r_init(&r, in, 0);
        check(ncbor_r_uint(&r, &u) == -1 && r.err == 1, "read from empty input");
    }
    {   /* indefinite length is not in the subset */
        static const uint8_t in[1] = {0x9f};
        ncbor_r_init(&r, in, sizeof(in));
        check(ncbor_r_array(&r, &u) == -1 && r.err == 1, "indefinite-length array rejected");
    }
    {   /* reserved additional information 28 */
        static const uint8_t in[1] = {0x1c};
        ncbor_r_init(&r, in, sizeof(in));
        check(ncbor_r_uint(&r, &u) == -1 && r.err == 1, "reserved info 28 rejected");
    }
    {   /* bytes claims 4, only 2 present */
        static const uint8_t in[3] = {0x44, 1, 2};
        ncbor_r_init(&r, in, sizeof(in));
        check(ncbor_r_bytes(&r, &b, &len) == -1 && r.err == 1, "truncated bytes");
    }
    {   /* truncated float64 */
        static const uint8_t in[2] = {0xfb, 0x3f};
        ncbor_r_init(&r, in, sizeof(in));
        check(ncbor_r_num(&r, &dv) == -1 && r.err == 1, "truncated float64");
    }
    {   /* r_int on text locks too */
        static const uint8_t in[2] = {0x61, 'a'};
        ncbor_r_init(&r, in, sizeof(in));
        check(ncbor_r_int(&r, &v) == -1 && r.err == 1, "r_int rejects text major");
        check(ncbor_r_num(&r, &dv) == -1, "err locked after bad r_int (r_num)");
    }
}

static void test_text_is(void)
{
    check(ncbor_text_is("hello", 5, "hello") == 1, "text_is equal");
    check(ncbor_text_is("hello", 5, "hellx") == 0, "text_is last char differs");
    check(ncbor_text_is("hell", 4, "hello") == 0, "text_is shorter than lit");
    check(ncbor_text_is("helloo", 6, "hello") == 0, "text_is longer than lit");
    check(ncbor_text_is("", 0, "") == 1, "text_is both empty");
    check(ncbor_text_is("a", 1, "") == 0, "text_is empty lit");
    check(ncbor_text_is("", 0, "a") == 0, "text_is empty s");
}

static void test_writer_overflow(void)
{
    uint8_t small[2];
    ncbor_w w;
    ncbor_w_init(&w, small, sizeof(small));
    ncbor_w_uint(&w, 1000);
    check(w.overflow == 1 && w.len == 0, "writer overflow writes nothing");
    ncbor_w_bool(&w, 1);
    check(w.overflow == 1 && w.len == 0, "writer stays overflowed");

    {
        uint8_t exact[3];
        ncbor_w_init(&w, exact, sizeof(exact));
        ncbor_w_uint(&w, 1000);
        check(w.overflow == 0 && w.len == 3, "writer exact fit");
    }
}

/* ncbor_w_text_lossy: what goes out is UTF-8 whatever came in, and what was UTF-8 is not touched */
static void lossy(const char *in, size_t n, const char *want, const char *what)
{
    uint8_t buf[64];
    ncbor_w w;
    ncbor_r r;
    const char *s;
    size_t len;

    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_text_lossy(&w, in, n);
    ncbor_r_init(&r, buf, w.len);
    check(w.overflow == 0 && ncbor_r_text(&r, &s, &len) == 0 && len == n && memcmp(s, want, n) == 0, what);
}

static void test_text_lossy(void)
{
    uint8_t buf[4];
    ncbor_w w;

    lossy("plain text", 10, "plain text", "lossy: ASCII as it is");
    lossy("tab\tesc\x1b[0m", 11, "tab\tesc\x1b[0m", "lossy: control characters are text");
    lossy("\xe6\x97\xa5\xc3\xa9\xf0\x9f\x98\x80", 9, "\xe6\x97\xa5\xc3\xa9\xf0\x9f\x98\x80", "lossy: 3, 2 and 4 byte characters as they are");
    lossy("a\xe5\xa0\xe1" "b", 5, "a???b", "lossy: bytes of a torn page");
    lossy("\x97\xa5 x", 4, "?? x", "lossy: a line that begins inside a character");
    lossy("x \xe6\x97", 4, "x ??", "lossy: a line that ends inside a character");
    lossy("\xc0\xaf", 2, "??", "lossy: an overlong form");
    lossy("\xe0\x80\xaf", 3, "???", "lossy: an overlong form of three");
    lossy("\xed\xa0\x80", 3, "???", "lossy: a surrogate");
    lossy("\xf4\x90\x80\x80", 4, "????", "lossy: above U+10FFFF");
    lossy("\xff\xfe", 2, "??", "lossy: bytes that begin nothing");
    lossy("", 0, "", "lossy: empty");
    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_text_lossy(&w, "too long", 8);
    check(w.overflow == 1, "lossy: overflow is kept");
}

int main(void)
{
    test_w_int();
    test_w_uint_and_r_int_clamp();
    test_text_and_bytes();
    test_bool_f64_array_map();
    test_r_num_encodings();
    test_skip_every_type();
    test_truncated_locks_err();
    test_text_is();
    test_writer_overflow();
    test_text_lossy();
    if (failures != 0) {
        printf("ncbor_test FAILED (%d)\n", failures);
        return 1;
    }
    printf("ncbor_test ok\n");
    return 0;
}

