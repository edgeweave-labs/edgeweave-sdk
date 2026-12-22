#ifndef NODE_CBOR_H
#define NODE_CBOR_H
/* EdgeWeave payload 用的 CBOR 子集（RFC 8949）：無號／負整數、bytes、text、bool、float64（讀也收 16／32）、
 * array／map（定長）、跳過整個項目。固定緩衝、不配置 heap。與 contract/cbor.py 互通。 */
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;
    int overflow;
} ncbor_w;

void ncbor_w_init(ncbor_w *w, uint8_t *buf, size_t cap);
void ncbor_w_uint(ncbor_w *w, uint64_t v);
void ncbor_w_int(ncbor_w *w, int64_t v);
void ncbor_w_text(ncbor_w *w, const char *s);
void ncbor_w_textn(ncbor_w *w, const char *s, size_t n);
/* Bytes that are meant to be text but were not made here: a line of a log out of a ring buffer, out of flash, out of a record a crash left. A CBOR text is UTF-8, and a reader that checks it refuses the whole
 * message for one byte that is not. Every byte that is not part of a well-formed UTF-8 sequence is written as '?'; the length stays n. */
void ncbor_w_text_lossy(ncbor_w *w, const char *s, size_t n);
/* How many bytes of a text of n bytes to keep when only max fit: never a part of a character. */
size_t ncbor_text_cut(const char *s, size_t n, size_t max);
void ncbor_w_bytes(ncbor_w *w, const uint8_t *b, size_t n);
/* 只寫 bytes 的標頭（內容由呼叫端另外送出） */
void ncbor_w_bytes_head(ncbor_w *w, size_t n);
void ncbor_w_bool(ncbor_w *w, int v);
void ncbor_w_f64(ncbor_w *w, double v);
void ncbor_w_array(ncbor_w *w, uint64_t count);
void ncbor_w_map(ncbor_w *w, uint64_t count);
void ncbor_w_raw(ncbor_w *w, const uint8_t *b, size_t n);

typedef struct {
    const uint8_t *p;
    size_t n;
    size_t pos;
    int err;
} ncbor_r;

void ncbor_r_init(ncbor_r *r, const uint8_t *p, size_t n);
/* 以下回傳 0 成功、-1 失敗（失敗後 r->err 為真，之後的讀取都失敗）。 */
int ncbor_r_map(ncbor_r *r, uint64_t *pairs);
int ncbor_r_array(ncbor_r *r, uint64_t *count);
int ncbor_r_uint(ncbor_r *r, uint64_t *v);
/* 任何整數（含負數）；超出 int64 的會夾到邊界 */
int ncbor_r_int(ncbor_r *r, int64_t *v);
int ncbor_r_bool(ncbor_r *r, int *v);
int ncbor_r_num(ncbor_r *r, double *v);
int ncbor_r_text(ncbor_r *r, const char **s, size_t *len);
int ncbor_r_bytes(ncbor_r *r, const uint8_t **b, size_t *len);
int ncbor_r_skip(ncbor_r *r);
int ncbor_text_is(const char *s, size_t len, const char *lit);

#endif
