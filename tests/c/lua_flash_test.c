/* The built-in libraries run from where they are linked (flash on a device): loading a chunk in mode "B" takes no copy of its code (deps/lua/VERSION.md, "our changes").
 * Prints "ok" and, per chunk, the bytes a load takes with the code copied and with the code in place. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#define CHUNK(name) extern const char rt_##name##_bc[]; extern const size_t rt_##name##_len
CHUNK(weave); CHUNK(nav); CHUNK(layout); CHUNK(layout_panels); CHUNK(ui); CHUNK(ui_keyboard);

static size_t used;
static int bad;
#define CHECK(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); bad = 1; } } while (0)

static void *count(void *ud, void *p, size_t o, size_t n)
{
    (void)ud;
    used += n - (p != NULL ? o : 0);
    if (n == 0) { free(p); return NULL; }
    return realloc(p, n);
}

static size_t take(const char *bc, size_t len, const char *mode, int *rc)
{
    size_t before, after;
    lua_State *L = lua_newstate(count, NULL);

    lua_gc(L, LUA_GCSTOP);
    before = used;
    *rc = luaL_loadbufferx(L, bc, len, "=t", mode);
    after = used;
    lua_gc(L, LUA_GCCOLLECT);
    lua_close(L);
    CHECK(used == 0);                                       /* and what was never allocated is not freed */
    return after - before;
}

static void chunk(const char *name, const char *bc, size_t len)
{
    int a, b;
    const size_t copied = take(bc, len, "b", &a), in_place = take(bc, len, "B", &b);

    CHECK(((size_t)bc & 3u) == 0);
    CHECK(a == LUA_OK && b == LUA_OK);
    printf("%s %zu %zu\n", name, copied, in_place);
}

static const char *run(const char *bc, size_t len, const char *mode)
{
    static char out[160];
    lua_State *L = lua_newstate(count, NULL);

    luaL_requiref(L, "_G", luaopen_base, 1);
    if (luaL_loadbufferx(L, bc, len, "=t", mode) != LUA_OK || lua_pcall(L, 0, 1, 0) != LUA_OK) {
        snprintf(out, sizeof out, "error: %s", lua_tostring(L, -1));
    } else {
        lua_gc(L, LUA_GCCOLLECT);
        lua_call(L, 0, 1);
        snprintf(out, sizeof out, "%s", lua_tostring(L, -1));
    }
    lua_close(L);
    return out;
}

typedef struct { char b[4096]; size_t n; } buf;
static int put(lua_State *L, const void *p, size_t n, void *ud) { buf *o = (buf *)ud; (void)L; memcpy(o->b + o->n, p, n); o->n += n; return 0; }

int main(void)
{
    static const char src[] = "local up = 41\nlocal function f(n) if n == 0 then return up + 1 end return f(n - 1) end\nreturn function() return tostring(f(5)) .. 'x' end";
    static _Alignas(8) buf d;
    lua_State *L = luaL_newstate();

    chunk("weave", rt_weave_bc, rt_weave_len);
    chunk("nav", rt_nav_bc, rt_nav_len);
    chunk("layout", rt_layout_bc, rt_layout_len);
    chunk("layout_panels", rt_layout_panels_bc, rt_layout_panels_len);
    chunk("ui", rt_ui_bc, rt_ui_len);
    chunk("ui_keyboard", rt_ui_keyboard_bc, rt_ui_keyboard_len);

    CHECK(luaL_loadstring(L, src) == LUA_OK && lua_dump(L, put, &d, 1) == 0);
    lua_close(L);
    CHECK(strcmp(run(d.b, d.n, "b"), "42x") == 0);
    CHECK(strcmp(run(d.b, d.n, "B"), "42x") == 0);
    CHECK(strncmp(run(d.b, d.n / 2, "B"), "error: ", 7) == 0);              /* cut short: refused, not run past its end */
    CHECK(strncmp(run(src, sizeof src - 1, "B"), "error: ", 7) == 0);       /* "B" is for binary chunks only */
    CHECK(strncmp(run(d.b, d.n, "t"), "error: ", 7) == 0);
    CHECK(used == 0);
    puts(bad ? "failed" : "ok");
    return bad;
}
