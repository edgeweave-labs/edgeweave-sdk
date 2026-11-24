/* luastrip：把一個 Lua 原始檔編成「去掉除錯資訊」的位元碼，寫到 stdout。建置時用（runtime/embed.py 呼叫），不進任何映像。
 * 用法：luastrip <檔案.lua>
 * 位元碼的格式只看 Instruction／lua_Integer／lua_Number 的大小（都是 4／8／8），不看指標寬度，所以主機（64 位元）編出來的檔，裝置（32 位元）一樣讀得進去。 */
#include <stdio.h>
#include <stdlib.h>

#include "lauxlib.h"
#include "lua.h"

static int writer(lua_State *L, const void *p, size_t sz, void *ud)
{
    (void)L;
    return fwrite(p, 1, sz, (FILE *)ud) != sz;
}

int main(int argc, char **argv)
{
    lua_State *L;
    if (argc != 2) {
        fprintf(stderr, "用法：luastrip <檔案.lua>\n");
        return 2;
    }
    L = luaL_newstate();
    if (L == NULL) {
        fprintf(stderr, "luastrip：配不到記憶體\n");
        return 1;
    }
    if (luaL_loadfile(L, argv[1]) != LUA_OK) {
        fprintf(stderr, "luastrip：%s\n", lua_tostring(L, -1));
        return 1;
    }
    if (lua_dump(L, writer, stdout, 1) != 0 || fflush(stdout) != 0) {
        fprintf(stderr, "luastrip：寫出失敗\n");
        return 1;
    }
    lua_close(L);
    return 0;
}
