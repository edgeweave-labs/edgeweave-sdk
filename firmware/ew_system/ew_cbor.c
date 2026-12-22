/* ew_system 內部的 CBOR 小工具：固定緩衝、不配置 heap。Lua 的字串都是 bytes，節點核心要的欄位是 text，這裡負責轉回來。 */
#include <string.h>

#include "ew_sys_priv.h"

#define MAX_DEPTH 12

static int major_of(const ncbor_r *r)
{
    return r->pos < r->n ? (int)(r->p[r->pos] >> 5) : -1;
}

/* 讀一個字串（text 或 bytes 都收） */
int ew_r_str(ncbor_r *r, const char **s, size_t *len)
{
    const int m = major_of(r);
    if (m == 3) {
        return ncbor_r_text(r, s, len);
    }
    if (m == 2) {
        const uint8_t *b = NULL;
        const int rc = ncbor_r_bytes(r, &b, len);
        *s = (const char *)b;
        return rc;
    }
    r->err = 1;
    return -1;
}

static int is_bytes_field(const char *k, size_t n)
{
    unsigned i;
    for (i = 0; i < ew_bytes_fields_count; ++i) {
        if (strlen(ew_bytes_fields[i]) == n && memcmp(ew_bytes_fields[i], k, n) == 0) {
            return 1;
        }
    }
    return 0;
}

static int fix_item(ncbor_r *r, ncbor_w *w, int as_bytes, int depth)
{
    const int m = major_of(r);
    uint64_t cnt, i;
    const char *s;
    size_t len;

    if (depth > MAX_DEPTH || m < 0) {
        return -1;
    }
    if (m == 5) {
        if (ncbor_r_map(r, &cnt) != 0) {
            return -1;
        }
        ncbor_w_map(w, cnt);
        for (i = 0; i < cnt; ++i) {
            int kb = 0;
            if (major_of(r) == 2 || major_of(r) == 3) {
                if (ew_r_str(r, &s, &len) != 0) {
                    return -1;
                }
                ncbor_w_textn(w, s, len);
                kb = is_bytes_field(s, len);
            } else {
                const size_t st = r->pos;           /* 整數鍵等：原樣 */
                if (ncbor_r_skip(r) != 0) {
                    return -1;
                }
                ncbor_w_raw(w, r->p + st, r->pos - st);
            }
            if (fix_item(r, w, kb, depth + 1) != 0) {
                return -1;
            }
        }
        return 0;
    }
    if (m == 4) {
        if (ncbor_r_array(r, &cnt) != 0) {
            return -1;
        }
        ncbor_w_array(w, cnt);
        for (i = 0; i < cnt; ++i) {
            if (fix_item(r, w, as_bytes, depth + 1) != 0) {
                return -1;
            }
        }
        return 0;
    }
    if (m == 2 || m == 3) {
        if (ew_r_str(r, &s, &len) != 0) {
            return -1;
        }
        if (as_bytes) {
            ncbor_w_bytes(w, (const uint8_t *)s, len);
        } else {
            ncbor_w_textn(w, s, len);
        }
        return 0;
    }
    {
        const size_t st = r->pos;                   /* 整數、浮點、布林、null：原樣複製 */
        if (ncbor_r_skip(r) != 0) {
            return -1;
        }
        ncbor_w_raw(w, r->p + st, r->pos - st);
    }
    return 0;
}

int ew_cbor_text_fix(const uint8_t *in, size_t n, uint8_t *out, size_t cap, size_t *outlen)
{
    ncbor_r r;
    ncbor_w w;

    ncbor_r_init(&r, in, n);
    ncbor_w_init(&w, out, cap);
    if (fix_item(&r, &w, 0, 0) != 0 || r.err || w.overflow) {
        return -1;
    }
    *outlen = w.len;
    return 0;
}

int ew_cbor_map_find(const uint8_t *m, size_t n, const char *key, const uint8_t **v, size_t *vlen)
{
    ncbor_r r;
    uint64_t pairs, i;
    const size_t klen = strlen(key);

    if (m == NULL || n == 0) {
        return -1;
    }
    ncbor_r_init(&r, m, n);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *s;
        size_t len;
        size_t st;
        int hit = 0;
        if (major_of(&r) == 2 || major_of(&r) == 3) {
            if (ew_r_str(&r, &s, &len) != 0) {
                return -1;
            }
            hit = len == klen && memcmp(s, key, klen) == 0;
        } else if (ncbor_r_skip(&r) != 0) {
            return -1;
        }
        st = r.pos;
        if (ncbor_r_skip(&r) != 0) {
            return -1;
        }
        if (hit) {
            *v = m + st;
            *vlen = r.pos - st;
            return 0;
        }
    }
    return -1;
}

/* A copy of the map with `key` set (an entry it had is replaced): to the text `text`, or to the CBOR item `val`; with neither the key is taken out. m NULL or n 0 = an empty map. */
static int map_set(const uint8_t *m, size_t n, const char *key, size_t klen, const char *text, const uint8_t *val, size_t val_len, uint8_t *out, size_t cap, size_t *outlen)
{
    ncbor_r r;
    ncbor_w w;
    uint64_t pairs = 0, i, keep = 0;

    memset(&r, 0, sizeof(r));
    ncbor_w_init(&w, out, cap);
    if (m != NULL && n != 0) {
        ncbor_r_init(&r, m, n);
        if (ncbor_r_map(&r, &pairs) != 0) {
            return -1;
        }
        /* 先數要留的對數 */
        for (i = 0; i < pairs; ++i) {
            const char *s;
            size_t len;
            if (ew_r_str(&r, &s, &len) != 0 || ncbor_r_skip(&r) != 0) {
                return -1;
            }
            if (!(len == klen && memcmp(s, key, klen) == 0)) {
                ++keep;
            }
        }
    }
    ncbor_w_map(&w, keep + (text != NULL || val != NULL ? 1u : 0u));
    if (m != NULL && n != 0) {
        ncbor_r_init(&r, m, n);
        (void)ncbor_r_map(&r, &pairs);
        for (i = 0; i < pairs; ++i) {
            const char *s;
            size_t len, st;
            if (ew_r_str(&r, &s, &len) != 0) {
                return -1;
            }
            st = r.pos;
            if (ncbor_r_skip(&r) != 0) {
                return -1;
            }
            if (!(len == klen && memcmp(s, key, klen) == 0)) {
                ncbor_w_textn(&w, s, len);
                ncbor_w_raw(&w, m + st, r.pos - st);
            }
        }
    }
    if (text != NULL || val != NULL) {
        ncbor_w_textn(&w, key, klen);
        if (text != NULL) {
            ncbor_w_text(&w, text);
        } else {
            ncbor_w_raw(&w, val, val_len);
        }
    }
    if (r.err || w.overflow) {
        return -1;
    }
    *outlen = w.len;
    return 0;
}

int ew_cbor_map_set_text(const uint8_t *m, size_t n, const char *key, const char *val, uint8_t *out, size_t cap, size_t *outlen)
{
    return map_set(m, n, key, strlen(key), val, NULL, 0u, out, cap, outlen);
}

int ew_cbor_map_set(const uint8_t *m, size_t n, const char *key, size_t klen, const uint8_t *val, size_t val_len, uint8_t *out, size_t cap, size_t *outlen)
{
    return map_set(m, n, key, klen, NULL, val, val_len, out, cap, outlen);
}

/* ---- 規格條件（和 hub/directory.py 的 match_where 同一套：值相等；值是 map 時支援 min／max／has） */

static int val_eq(const uint8_t *a, size_t an, const uint8_t *b, size_t bn)
{
    ncbor_r ra, rb;
    const int ma = an ? (int)(a[0] >> 5) : -1, mb = bn ? (int)(b[0] >> 5) : -1;
    ncbor_r_init(&ra, a, an);
    ncbor_r_init(&rb, b, bn);
    if ((ma == 2 || ma == 3) && (mb == 2 || mb == 3)) {
        const char *s, *t;
        size_t sl, tl;
        if (ew_r_str(&ra, &s, &sl) != 0 || ew_r_str(&rb, &t, &tl) != 0) {
            return 0;
        }
        return sl == tl && memcmp(s, t, sl) == 0;
    }
    if ((ma == 0 || ma == 1) && (mb == 0 || mb == 1)) {
        int64_t x, y;
        return ncbor_r_int(&ra, &x) == 0 && ncbor_r_int(&rb, &y) == 0 && x == y;
    }
    return an == bn && memcmp(a, b, an) == 0;
}

static int num_of(const uint8_t *v, size_t n, double *out)
{
    ncbor_r r;
    ncbor_r_init(&r, v, n);
    return ncbor_r_num(&r, out);
}

int ew_where_match(const uint8_t *spec, size_t spec_len, const uint8_t *where, size_t where_len)
{
    ncbor_r r;
    uint64_t pairs, i;

    if (where == NULL || where_len == 0) {
        return 1;
    }
    ncbor_r_init(&r, where, where_len);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return 0;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t klen, cst;
        char key[40];
        const uint8_t *sv;
        size_t svn;
        if (ew_r_str(&r, &k, &klen) != 0 || klen >= sizeof(key)) {
            return 0;
        }
        memcpy(key, k, klen);
        key[klen] = '\0';
        cst = r.pos;
        if (ncbor_r_skip(&r) != 0) {
            return 0;
        }
        if (ew_cbor_map_find(spec, spec_len, key, &sv, &svn) != 0) {
            return 0;
        }
        if (where[cst] >> 5 == 5) {                  /* 條件是 map：min／max／has */
            ncbor_r c;
            uint64_t cn, j;
            ncbor_r_init(&c, where + cst, r.pos - cst);
            if (ncbor_r_map(&c, &cn) != 0) {
                return 0;
            }
            for (j = 0; j < cn; ++j) {
                const char *op;
                size_t oplen, vst;
                if (ew_r_str(&c, &op, &oplen) != 0) {
                    return 0;
                }
                vst = c.pos;
                if (ncbor_r_skip(&c) != 0) {
                    return 0;
                }
                if (oplen == 3 && (memcmp(op, "min", 3) == 0 || memcmp(op, "max", 3) == 0)) {
                    double have, arg;
                    if (num_of(sv, svn, &have) != 0 || num_of(where + cst + vst, c.pos - vst, &arg) != 0) {
                        return 0;
                    }
                    if ((op[1] == 'i' && !(have >= arg)) || (op[1] == 'a' && !(have <= arg))) {
                        return 0;
                    }
                } else if (oplen == 3 && memcmp(op, "has", 3) == 0) {
                    ncbor_r l;
                    uint64_t ln, q;
                    int found = 0;
                    if (sv[0] >> 5 != 4) {
                        return 0;
                    }
                    ncbor_r_init(&l, sv, svn);
                    if (ncbor_r_array(&l, &ln) != 0) {
                        return 0;
                    }
                    for (q = 0; q < ln; ++q) {
                        const size_t est = l.pos;
                        if (ncbor_r_skip(&l) != 0) {
                            return 0;
                        }
                        if (val_eq(sv + est, l.pos - est, where + cst + vst, c.pos - vst)) {
                            found = 1;
                        }
                    }
                    if (!found) {
                        return 0;
                    }
                } else {
                    return 0;
                }
            }
        } else if (!val_eq(sv, svn, where + cst, r.pos - cst)) {
            return 0;
        }
    }
    return 1;
}
