#include "wcbor.h"

#include <lauxlib.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define MAX_DEPTH 32

void wbuf_free(wbuf *b)
{
    free(b->p);
    b->p = NULL;
    b->n = b->cap = 0;
}

static int wbuf_put(wbuf *b, const void *d, size_t n)
{
    if (b->max != 0 && (n > b->max || b->n > b->max - n)) {
        b->full = 1;
        return 0;
    }
    if (b->n + n > b->cap) {
        size_t nc = b->cap ? b->cap : 256;
        uint8_t *np;
        while (nc < b->n + n) {
            nc *= 2;
        }
        np = (uint8_t *)realloc(b->p, nc);
        if (np == NULL) {
            return 0;
        }
        b->p = np;
        b->cap = nc;
    }
    memcpy(b->p + b->n, d, n);
    b->n += n;
    return 1;
}

static int put_head(wbuf *b, int major, uint64_t v)
{
    uint8_t h[9];
    size_t n;
    if (v < 24) {
        h[0] = (uint8_t)((major << 5) | v);
        n = 1;
    } else if (v < 0x100) {
        h[0] = (uint8_t)((major << 5) | 24);
        h[1] = (uint8_t)v;
        n = 2;
    } else if (v < 0x10000) {
        h[0] = (uint8_t)((major << 5) | 25);
        h[1] = (uint8_t)(v >> 8);
        h[2] = (uint8_t)v;
        n = 3;
    } else if (v < 0x100000000ULL) {
        h[0] = (uint8_t)((major << 5) | 26);
        h[1] = (uint8_t)(v >> 24);
        h[2] = (uint8_t)(v >> 16);
        h[3] = (uint8_t)(v >> 8);
        h[4] = (uint8_t)v;
        n = 5;
    } else {
        int i;
        h[0] = (uint8_t)((major << 5) | 27);
        for (i = 0; i < 8; ++i) {
            h[1 + i] = (uint8_t)(v >> (56 - 8 * i));
        }
        n = 9;
    }
    return wbuf_put(b, h, n);
}

static const char *enc(lua_State *L, int idx, wbuf *b, int depth)
{
    idx = lua_absindex(L, idx);
    if (depth > MAX_DEPTH) {
        return "巢狀太深（可能有循環引用）";
    }
    if (!lua_checkstack(L, 4)) {             /* a table keeps a key and a value on the stack while its inside is encoded: two slots a level, and a C function is promised twenty in all */
        return "巢狀太深（Lua 的堆疊不夠）";
    }
    lua_meter(L, 1);
    switch (lua_type(L, idx)) {
    case LUA_TNIL:
        return wbuf_put(b, "\xf6", 1) ? "" : NULL;
    case LUA_TBOOLEAN:
        return wbuf_put(b, lua_toboolean(L, idx) ? "\xf5" : "\xf4", 1) ? "" : NULL;
    case LUA_TNUMBER:
        if (lua_isinteger(L, idx)) {
            lua_Integer v = lua_tointeger(L, idx);
            return (v >= 0 ? put_head(b, 0, (uint64_t)v) : put_head(b, 1, (uint64_t)(-1 - v))) ? "" : NULL;
        } else {
            double d = lua_tonumber(L, idx);
            uint64_t u;
            uint8_t h[9];
            int i;
            memcpy(&u, &d, 8);
            h[0] = 0xfb;
            for (i = 0; i < 8; ++i) {
                h[1 + i] = (uint8_t)(u >> (56 - 8 * i));
            }
            return wbuf_put(b, h, 9) ? "" : NULL;
        }
    case LUA_TSTRING: {
        size_t n;
        const char *s = lua_tolstring(L, idx, &n);
        lua_meter(L, n / 64u);
        return (put_head(b, 2, n) && wbuf_put(b, s, n)) ? "" : NULL;
    }
    case LUA_TTABLE: {
        lua_Integer len = (lua_Integer)lua_rawlen(L, idx);
        lua_Integer count = 0;
        const char *err;
        lua_pushnil(L);
        while (lua_next(L, idx) != 0) {
            ++count;
            lua_pop(L, 1);
        }
        if (len > 0 && count == len) {
            lua_Integer i;
            if (!put_head(b, 4, (uint64_t)len)) {
                return NULL;
            }
            for (i = 1; i <= len; ++i) {
                lua_rawgeti(L, idx, i);
                err = enc(L, -1, b, depth + 1);
                lua_pop(L, 1);
                if (err == NULL || *err != '\0') {
                    return err;
                }
            }
            return "";
        }
        if (!put_head(b, 5, (uint64_t)count)) {
            return NULL;
        }
        lua_pushnil(L);
        while (lua_next(L, idx) != 0) {
            int kt = lua_type(L, -2);
            if (kt != LUA_TSTRING && !(kt == LUA_TNUMBER && lua_isinteger(L, -2))) {
                lua_pop(L, 2);
                return "table 的 key 只能是字串或整數";
            }
            if (kt == LUA_TSTRING) {
                size_t n;
                const char *s = lua_tolstring(L, -2, &n);
                if (!(put_head(b, 3, n) && wbuf_put(b, s, n))) {
                    lua_pop(L, 2);
                    return NULL;
                }
            } else {
                lua_Integer v = lua_tointeger(L, -2);
                if (!(v >= 0 ? put_head(b, 0, (uint64_t)v) : put_head(b, 1, (uint64_t)(-1 - v)))) {
                    lua_pop(L, 2);
                    return NULL;
                }
            }
            err = enc(L, -1, b, depth + 1);
            lua_pop(L, 1);
            if (err == NULL || *err != '\0') {
                lua_pop(L, 1);
                return err;
            }
        }
        return "";
    }
    default:
        return "不能編碼的型別（function、userdata、thread 不能送給 Hub）";
    }
}

const char *wcbor_encode(lua_State *L, int idx, wbuf *b)
{
    const char *r = enc(L, idx, b, 0);
    if (r == NULL) {
        return NULL;
    }
    return *r == '\0' ? "" : r;
}

/* ---- decode ---------------------------------------------------------------- */

typedef struct {
    const uint8_t *p;
    size_t n, i;
} rd;

static const char *dec(lua_State *L, rd *r, int depth);

static const char *read_arg(rd *r, int info, uint64_t *out)
{
    int extra, k;
    if (info < 24) {
        *out = (uint64_t)info;
        return NULL;
    }
    if (info > 27) {
        return "不支援的長度編碼";
    }
    extra = 1 << (info - 24);
    if (r->i + (size_t)extra > r->n) {
        return "資料被截斷";
    }
    *out = 0;
    for (k = 0; k < extra; ++k) {
        *out = (*out << 8) | r->p[r->i + (size_t)k];
    }
    r->i += (size_t)extra;
    return NULL;
}

static double half_to_double(uint16_t h)
{
    int e = (h >> 10) & 0x1f, m = h & 0x3ff;
    double v;
    if (e == 0) {
        v = ldexp((double)m, -24);
    } else if (e != 31) {
        v = ldexp((double)(m + 1024), e - 25);
    } else {
        v = m ? NAN : INFINITY;
    }
    return (h & 0x8000) ? -v : v;
}

static const char *dec(lua_State *L, rd *r, int depth)
{
    uint8_t ib;
    int major, info;
    uint64_t arg;
    const char *err;

    if (depth > MAX_DEPTH) {
        return "巢狀太深";
    }
    if (r->i >= r->n) {
        return "資料被截斷";
    }
    luaL_checkstack(L, 4, "cbor");
    ib = r->p[r->i++];
    major = ib >> 5;
    info = ib & 0x1f;
    switch (major) {
    case 0:
        if ((err = read_arg(r, info, &arg)) != NULL) {
            return err;
        }
        if (arg > (uint64_t)INT64_MAX) {
            lua_pushnumber(L, (lua_Number)arg);
        } else {
            lua_pushinteger(L, (lua_Integer)arg);
        }
        return NULL;
    case 1:
        if ((err = read_arg(r, info, &arg)) != NULL) {
            return err;
        }
        if (arg > (uint64_t)INT64_MAX) {
            lua_pushnumber(L, -1.0 - (lua_Number)arg);
        } else {
            lua_pushinteger(L, -1 - (lua_Integer)arg);
        }
        return NULL;
    case 2:
    case 3:
        if ((err = read_arg(r, info, &arg)) != NULL) {
            return err;
        }
        if (arg > r->n - r->i) {
            return "資料被截斷";
        }
        lua_pushlstring(L, (const char *)r->p + r->i, (size_t)arg);
        r->i += (size_t)arg;
        return NULL;
    case 4: {
        uint64_t k;
        if ((err = read_arg(r, info, &arg)) != NULL) {
            return err;
        }
        if (arg > r->n - r->i) {
            return "array 長度超過剩餘資料";
        }
        lua_createtable(L, (int)arg, 0);
        for (k = 1; k <= arg; ++k) {
            if ((err = dec(L, r, depth + 1)) != NULL) {
                return err;
            }
            lua_rawseti(L, -2, (lua_Integer)k);
        }
        return NULL;
    }
    case 5: {
        uint64_t k;
        if ((err = read_arg(r, info, &arg)) != NULL) {
            return err;
        }
        if (arg > r->n - r->i) {
            return "map 長度超過剩餘資料";
        }
        lua_createtable(L, 0, (int)arg);
        for (k = 0; k < arg; ++k) {
            if ((err = dec(L, r, depth + 1)) != NULL) {
                return err;
            }
            if ((err = dec(L, r, depth + 1)) != NULL) {
                return err;
            }
            lua_rawset(L, -3);
        }
        return NULL;
    }
    case 7:
        if (info == 20 || info == 21) {
            lua_pushboolean(L, info == 21);
            return NULL;
        }
        if (info == 22) {
            lua_pushnil(L);
            return NULL;
        }
        if (info == 25) {
            if (r->i + 2 > r->n) {
                return "資料被截斷";
            }
            lua_pushnumber(L, half_to_double((uint16_t)((r->p[r->i] << 8) | r->p[r->i + 1])));
            r->i += 2;
            return NULL;
        }
        if (info == 26) {
            uint32_t u;
            float f;
            if (r->i + 4 > r->n) {
                return "資料被截斷";
            }
            u = ((uint32_t)r->p[r->i] << 24) | ((uint32_t)r->p[r->i + 1] << 16) | ((uint32_t)r->p[r->i + 2] << 8) |
                r->p[r->i + 3];
            memcpy(&f, &u, 4);
            lua_pushnumber(L, (lua_Number)f);
            r->i += 4;
            return NULL;
        }
        if (info == 27) {
            uint64_t u = 0;
            double d;
            int k;
            if (r->i + 8 > r->n) {
                return "資料被截斷";
            }
            for (k = 0; k < 8; ++k) {
                u = (u << 8) | r->p[r->i + (size_t)k];
            }
            memcpy(&d, &u, 8);
            lua_pushnumber(L, d);
            r->i += 8;
            return NULL;
        }
        return "不支援的 simple value";
    default:
        return "不支援 tag";
    }
}

const char *wcbor_decode(lua_State *L, const uint8_t *p, size_t n, size_t *used)
{
    rd r;
    const char *err;
    r.p = p;
    r.n = n;
    r.i = 0;
    err = dec(L, &r, 0);
    if (err == NULL) {
        *used = r.i;
    }
    return err;
}

/* Goes past one value of any depth, with nothing but a count of the values that are still to come: every turn of the loop takes a byte, and a length is never more than the bytes that are left. */
static int skip(rd *r)
{
    uint64_t left = 1, arg;

    while (left > 0u) {
        int major, info;

        if (r->i >= r->n) {
            return -1;
        }
        major = r->p[r->i] >> 5;
        info = r->p[r->i++] & 0x1f;
        if (major == 6 || read_arg(r, info, &arg) != NULL) {        /* also a simple value: its argument is the number itself */
            return -1;
        }
        --left;
        if (major >= 2 && major <= 5) {
            if (arg > r->n - r->i) {
                return -1;
            }
            if (major <= 3) {
                r->i += (size_t)arg;
            } else {
                left += major == 4 ? arg : 2u * arg;
            }
        }
    }
    return 0;
}

/* The text or byte string that comes next is s (1), something else (0; the reader is past it), or not to be read (-1) */
static int next_is(rd *r, const char *s)
{
    const size_t at = r->i, len = strlen(s);
    rd t = *r;
    uint64_t n;

    if (skip(r) != 0) {
        return -1;
    }
    ++t.i;
    return (r->p[at] >> 5 == 2 || r->p[at] >> 5 == 3) && read_arg(&t, r->p[at] & 0x1f, &n) == NULL && n == len && memcmp(r->p + t.i, s, len) == 0;
}

int wcbor_reply_id(const uint8_t *p, size_t n, int64_t *id)
{
    rd r;
    uint64_t count, v;
    int is_reply = 0, has_id = 0;

    r.p = p;
    r.n = n;
    r.i = 1;
    if (n == 0u || p[0] >> 5 != 5 || read_arg(&r, p[0] & 0x1f, &count) != NULL) {
        return 0;
    }
    for (; count > 0u && !(is_reply && has_id); --count) {
        const size_t key = r.i;
        rd k = r;
        int hit = next_is(&r, "op");

        if (hit < 0) {
            return 0;
        }
        if (hit) {
            hit = next_is(&r, "reply");
            if (hit <= 0) {
                return 0;
            }
            is_reply = 1;
            continue;
        }
        k.i = key;
        if (next_is(&k, "id") == 1) {
            if (r.i >= n || p[r.i] >> 5 != 0) {
                return 0;
            }
            ++r.i;
            if (read_arg(&r, p[r.i - 1u] & 0x1f, &v) != NULL || v > (uint64_t)INT64_MAX) {
                return 0;
            }
            *id = (int64_t)v;
            has_id = 1;
        } else if (skip(&r) != 0) {
            return 0;
        }
    }
    return is_reply && has_id;
}
