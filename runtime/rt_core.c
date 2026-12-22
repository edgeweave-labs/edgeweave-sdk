/* rt_core：app 執行器的可攜核心。介面與規矩見 rt_core.h。
 *
 * 這個檔案不 include 任何平台標頭、不用 malloc／free／檔案／時間函式：全部經 rt_platform。
 * 所有狀態在 rt 結構裡；沒有檔案層級的可變變數。
 */
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
#include <string.h>

#include "rt_core.h"
#include "wcbor.h"

/* 編進來的內建 Lua 檔（runtime/lua 底下的 .lua，由 runtime/embed.py 編成去掉除錯資訊的位元碼；一份來源，Hub 與裝置共用） */
#define BUILTIN(name) extern const char rt_##name##_bc[]; extern const size_t rt_##name##_len
BUILTIN(weave);
BUILTIN(nav);
BUILTIN(layout);
BUILTIN(layout_panels);
BUILTIN(layout_photo_half);
BUILTIN(forecast);
BUILTIN(ui);
BUILTIN(ui_keyboard);
BUILTIN(icons);            /* 不是 runtime/lua 的檔案：runtime/embed.py 從 runtime/icons 底下的 .art 檔產生（小圖示的唯一一份點陣），執行後把 weave.icon_art 放進 weave */

#define HOOK_STEP 1000        /* 計數 hook 每幾條指令檢查一次 */
#define OOM_SLACK (64u * 1024u) /* 一輪失敗之後回報錯誤時暫時多給的空間（只在 rt_emit_failure 裡），讓「記憶體超過上限」的訊息配得出來 */
#define REL_MAX 256

struct rt {
    rt_platform p;
    rt_limits lim;
    lua_State *L;
    int virtual_clock;
    double vnow;
    int quit;
    volatile int abort_req;
    double turn_start;
    uint64_t instr;          /* 這一輪已用的指令數 */
    int turn_hit;            /* 這一輪是否被上限中止過 */
    int tripped;             /* 上限已經觸發：hook 改成每條指令都丟錯，app 用 pcall 也吞不掉，這一輪一定會結束 */
    size_t mem_used, mem_peak, mem_slack;
    uint64_t instr_last_turn, instr_max_turn;
    unsigned limit_hits;
    const char *init_error;
    char init_error_buf[160];
    int fn_message, fn_tick, fn_timeout;   /* weave._on_message, _tick, _timeout as weave.lua made them, kept in the registry: the table they came from is the app's to change */
};

static rt *rt_of(lua_State *L)
{
    void *ud = NULL;
    lua_getallocf(L, &ud);
    return (rt *)ud;
}

static double now_s(const rt *r)
{
    return r->p.now != NULL ? r->p.now(r->p.ctx) : 0.0;
}

/* ---- 記憶體 -------------------------------------------------------------------- */

static void *limited_alloc(void *ud, void *ptr, size_t osize, size_t nsize)
{
    rt *r = (rt *)ud;
    void *np;
    if (nsize == 0) {
        if (ptr != NULL) {
            r->mem_used -= osize;
            r->p.raw_alloc(r->p.ctx, ptr, 0);
        }
        return NULL;
    }
    if (ptr == NULL) {
        osize = 0;
    }
    if (nsize > osize && r->lim.mem_limit != 0 && r->mem_used + (nsize - osize) > r->lim.mem_limit + r->mem_slack) {
        r->turn_hit = 1;
        return NULL;
    }
    np = r->p.raw_alloc(r->p.ctx, ptr, nsize);
    if (np == NULL) {
        r->turn_hit = nsize > osize ? 1 : r->turn_hit;
        return nsize <= osize ? ptr : NULL;      /* 縮小失敗：保留原區塊（Lua 要求縮小不能失敗） */
    }
    r->mem_used = r->mem_used - osize + nsize;
    if (r->mem_used > r->mem_peak) {
        r->mem_peak = r->mem_used;
    }
    return np;
}

/* ---- 上限 hook ------------------------------------------------------------------ */

/* 上限觸發之後，hook 改成每一條指令都檢查：app 在 pcall 裡吞掉錯誤、立刻又進迴圈，下一條指令照樣丟錯，這一輪一定會結束 */
static void limit_hook(lua_State *L, lua_Debug *ar);
static void trip(rt *r, lua_State *L)
{
    if (!r->tripped) {
        r->tripped = 1;
        lua_sethook(L, limit_hook, LUA_MASKCOUNT, 1);
    }
}

/* A hook belongs to one coroutine, the limit to the app. So each coroutine brings itself in line when its hook comes: every instruction once the limit was hit anywhere (a coroutine that kept its
 * interval went on behind pcall while another one had taken the hit), the normal interval again in the turn after. */
/* The three ends of a turn, asked wherever the app's work is counted: the hook, and the loops of library functions (c_work). */
static void check_limits(rt *r, lua_State *L)
{
    if (r->abort_req) {
        r->turn_hit = 1;
        trip(r, L);
        luaL_error(L, "app 被系統中止（回到首頁）");
    }
    if (r->lim.instr_limit != 0 && r->instr > r->lim.instr_limit) {
        r->turn_hit = 1;
        trip(r, L);
        luaL_error(L, "app 這一輪執行的指令太多（超過 %I 條上限，無窮迴圈？）", (lua_Integer)r->lim.instr_limit);
    }
    if (r->lim.time_limit_s > 0.0 && r->p.now != NULL && now_s(r) - r->turn_start > r->lim.time_limit_s) {
        r->turn_hit = 1;
        trip(r, L);
        luaL_error(L, "app 執行太久沒有讓出（超過 CPU 時間上限，無窮迴圈？）");
    }
}

static void limit_hook(lua_State *L, lua_Debug *ar)
{
    rt *r = rt_of(L);
    const int every = lua_gethookcount(L) == 1;
    (void)ar;
    r->instr += every ? 1u : HOOK_STEP;
    if (r->tripped != every) {
        lua_sethook(L, limit_hook, LUA_MASKCOUNT, r->tripped ? 1 : HOOK_STEP);
    }
    check_limits(r, L);
}

/* A function of the libraries is about to do, or has done, this much in a loop of its own (lua_setcwork, deps/lua/VERSION.md): moving elements, matching a pattern. The hook is called between
 * instructions of the app and there are none in such a loop, so this work is added to the turn here, and the turn ends here when it is too much. */
static void c_work(lua_State *L, size_t units)
{
    rt *r = rt_of(L);

    r->instr = units > UINT64_MAX - r->instr ? UINT64_MAX : r->instr + units;
    check_limits(r, L);
}

/* ---- P 原語（weave.lua 用） ------------------------------------------------------ */

static int p_send(lua_State *L)
{
    rt *r = rt_of(L);
    wbuf b = {NULL, 0, 0};
    const char *err;
    luaL_checktype(L, 1, LUA_TTABLE);
    /* 記憶體超過上限的錯誤，Lua 的訊息只有 "not enough memory"：補上是哪個上限，讓人看得懂 */
    lua_getfield(L, 1, "op");
    if (lua_isstring(L, -1) && strcmp(lua_tostring(L, -1), "error") == 0) {
        lua_getfield(L, 1, "msg");
        if (lua_isstring(L, -1) && strstr(lua_tostring(L, -1), "not enough memory") != NULL) {
            lua_pushfstring(L, "%s（記憶體超過上限，這個 app 最多 %I 位元組）", lua_tostring(L, -1), (lua_Integer)r->lim.mem_limit);
            lua_setfield(L, 1, "msg");
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    err = wcbor_encode(L, 1, &b);
    if (err == NULL) {
        wbuf_free(&b);
        return luaL_error(L, "記憶體不足");
    }
    if (*err != '\0') {
        wbuf_free(&b);
        return luaL_error(L, "不能送出：%s", err);
    }
    r->p.send(r->p.ctx, b.p, b.n);
    wbuf_free(&b);
    return 0;
}

static int p_now(lua_State *L)
{
    rt *r = rt_of(L);
    lua_pushnumber(L, r->virtual_clock ? r->vnow : now_s(r));
    return 1;
}

/* P.set_now(t)：只有虛擬時鐘有效；時間只能往前 */
static int p_set_now(lua_State *L)
{
    rt *r = rt_of(L);
    double t = luaL_checknumber(L, 1);
    if (!r->virtual_clock) {
        return luaL_error(L, "不是 --virtual-clock 模式，不能撥時鐘");
    }
    if (t < r->vnow) {
        return luaL_error(L, "時鐘不能倒退");
    }
    r->vnow = t;
    return 0;
}

static int p_is_virtual(lua_State *L)
{
    lua_pushboolean(L, rt_of(L)->virtual_clock);
    return 1;
}

static int p_quit(lua_State *L)
{
    rt_of(L)->quit = 1;
    return 0;
}

/* P.app()：把 main.lua 編譯成函式（只收文字，不收 bytecode） */
static int p_app(lua_State *L)
{
    rt *r = rt_of(L);
    const char *buf = NULL, *why = NULL;
    size_t n = 0;
    int rc;
    if (r->p.load(r->p.ctx, "main.lua", &buf, &n, &why) != RT_LOAD_OK) {
        lua_pushnil(L);
        lua_pushstring(L, why != NULL ? why : "讀不到 main.lua");
        return 2;
    }
    rc = luaL_loadbufferx(L, buf, n, "=main.lua", "t");
    r->p.unload(r->p.ctx, buf);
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

/* require：weave 回內建模組；其餘依 app 目錄找 <a/b>.lua（名稱 a.b），每個 app（每個實例）只載入一次並快取。
 * 模組用和 main.lua 同一個沙箱環境（同一份全域表）。檔案由平台的 load 提供（平台負責「一定要在 app 目錄裡面」）。
 * 模組載入時不能等待（weave.sleep、呼叫能力方法會暫停協程）：請把這類事放進函式，載入後再由 main.lua 呼叫。 */
static int sandbox_require(lua_State *L)
{
    rt *r = rt_of(L);
    const char *name = luaL_checkstring(L, 1);
    char rel[REL_MAX];
    size_t i, n = 0;
    const char *why = NULL, *buf = NULL;
    int rc, st;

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
    st = r->p.load(r->p.ctx, rel, &buf, &n, &why);
    if (st == RT_LOAD_NOT_FOUND) {
        return luaL_error(L, "找不到模組 %s（%s）", name, rel);
    }
    if (st == RT_LOAD_OUTSIDE) {
        return luaL_error(L, "模組 %s 在 app 目錄之外，不能載入", name);
    }
    if (st == RT_LOAD_NOT_FILE) {
        return luaL_error(L, "模組 %s 不是一般檔案", name);
    }
    if (st == RT_LOAD_TOO_LONG) {
        return luaL_error(L, "模組路徑太長：%s", name);
    }
    if (st != RT_LOAD_OK) {
        return luaL_error(L, "模組 %s %s", name, why != NULL ? why : "讀取失敗");
    }
    lua_pushfstring(L, "=%s", rel);
    rc = luaL_loadbufferx(L, buf, n, lua_tostring(L, -1), "t");
    r->p.unload(r->p.ctx, buf);
    lua_remove(L, -2);                                   /* 拿掉 chunk 名稱，函式（或錯誤訊息）在頂端 */
    if (rc != LUA_OK) {
        return lua_error(L);
    }
    lua_pushlightuserdata(L, (void *)r);                 /* 載入中的標記，偵測循環 require */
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

/* setmetatable for an app: the same, but no metatable with __gc. A finalizer runs with the hooks off (lgc.c), so nothing counts what it does and nothing ends it: not the limit of a turn, not the
 * HOME key, not even the end of the app (lua_close runs the finalizers that are left). Lua looks for __gc when a metatable is set and never again, so refusing it here is the whole of it.
 * upvalue 1: the setmetatable of the base library. */
static int sandbox_setmetatable(lua_State *L)
{
    if (lua_istable(L, 2)) {
        lua_pushstring(L, "__gc");
        if (lua_rawget(L, 2) != LUA_TNIL) {
            return luaL_error(L, "setmetatable：app 的 metatable 不能有 __gc（回收函式不受執行上限管）");
        }
        lua_pop(L, 1);
    }
    lua_settop(L, 2);
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, 2, 1);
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
    lua_getglobal(L, "setmetatable");
    lua_pushcclosure(L, sandbox_setmetatable, 1);
    lua_setglobal(L, "setmetatable");
    lua_setcwork(L, c_work);
}

/* 載入內建的位元碼並呼叫（參數 nargs 個，已在堆疊上），回傳值留在堆疊上 */
static int run_embedded(lua_State *L, const char *bc, size_t len, int nargs)
{
    int base = lua_gettop(L) - nargs;
    if (luaL_loadbufferx(L, bc, len, "=?", "B") != LUA_OK) {
        return 0;
    }
    lua_insert(L, base + 1);
    return lua_pcall(L, nargs, 1, 0) == LUA_OK;
}

/* 內建模組：第一次用到才載入（每個 app 一個 Lua state，載入的位元碼算在這個 app 的記憶體上限裡，用不到的不該付）。
 * 載入單位是一組檔案（依序執行，每個都收到 weave 當參數）。兩張表有「名稱 → 一組檔案」的對照：
 *   weave：weave.nav（點選判定與翻頁）、weave.layout、weave.forecast、weave.ui 讀到時載入（檔案自己把模組放進 weave，見各檔最後一行）；
 *   weave.ui：螢幕鍵盤與輸入欄的名稱（LAZY_UI 列的）讀到時載入 ui_keyboard；其他沒有的名稱（元件物件上沒設的欄位也會查到這裡）回 nil，不載入任何東西；
 *   weave.layout：它上面沒有的名稱（整頁版面 photo_full、card_grid…）讀到時，把 layout_panels 與 layout_photo_half 補進來（它們往 weave.layout 加函式）。
 * 載入失敗是建置出了問題（內建檔都有測試），照一般的 Lua 錯誤丟出去。 */
typedef struct builtin_chunk {
    const char *bc;
    const size_t *len;
} builtin_chunk;

typedef struct lazy_def {
    const char *name;                 /* weave 上的欄位名；NULL＝這張表上沒有的任何名稱（只載一次） */
    const builtin_chunk *chunks;
    unsigned nchunks;
    const struct lazy_def *sub;       /* 載入之後，weave.<name> 這張表自己的 lazy 對照 */
    unsigned nsub;
} lazy_def;

static const builtin_chunk CH_NAV[] = {{rt_nav_bc, &rt_nav_len}};
static const builtin_chunk CH_LAYOUT[] = {{rt_layout_bc, &rt_layout_len}};
static const builtin_chunk CH_FORECAST[] = {{rt_forecast_bc, &rt_forecast_len}};
static const builtin_chunk CH_UI[] = {{rt_icons_bc, &rt_icons_len}, {rt_ui_bc, &rt_ui_len}};
static const builtin_chunk CH_PAGES[] = {{rt_layout_panels_bc, &rt_layout_panels_len}, {rt_layout_photo_half_bc, &rt_layout_photo_half_len}};

static const builtin_chunk CH_UI_KEYBOARD[] = {{rt_ui_keyboard_bc, &rt_ui_keyboard_len}};

static const lazy_def LAZY_UI[] = {{"keyboard", CH_UI_KEYBOARD, 1, NULL, 0}, {"draw_keyboard", CH_UI_KEYBOARD, 1, NULL, 0}, {"text_field", CH_UI_KEYBOARD, 1, NULL, 0},
                                   {"KB_H", CH_UI_KEYBOARD, 1, NULL, 0}, {"KB_DOUBLE_S", CH_UI_KEYBOARD, 1, NULL, 0}};
static const lazy_def LAZY_LAYOUT[] = {{NULL, CH_PAGES, 2, NULL, 0}};
static const lazy_def LAZY_WEAVE[] = {{"nav", CH_NAV, 1, NULL, 0}, {"layout", CH_LAYOUT, 1, LAZY_LAYOUT, 1}, {"forecast", CH_FORECAST, 1, NULL, 0}, {"ui", CH_UI, 2, LAZY_UI, sizeof LAZY_UI / sizeof LAZY_UI[0]}};

static void install_lazy(lua_State *L, const lazy_def *defs, unsigned n);

/* 呼叫一個內建檔：參數是 weave 表，回傳值丟掉。 */
static void run_builtin(lua_State *L, const builtin_chunk *c)
{
    if (luaL_loadbufferx(L, c->bc, *c->len, "=?", "B") != LUA_OK) {
        lua_error(L);
    }
    lua_getfield(L, LUA_REGISTRYINDEX, "weave.module");
    lua_call(L, 1, 0);
}

/* 表的 __index：key 對上某個 lazy_def 就載入那一組，之後回 rawget(t, key)。upvalue 1、2：lazy_def 陣列與筆數；upvalue 3：the table this was installed on.
 * It works on that table and never on its first argument: a function an app can reach is called with whatever the app likes, and the raw calls below take any value for a table
 * (a number was read as the address of one). The metatable is closed (__metatable) so that the app neither gets this function nor replaces it. */
static int lazy_index(lua_State *L)
{
    const lazy_def *defs = (const lazy_def *)lua_touserdata(L, lua_upvalueindex(1));
    unsigned n = (unsigned)lua_tointeger(L, lua_upvalueindex(2)), i, j;
    const int self = lua_upvalueindex(3);
    const char *key;

    lua_settop(L, 2);
    key = lua_type(L, 2) == LUA_TSTRING ? lua_tostring(L, 2) : NULL;
    for (i = 0; i < n; ++i) {
        if (defs[i].name == NULL || (key != NULL && strcmp(defs[i].name, key) == 0)) {
            if (defs[i].name == NULL) {
                lua_pushnil(L);                          /* 只載一次：先拿掉 metatable，載入中讀到還沒有的名稱就不會再進來 */
                lua_setmetatable(L, self);
            }
            for (j = 0; j < defs[i].nchunks; ++j) {
                run_builtin(L, &defs[i].chunks[j]);
            }
            if (defs[i].sub != NULL) {
                lua_pushstring(L, defs[i].name);
                lua_rawget(L, self);
                if (lua_istable(L, -1)) {                /* what the chunks just made; anything else gets no metatable (on a number it would be the metatable of every number) */
                    install_lazy(L, defs[i].sub, defs[i].nsub);
                }
                lua_pop(L, 1);
            }
            break;
        }
    }
    lua_pushvalue(L, 2);
    lua_rawget(L, self);
    return 1;
}

/* 堆疊頂端的表裝上 lazy __index */
static void install_lazy(lua_State *L, const lazy_def *defs, unsigned n)
{
    lua_createtable(L, 0, 2);
    lua_pushlightuserdata(L, (void *)defs);
    lua_pushinteger(L, (lua_Integer)n);
    lua_pushvalue(L, -4);                                /* the table itself */
    lua_pushcclosure(L, lazy_index, 3);
    lua_setfield(L, -2, "__index");
    lua_pushboolean(L, 0);
    lua_setfield(L, -2, "__metatable");
    lua_setmetatable(L, -2);
}

static void set_init_error(rt *r, const char *what, const char *msg)
{
    size_t i = 0, j;
    const char *tail = " 載入失敗：";
    for (j = 0; what[j] != '\0' && i < sizeof r->init_error_buf - 1; ++j) {
        r->init_error_buf[i++] = what[j];
    }
    for (j = 0; tail[j] != '\0' && i < sizeof r->init_error_buf - 1; ++j) {
        r->init_error_buf[i++] = tail[j];
    }
    for (j = 0; msg != NULL && msg[j] != '\0' && i < sizeof r->init_error_buf - 1; ++j) {
        r->init_error_buf[i++] = msg[j];
    }
    r->init_error_buf[i] = '\0';
    r->init_error = r->init_error_buf;
}

rt *rt_new(const rt_platform *p, const rt_limits *lim, int virtual_clock)
{
    rt *r = (rt *)p->raw_alloc(p->ctx, NULL, sizeof *r);
    lua_State *L;
    if (r == NULL) {
        return NULL;
    }
    memset(r, 0, sizeof *r);
    r->p = *p;
    if (lim != NULL) {
        r->lim = *lim;
    }
    r->virtual_clock = virtual_clock != 0;
    L = lua_newstate(limited_alloc, r);
    if (L == NULL) {
        p->raw_alloc(p->ctx, r, 0);
        return NULL;
    }
    r->L = L;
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
    if (!run_embedded(L, rt_weave_bc, rt_weave_len, 1)) {
        set_init_error(r, "weave.lua", lua_tostring(L, -1));
        return r;
    }
    lua_pushvalue(L, -1);
    lua_setfield(L, LUA_REGISTRYINDEX, "weave.module");
    lua_getfield(L, -1, "_on_message");
    r->fn_message = luaL_ref(L, LUA_REGISTRYINDEX);
    lua_getfield(L, -1, "_tick");
    r->fn_tick = luaL_ref(L, LUA_REGISTRYINDEX);
    lua_getfield(L, -1, "_timeout");
    r->fn_timeout = luaL_ref(L, LUA_REGISTRYINDEX);
    install_lazy(L, LAZY_WEAVE, sizeof LAZY_WEAVE / sizeof LAZY_WEAVE[0]);       /* weave.nav／weave.layout／weave.forecast／weave.ui：第一次用到才載入 */
    lua_pop(L, 1);
    lua_sethook(L, limit_hook, LUA_MASKCOUNT, HOOK_STEP);
    return r;
}

void rt_set_stack_end(rt *r, const void *lowest)
{
    lua_setcstackend(r->L, lowest);
}

const char *rt_init_error(const rt *r)
{
    return r->init_error;
}

void rt_free(rt *r)
{
    rt_platform p;
    if (r == NULL) {
        return;
    }
    p = r->p;
    lua_close(r->L);
    p.raw_alloc(p.ctx, r, 0);
}

/* ---- 事件處理 ------------------------------------------------------------------- */

/* Everything below that can raise a Lua error (an allocation, mostly: the app's memory may be full) runs inside lua_pcall. Outside of one nobody catches the error, and Lua ends the process then;
 * on a device that is a restart of the device, for something an app did. */
typedef struct {
    rt *r;
    const char *where, *msg;
} error_job;

static int emit_error_body(lua_State *L)
{
    const error_job *j = (const error_job *)lua_touserdata(L, 1);
    wbuf b = {NULL, 0, 0};

    lua_createtable(L, 0, 3);
    lua_pushstring(L, "error");
    lua_setfield(L, -2, "op");
    lua_pushstring(L, j->where);
    lua_setfield(L, -2, "where");
    lua_pushstring(L, j->msg);
    lua_setfield(L, -2, "msg");
    if (wcbor_encode(L, -1, &b) != NULL) {
        j->r->p.send(j->r->p.ctx, b.p, b.n);
    }
    wbuf_free(&b);
    return 0;
}

void rt_emit_error(rt *r, const char *where, const char *msg)
{
    lua_State *L = r->L;
    error_job j;
    int top = lua_gettop(L);

    j.r = r;
    j.where = where;
    j.msg = msg;
    lua_pushcfunction(L, emit_error_body);
    lua_pushlightuserdata(L, &j);
    (void)lua_pcall(L, 1, 0, 0);             /* no room even for the report: it is not sent */
    lua_settop(L, top);
}

/* 一輪失敗（pcall 沒過，錯誤訊息在堆疊頂）：把錯誤送給 Hub。記憶體超過上限時暫時多給一點空間讓訊息配得出來，並補上是哪個上限。 */
static void emit_failure(rt *r)
{
    lua_State *L = r->L;
    const char *msg = lua_tostring(L, -1);
    char full[256];

    r->mem_slack = OOM_SLACK;
    if (msg != NULL && strstr(msg, "not enough memory") != NULL) {
        snprintf(full, sizeof full, "%.120s（記憶體超過上限，這個 app 最多 %llu 位元組）", msg, (unsigned long long)r->lim.mem_limit);
        msg = full;
    }
    rt_emit_error(r, "runtime", msg != NULL ? msg : "未知的錯誤");
    r->mem_slack = 0;
}

/* 呼叫 weave.<fn>(arg？)（fn＝rt_new 留在 registry 的那一個）；回傳 pcall 狀態，錯誤訊息或結果留在堆疊頂。這一輪的上限從這裡重新計。
 * The function is not looked up in the weave table: that lookup was outside the protected call and ran whatever the app had put there (an __index that raises ended the process). */
static int call_weave(rt *r, int fn, int has_arg)
{
    lua_State *L = r->L;
    int argidx = has_arg ? lua_gettop(L) : 0, st;
    lua_rawgeti(L, LUA_REGISTRYINDEX, fn);
    if (has_arg) {
        lua_pushvalue(L, argidx);
    }
    if (r->tripped) {                        /* 上一輪被中止：把計數 hook 調回正常的間隔 */
        r->tripped = 0;
        lua_sethook(L, limit_hook, LUA_MASKCOUNT, HOOK_STEP);
    }
    r->turn_start = now_s(r);
    r->instr = 0;
    r->turn_hit = 0;
    r->mem_slack = 0;
    st = lua_pcall(L, has_arg ? 1 : 0, 1, 0);
    r->instr_last_turn = r->instr;
    if (r->instr > r->instr_max_turn) {
        r->instr_max_turn = r->instr;
    }
    if (r->turn_hit) {
        ++r->limit_hits;
    }
    r->abort_req = 0;
    return st;
}

typedef struct {
    const uint8_t *cbor;
    size_t n;
    const char *err;
} decode_job;

static int decode_body(lua_State *L)
{
    decode_job *j = (decode_job *)lua_touserdata(L, 1);
    size_t used;

    j->err = wcbor_decode(L, j->cbor, j->n, &used);
    return j->err == NULL ? 1 : 0;
}

int rt_deliver(rt *r, const uint8_t *cbor, size_t n)
{
    lua_State *L = r->L;
    decode_job j;
    int top = lua_gettop(L);

    j.cbor = cbor;
    j.n = n;
    j.err = NULL;
    lua_pushcfunction(L, decode_body);
    lua_pushlightuserdata(L, &j);
    if (lua_pcall(L, 1, 1, 0) != LUA_OK) {   /* the message does not fit in what the app has left */
        emit_failure(r);
        lua_settop(L, top);
        return -1;
    }
    if (j.err != NULL) {
        rt_emit_error(r, "runtime", j.err);
        lua_settop(L, top);
        return -1;
    }
    if (call_weave(r, r->fn_message, 1) != LUA_OK) {
        emit_failure(r);
    }
    lua_settop(L, top);
    return 0;
}

void rt_tick(rt *r)
{
    lua_State *L = r->L;
    int top = lua_gettop(L);
    if (call_weave(r, r->fn_tick, 0) != LUA_OK) {
        emit_failure(r);
    }
    lua_settop(L, top);
}

int rt_timeout_ms(rt *r)
{
    lua_State *L = r->L;
    int top = lua_gettop(L), ms = -1;
    if (r->virtual_clock) {
        return -1;                 /* 虛擬時鐘：只在 advance 時才有睡眠到期 */
    }
    if (call_weave(r, r->fn_timeout, 0) == LUA_OK && lua_isnumber(L, -1)) {
        double d = lua_tonumber(L, -1) * 1000.0;
        ms = d > 3600000.0 ? 3600000 : (int)(d + 0.999);
    }
    lua_settop(L, top);
    return ms;
}

int rt_quit_requested(const rt *r)
{
    return r->quit;
}

void rt_request_abort(rt *r)
{
    r->abort_req = 1;
}

void rt_clear_abort(rt *r)
{
    r->abort_req = 0;
}

void rt_stats_get(const rt *r, rt_stats *out)
{
    out->mem_used = r->mem_used;
    out->mem_peak = r->mem_peak;
    out->instr_last_turn = r->instr_last_turn;
    out->instr_max_turn = r->instr_max_turn;
    out->limit_hits = r->limit_hits;
}
