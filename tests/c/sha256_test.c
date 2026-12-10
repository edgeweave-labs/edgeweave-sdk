/* node_sha256.c known-answer tests: SHA-256 (FIPS 180-4 vectors), HMAC-SHA256 (RFC 4231)
 * and the constant-time equality used by the integrity checks. Driven by tests/test_sha256.py. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "node_sha256.h"

static int failures;

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL %s\n", what);
        failures++;
    }
}

static void hex_digest(const uint8_t *d, char out[65])
{
    static const char hex[] = "0123456789abcdef";
    int i;
    for (i = 0; i < 32; ++i) {
        out[i * 2] = hex[d[i] >> 4];
        out[i * 2 + 1] = hex[d[i] & 15];
    }
    out[64] = '\0';
}

static void expect_sha(const char *what, const uint8_t *got, const char *want_hex)
{
    char hex[65];
    hex_digest(got, hex);
    if (strcmp(hex, want_hex) != 0) {
        printf("FAIL %s: got %s want %s\n", what, hex, want_hex);
        failures++;
    }
}

static void test_ct_equal(void)
{
    static const uint8_t a[4] = {1, 2, 3, 4};
    static const uint8_t same[4] = {1, 2, 3, 4};
    static const uint8_t first_diff[4] = {9, 2, 3, 4};
    static const uint8_t mid_diff[4] = {1, 2, 9, 4};
    static const uint8_t last_diff[4] = {1, 2, 3, 9};

    check(node_ct_equal(a, same, 4) == 1, "ct_equal equal");
    check(node_ct_equal(a, first_diff, 4) == 0, "ct_equal first byte differs");
    check(node_ct_equal(a, mid_diff, 4) == 0, "ct_equal middle byte differs");
    check(node_ct_equal(a, last_diff, 4) == 0, "ct_equal last byte differs");
    check(node_ct_equal(a, first_diff, 0) == 1, "ct_equal length 0");
    check(node_ct_equal(NULL, NULL, 0) == 1, "ct_equal length 0 with NULL");
    /* a prefix match is not equality when the compared length covers the difference */
    check(node_ct_equal(a, same, 3) == 1, "ct_equal prefix of length 3");
    check(node_ct_equal(a, last_diff, 3) == 1, "ct_equal difference past the length is not seen");
}

static void test_sha256_vectors(void)
{
    uint8_t out[32];

    node_sha256_oneshot("", 0, out);
    expect_sha("sha256 empty", out, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

    node_sha256_oneshot("abc", 3, out);
    expect_sha("sha256 abc", out, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    /* the classic million-'a' vector, fed in 8192-byte chunks through init/update/final */
    {
        static uint8_t chunk[8192];
        node_sha256 c;
        size_t left = 1000000;
        memset(chunk, 'a', sizeof(chunk));
        node_sha256_init(&c);
        while (left >= sizeof(chunk)) {
            node_sha256_update(&c, chunk, sizeof(chunk));
            left -= sizeof(chunk);
        }
        node_sha256_update(&c, chunk, left);
        node_sha256_final(&c, out);
        expect_sha("sha256 million a chunked", out,
                   "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    }
}

static void test_sha256_segmented_matches_oneshot(void)
{
    static uint8_t data[100000];
    uint8_t whole[32], bytewise[32], empty_step[32];
    node_sha256 c;
    size_t i;

    for (i = 0; i < sizeof(data); ++i) {
        data[i] = (uint8_t)(i * 31u + 7u);
    }
    node_sha256_oneshot(data, sizeof(data), whole);

    node_sha256_init(&c);
    for (i = 0; i < sizeof(data); ++i) {
        node_sha256_update(&c, data + i, 1);
    }
    node_sha256_final(&c, bytewise);
    check(memcmp(whole, bytewise, 32) == 0, "sha256 1-byte updates equal one-shot");

    /* zero-length updates in between change nothing, and a 64-byte block boundary splits cleanly */
    node_sha256_init(&c);
    node_sha256_update(&c, data, 0);
    node_sha256_update(&c, data, 64);
    node_sha256_update(&c, data + 64, 0);
    node_sha256_update(&c, data + 64, sizeof(data) - 64);
    node_sha256_final(&c, empty_step);
    check(memcmp(whole, empty_step, 32) == 0, "sha256 zero-length updates are no-ops");
}

static void test_hmac_rfc4231(void)
{
    uint8_t out[32];
    uint8_t key20[20];
    uint8_t key131[131];
    static const char msg6[] = "Test Using Larger Than Block-Size Key - Hash Key First";

    memset(key20, 0x0b, sizeof(key20));
    node_hmac_sha256(key20, sizeof(key20), (const uint8_t *)"Hi There", 8, out);
    expect_sha("hmac rfc4231 case 1", out, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");

    node_hmac_sha256((const uint8_t *)"Jefe", 4, (const uint8_t *)"what do ya want for nothing?",
                     strlen("what do ya want for nothing?"), out);
    expect_sha("hmac rfc4231 case 2", out, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");

    /* key longer than the 64-byte block: hashed first (case 6) */
    memset(key131, 0xaa, sizeof(key131));
    node_hmac_sha256(key131, sizeof(key131), (const uint8_t *)msg6, strlen(msg6), out);
    expect_sha("hmac rfc4231 case 6 long key", out, "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");

    node_hmac_sha256(key20, 0, (const uint8_t *)"", 0, out);
    check(node_ct_equal(out, out, 32) == 1, "hmac empty key and message runs");
}

int main(void)
{
    test_ct_equal();
    test_sha256_vectors();
    test_sha256_segmented_matches_oneshot();
    test_hmac_rfc4231();
    if (failures != 0) {
        printf("sha256_test FAILED (%d)\n", failures);
        return 1;
    }
    printf("sha256_test ok\n");
    return 0;
}
