/* Prints the small icons the way each consumer sees them, one line per row: "<consumer> <icon> <state> <row index> <row>".
 * "c" is the NULL-terminated C arrays of build/rt_embed.c (what the status bar draws), "lua" is weave.icon_art after the generated built-in chunk ran (what weave.ui draws).
 * tests/test_icons_art.py compares both with the .art files in runtime/icons: the one definition. */
#include <lauxlib.h>
#include <lua.h>
#include <stdio.h>
#include <stddef.h>

extern const char rt_icons_bc[];
extern const size_t rt_icons_len;
extern const char *const rt_icon_bell_default[];
extern const char *const rt_icon_wifi_good[], *const rt_icon_wifi_fair[], *const rt_icon_wifi_weak[], *const rt_icon_wifi_none[], *const rt_icon_wifi_sleep[], *const rt_icon_wifi_borrow[];

static void print_c(const char *icon, const char *state, const char *const *rows)
{
    int i;
    for (i = 0; rows[i] != NULL; ++i) {
        printf("c %s %s %d %s\n", icon, state, i, rows[i]);
    }
}

int main(void)
{
    lua_State *L = luaL_newstate();

    print_c("bell", "default", rt_icon_bell_default);
    print_c("wifi", "good", rt_icon_wifi_good);
    print_c("wifi", "fair", rt_icon_wifi_fair);
    print_c("wifi", "weak", rt_icon_wifi_weak);
    print_c("wifi", "none", rt_icon_wifi_none);
    print_c("wifi", "sleep", rt_icon_wifi_sleep);
    print_c("wifi", "borrow", rt_icon_wifi_borrow);
    lua_newtable(L);                                                     /* weave */
    if (luaL_loadbufferx(L, rt_icons_bc, rt_icons_len, "=icons", "b") != LUA_OK) {
        fprintf(stderr, "%s\n", lua_tostring(L, -1));
        return 1;
    }
    lua_pushvalue(L, -2);
    if (lua_pcall(L, 1, 0, 0) != LUA_OK) {
        fprintf(stderr, "%s\n", lua_tostring(L, -1));
        return 1;
    }
    lua_getfield(L, -1, "icon_art");
    lua_pushnil(L);
    while (lua_next(L, -2) != 0) {                                       /* icon -> { state -> { rows } } */
        const char *icon = lua_tostring(L, -2);
        lua_pushnil(L);
        while (lua_next(L, -2) != 0) {
            const char *state = lua_tostring(L, -2);
            size_t n = lua_rawlen(L, -1), i;
            for (i = 1; i <= n; ++i) {
                lua_rawgeti(L, -1, (lua_Integer)i);
                printf("lua %s %s %d %s\n", icon, state, (int)i - 1, lua_tostring(L, -1));
                lua_pop(L, 1);
            }
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }
    lua_close(L);
    return 0;
}
