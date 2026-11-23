/* weave-rt：app 執行器。Lua 5.4（沙箱）＋ weave 模組。
 *
 * 和 Hub 的溝通（P1，app 放在 Hub 上跑時的實作細節）：stdin／stdout 的行式訊息，
 * 每行是 CBOR map 的十六進位字串。Hub→app：init、data、reply、lost、quit；
 * app→Hub：call、subscribe、log、error。
 * 沙箱：不開 io、os、package、debug、utf8；移除 dofile／loadfile／load／collectgarbage，print 改成 weave.log；
 * require 是沙箱自己的版本：weave 之外，點分名稱對應 app 目錄裡的 <a/b>.lua（見 sandbox_require）；
 * 每一輪事件處理有 CPU 時間上限、整個 state 有記憶體上限。
 */
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700          /* realpath */
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "wcbor.h"

extern const char rt_weave_src[];
extern const size_t rt_weave_len;
extern const char rt_layout_src[];
extern const size_t rt_layout_len;
extern const char rt_layout_panels_src[];
extern const size_t rt_layout_panels_len;
extern const char rt_layout_photo_half_src[];
extern const size_t rt_layout_photo_half_len;
extern const char rt_forecast_src[];
extern const size_t rt_forecast_len;

#define MEM_LIMIT (64u * 1024u * 1024u)
#define DEFAULT_CPU_BUDGET_S 2.0
#define MAX_LINE (32u * 1024u * 1024u)

static size_t g_mem = 0;
static int g_quit = 0;
static double g_turn_start = 0.0;
static double g_budget = DEFAULT_CPU_BUDGET_S;
static const char *g_app_path = NULL;
static char g_app_root[PATH_MAX];  /* app 目錄的真實路徑（main.lua 所在）；require 只讀這底下的檔案 */
#define MAX_MODULE_BYTES (4L * 1024L * 1024L)
static int g_virtual = 0;          /* --virtual-clock：時間只在 Hub 送 advance 時前進（測試用，不等真的時間） */
static double g_vnow = 0.0;

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void *limited_alloc(void *ud, void *ptr, size_t osize, size_t nsize)
{
    (void)ud;
    if (nsize == 0) {
        if (ptr != NULL) {
            g_mem -= osize;
        }
        free(ptr);
        return NULL;
    }
    if (ptr == NULL) {
        osize = 0;
    }
    if (nsize > osize && g_mem + (nsize - osize) > MEM_LIMIT) {
        return NULL;
    }
    ptr = realloc(ptr, nsize);
    if (ptr != NULL) {
        g_mem = g_mem - osize + nsize;
    }
    return ptr;
}

static void budget_hook(lua_State *L, lua_Debug *ar)
{
    (void)ar;
    if (now_s() - g_turn_start > g_budget) {
        luaL_error(L, "app 執行太久沒有讓出（超過 CPU 時間上限，無窮迴圈？）");
    }
}

/* ---- 輸出：一行一則 ---------------------------------------------------------- */

static void emit(const uint8_t *p, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    size_t i;
    for (i = 0; i < n; ++i) {
        fputc(hex[p[i] >> 4], stdout);
        fputc(hex[p[i] & 15], stdout);
    }
    fputc('\n', stdout);
    fflush(stdout);
}

static int p_send(lua_State *L)
{
    wbuf b = {NULL, 0, 0};
    const char *err;
    luaL_checktype(L, 1, LUA_TTABLE);
    err = wcbor_encode(L, 1, &b);
    if (err == NULL) {
        wbuf_free(&b);
        return luaL_error(L, "記憶體不足");
    }
    if (*err != '\0') {
        wbuf_free(&b);
        return luaL_error(L, "不能送出：%s", err);
    }
    emit(b.p, b.n);
    wbuf_free(&b);
    return 0;
}

static int p_now(lua_State *L)
{
    lua_pushnumber(L, g_virtual ? g_vnow : now_s());
    return 1;
}

/* P.set_now(t)：只有 --virtual-clock 時有效；時間只能往前 */
static int p_set_now(lua_State *L)
{
    double t = luaL_checknumber(L, 1);
    if (!g_virtual) {
        return luaL_error(L, "不是 --virtual-clock 模式，不能撥時鐘");
    }
    if (t < g_vnow) {
        return luaL_error(L, "時鐘不能倒退");
    }
    g_vnow = t;
    return 0;
}

static int p_is_virtual(lua_State *L)
{
    lua_pushboolean(L, g_virtual);
    return 1;
}

static int p_quit(lua_State *L)
{
    (void)L;
    g_quit = 1;
    return 0;
}

/* 讀整個檔案到 malloc 的緩衝；失敗回 NULL 並把原因放進 *why。上限 MAX_MODULE_BYTES。 */
static char *read_whole_file(const char *path, size_t *len, const char **why)
{
    FILE *f = fopen(path, "rb");
    long n;
    char *buf;
    if (f == NULL) {
        *why = "讀不到";
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0 || n > MAX_MODULE_BYTES) {
        fclose(f);
        *why = "檔案太大";
        return NULL;
    }
    buf = (char *)malloc((size_t)n + 1);
    if (buf == NULL || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(buf);
        *why = "讀取失敗";
        return NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return buf;
}

/* P.app()：把 main.lua 編譯成函式（只收文字，不收 bytecode） */
static int p_app(lua_State *L)
{
    size_t n = 0;
    const char *why = NULL;
    char *buf = read_whole_file(g_app_path, &n, &why);
    int rc;
    if (buf == NULL) {
        lua_pushnil(L);
        lua_pushfstring(L, "%s %s", why, g_app_path);
        return 2;
    }
    rc = luaL_loadbufferx(L, buf, n, "=main.lua", "t");
    free(buf);
    if (rc != LUA_OK) {
        lua_pushnil(L);
        lua_insert(L, -2);
        return 2;
    }
    return 1;
}

/* 模組名稱只收「用點分隔的英數字、底線、減號」：點對應目錄分隔，所以空段（.. 或頭尾的點）、斜線、冒號都不合法 */
static int module_name_ok(const char *name)
{
    const char *p;
    int seg = 0;
    if (*name == '\0') {
        return 0;
    }
    for (p = name; *p != '\0'; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c == '.') {
            if (seg == 0) {
                return 0;
            }
            seg = 0;
        } else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
            ++seg;
        } else {
            return 0;
        }
    }
    return seg > 0;
}

/* require：weave 回內建模組；其餘依 app 目錄找 <a/b>.lua（名稱 a.b），每個 app（每個行程）只載入一次並快取。
 * 模組用和 main.lua 同一個沙箱環境（同一份全域表）。解析後的真實路徑（連符號連結一起算）一定要在 app 目錄裡面。
 * 模組載入時不能等待（weave.sleep、呼叫能力方法會暫停協程）：請把這類事放進函式，載入後再由 main.lua 呼叫。 */
static int sandbox_require(lua_State *L)
{
    const char *name = luaL_checkstring(L, 1);
    char rel[PATH_MAX], path[PATH_MAX], real[PATH_MAX], chunk[PATH_MAX + 2];
    size_t root_len = strlen(g_app_root), i, n = 0;
    const char *why = NULL;
    char *buf;
    struct stat st;
    int rc;

    if (strcmp(name, "weave") == 0) {
        lua_getfield(L, LUA_REGISTRYINDEX, "weave.module");
        return 1;
    }
    if (!module_name_ok(name) || strlen(name) + 5 >= sizeof rel) {
        return luaL_error(L, "不合法的模組名稱 %s（只能用英數字、底線、減號，以點分隔目錄）", name);
    }
    lua_getfield(L, LUA_REGISTRYINDEX, "weave.modules");
    lua_getfield(L, -1, name);
    if (!lua_isnil(L, -1)) {
        if (lua_islightuserdata(L, -1)) {
            return luaL_error(L, "模組 %s 循環 require", name);
        }
        return 1;
    }
    lua_pop(L, 1);

    for (i = 0; name[i] != '\0'; ++i) {
        rel[i] = name[i] == '.' ? '/' : name[i];
    }
    memcpy(rel + i, ".lua", 5);
    if (root_len + 1 + strlen(rel) >= sizeof path) {
        return luaL_error(L, "模組路徑太長：%s", name);
    }
    snprintf(path, sizeof path, "%s/%s", g_app_root, rel);
    if (realpath(path, real) == NULL) {
        return luaL_error(L, "找不到模組 %s（%s）", name, rel);
    }
    if (strncmp(real, g_app_root, root_len) != 0 || real[root_len] != '/') {
        return luaL_error(L, "模組 %s 在 app 目錄之外，不能載入", name);
    }
    if (stat(real, &st) != 0 || !S_ISREG(st.st_mode)) {
        return luaL_error(L, "模組 %s 不是一般檔案", name);
    }
    buf = read_whole_file(real, &n, &why);
    if (buf == NULL) {
        return luaL_error(L, "模組 %s %s", name, why);
    }
    snprintf(chunk, sizeof chunk, "=%s", rel);
    rc = luaL_loadbufferx(L, buf, n, chunk, "t");
    free(buf);
    if (rc != LUA_OK) {
        return lua_error(L);
    }
    lua_pushlightuserdata(L, (void *)&g_app_root);      /* 載入中的標記，偵測循環 require */
    lua_setfield(L, -3, name);
    lua_pushstring(L, name);
    if (lua_pcall(L, 1, 1, 0) != LUA_OK) {
        lua_pushnil(L);                                  /* 失敗就清掉載入中標記，之後還能重試 */
        lua_setfield(L, -3, name);
        return lua_error(L);
    }
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        lua_pushboolean(L, 1);
    }
    lua_pushvalue(L, -1);
    lua_setfield(L, -3, name);
    return 1;
}

static void open_sandbox_libs(lua_State *L)
{
    static const luaL_Reg libs[] = {
        {"_G", luaopen_base}, {LUA_TABLIBNAME, luaopen_table}, {LUA_STRLIBNAME, luaopen_string},
        {LUA_MATHLIBNAME, luaopen_math}, {LUA_COLIBNAME, luaopen_coroutine}, {NULL, NULL},
    };
    static const char *const removed[] = {"dofile", "loadfile", "load", "loadstring", "collectgarbage", "print", NULL};
    const luaL_Reg *l;
    int i;
    for (l = libs; l->func; ++l) {
        luaL_requiref(L, l->name, l->func, 1);
        lua_pop(L, 1);
    }
    for (i = 0; removed[i] != NULL; ++i) {
        lua_pushnil(L);
        lua_setglobal(L, removed[i]);
    }
    lua_pushcfunction(L, sandbox_require);
    lua_setglobal(L, "require");
}

/* 載入內建的 Lua 檔並呼叫，回傳值留在堆疊上 */
static int run_embedded(lua_State *L, const char *src, size_t len, const char *name, int nargs)
{
    int base = lua_gettop(L) - nargs;
    if (luaL_loadbufferx(L, src, len, name, "t") != LUA_OK) {
        return 0;
    }
    lua_insert(L, base + 1);
    return lua_pcall(L, nargs, 1, 0) == LUA_OK;
}

static int hex_val(int c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static void emit_error_msg(lua_State *L, const char *where, const char *msg)
{
    lua_createtable(L, 0, 3);
    lua_pushstring(L, "error");
    lua_setfield(L, -2, "op");
    lua_pushstring(L, where);
    lua_setfield(L, -2, "where");
    lua_pushstring(L, msg);
    lua_setfield(L, -2, "msg");
    {
        wbuf b = {NULL, 0, 0};
        if (wcbor_encode(L, -1, &b) != NULL) {
            emit(b.p, b.n);
        }
        wbuf_free(&b);
    }
    lua_pop(L, 1);
}

/* 呼叫 weave.<fn>(arg？)；回傳 pcall 狀態，錯誤訊息留在堆疊頂 */
static int call_weave(lua_State *L, const char *fn, int has_arg)
{
    int argidx = has_arg ? lua_gettop(L) : 0;
    lua_getfield(L, LUA_REGISTRYINDEX, "weave.module");
    lua_getfield(L, -1, fn);
    lua_remove(L, -2);                       /* module 拿掉，函式在頂端 */
    if (has_arg) {
        lua_pushvalue(L, argidx);
    }
    g_turn_start = now_s();
    return lua_pcall(L, has_arg ? 1 : 0, 1, 0);
}

static void handle_line(lua_State *L, const char *line, size_t n)
{
    uint8_t *raw;
    size_t i, used;
    const char *err;
    int top = lua_gettop(L);
    if (n % 2 != 0) {
        emit_error_msg(L, "runtime", "收到奇數長度的十六進位");
        return;
    }
    raw = (uint8_t *)malloc(n / 2 + 1);
    if (raw == NULL) {
        return;
    }
    for (i = 0; i < n / 2; ++i) {
        int h = hex_val(line[2 * i]), l = hex_val(line[2 * i + 1]);
        if (h < 0 || l < 0) {
            free(raw);
            emit_error_msg(L, "runtime", "收到不是十六進位的資料");
            return;
        }
        raw[i] = (uint8_t)(h * 16 + l);
    }
    err = wcbor_decode(L, raw, n / 2, &used);
    free(raw);
    if (err != NULL) {
        emit_error_msg(L, "runtime", err);
        lua_settop(L, top);
        return;
    }
    if (call_weave(L, "_on_message", 1) != LUA_OK) {
        emit_error_msg(L, "runtime", lua_tostring(L, -1));
    }
    lua_settop(L, top);
}

static void tick(lua_State *L)
{
    int top = lua_gettop(L);
    if (call_weave(L, "_tick", 0) != LUA_OK) {
        emit_error_msg(L, "runtime", lua_tostring(L, -1));
    }
    lua_settop(L, top);
}

static int next_timeout_ms(lua_State *L)
{
    int top = lua_gettop(L), ms = -1;
    if (g_virtual) {
        return -1;                 /* 虛擬時鐘：只在 advance 時才有睡眠到期 */
    }
    if (call_weave(L, "_timeout", 0) == LUA_OK && lua_isnumber(L, -1)) {
        double d = lua_tonumber(L, -1) * 1000.0;
        ms = d > 3600000.0 ? 3600000 : (int)(d + 0.999);
    }
    lua_settop(L, top);
    return ms;
}

int main(int argc, char **argv)
{
    lua_State *L;
    char *buf = NULL;
    size_t blen = 0, bcap = 0;
    int eof = 0;

    if (argc < 2) {
        fprintf(stderr, "用法：weave-rt <main.lua> [--budget 秒] [--virtual-clock]\n");
        return 2;
    }
    g_app_path = argv[1];
    {
        char dir[PATH_MAX], *slash;
        if (strlen(argv[1]) >= sizeof dir) {
            fprintf(stderr, "main.lua 路徑太長\n");
            return 2;
        }
        strcpy(dir, argv[1]);
        slash = strrchr(dir, '/');
        if (slash == NULL) {
            strcpy(dir, ".");
        } else if (slash == dir) {
            dir[1] = '\0';
        } else {
            *slash = '\0';
        }
        if (realpath(dir, g_app_root) == NULL) {
            fprintf(stderr, "找不到 app 目錄 %s\n", dir);
            return 2;
        }
    }
    {
        int i;
        for (i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--budget") == 0 && i + 1 < argc) {
                g_budget = atof(argv[++i]);
            } else if (strcmp(argv[i], "--virtual-clock") == 0) {
                g_virtual = 1;
            }
        }
    }
    L = lua_newstate(limited_alloc, NULL);
    if (L == NULL) {
        return 3;
    }
    open_sandbox_libs(L);
    lua_newtable(L);
    lua_setfield(L, LUA_REGISTRYINDEX, "weave.modules");

    lua_createtable(L, 0, 6);
    lua_pushcfunction(L, p_set_now);
    lua_setfield(L, -2, "set_now");
    lua_pushcfunction(L, p_is_virtual);
    lua_setfield(L, -2, "is_virtual");
    lua_pushcfunction(L, p_send);
    lua_setfield(L, -2, "send");
    lua_pushcfunction(L, p_now);
    lua_setfield(L, -2, "now");
    lua_pushcfunction(L, p_app);
    lua_setfield(L, -2, "app");
    lua_pushcfunction(L, p_quit);
    lua_setfield(L, -2, "quit");
    if (!run_embedded(L, rt_weave_src, rt_weave_len, "=weave", 1)) {
        fprintf(stderr, "weave.lua 載入失敗：%s\n", lua_tostring(L, -1));
        return 4;
    }
    lua_pushvalue(L, -1);
    lua_setfield(L, LUA_REGISTRYINDEX, "weave.module");
    if (!run_embedded(L, rt_layout_src, rt_layout_len, "=layout", 1)) {
        fprintf(stderr, "layout.lua 載入失敗：%s\n", lua_tostring(L, -1));
        return 4;
    }
    lua_pop(L, 1);
    lua_getfield(L, LUA_REGISTRYINDEX, "weave.module");
    if (!run_embedded(L, rt_layout_panels_src, rt_layout_panels_len, "=layout_panels", 1)) {
        fprintf(stderr, "layout_panels.lua 載入失敗：%s\n", lua_tostring(L, -1));
        return 4;
    }
    lua_pop(L, 1);
    lua_getfield(L, LUA_REGISTRYINDEX, "weave.module");
    if (!run_embedded(L, rt_layout_photo_half_src, rt_layout_photo_half_len, "=layout_photo_half", 1)) {
        fprintf(stderr, "layout_photo_half.lua 載入失敗：%s\n", lua_tostring(L, -1));
        return 4;
    }
    lua_pop(L, 1);
    lua_getfield(L, LUA_REGISTRYINDEX, "weave.module");
    if (!run_embedded(L, rt_forecast_src, rt_forecast_len, "=forecast", 1)) {
        fprintf(stderr, "forecast.lua 載入失敗：%s\n", lua_tostring(L, -1));
        return 4;
    }
    lua_pop(L, 1);
    lua_sethook(L, budget_hook, LUA_MASKCOUNT, 10000);

    while (!g_quit && !eof) {
        int ms = next_timeout_ms(L);
        struct pollfd pfd;
        int r;
        pfd.fd = 0;
        pfd.events = POLLIN;
        r = poll(&pfd, 1, ms);
        if (r == 0) {
            tick(L);
            continue;
        }
        if (r < 0) {
            continue;
        }
        if (blen + 65536 > bcap) {
            bcap = bcap ? bcap * 2 : 131072;
            if (bcap > MAX_LINE * 2) {
                break;
            }
            buf = (char *)realloc(buf, bcap);
            if (buf == NULL) {
                return 5;
            }
        }
        {
            ssize_t got = read(0, buf + blen, bcap - blen);
            if (got <= 0) {
                eof = 1;
            } else {
                blen += (size_t)got;
            }
        }
        for (;;) {
            char *nl = (char *)memchr(buf, '\n', blen);
            size_t linelen;
            if (nl == NULL) {
                if (blen > MAX_LINE) {
                    eof = 1;
                }
                break;
            }
            linelen = (size_t)(nl - buf);
            handle_line(L, buf, linelen);
            memmove(buf, nl + 1, blen - linelen - 1);
            blen -= linelen + 1;
            if (g_quit) {
                break;
            }
        }
        tick(L);       /* 剛收到的訊息可能讓某個睡眠到期 */
    }
    lua_close(L);
    free(buf);
    return 0;
}
