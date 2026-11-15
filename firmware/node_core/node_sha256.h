#ifndef NODE_SHA256_H
#define NODE_SHA256_H
/* SHA-256 與 HMAC-SHA256（FIPS 180-4／RFC 2104）。可攜 C，不配置 heap。 */
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t h[8];
    uint64_t total;
    uint8_t buf[64];
    size_t fill;
} node_sha256;

void node_sha256_init(node_sha256 *c);
void node_sha256_update(node_sha256 *c, const void *data, size_t n);
void node_sha256_final(node_sha256 *c, uint8_t out[32]);
void node_sha256_oneshot(const void *data, size_t n, uint8_t out[32]);

/* 兩段輸入（label 與其餘），讓呼叫端不必先拼成一塊。 */
void node_hmac_sha256(const uint8_t *key, size_t key_len, const uint8_t *msg, size_t msg_len, uint8_t out[32]);

/* 固定時間比較；相同回傳 1。 */
int node_ct_equal(const uint8_t *a, const uint8_t *b, size_t n);

#endif
