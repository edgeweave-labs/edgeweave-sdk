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

#define METER_STEP 1000       /* 每幾個單位檢查一次上限 */
#define OWN_ROOM (64u * 1024u) /* what the runtime itself has beyond the limit of the app: its scheduler has to finish what it began, and the report of a full memory has to be made. Never for the app (rt.apps) */
#define PLACE_LEVELS 256      /* how far up the calls the line of the app is looked for: more than C calls can nest (LUAI_MAXCCALLS) */
#define REL_MAX 256

struct rt {
    rt_platform p;
    rt_limits lim;
    lua_State *L;
    int virtual_clock;
    double vnow;
    int quit;
    volatile int abort_req;
    uint64_t clock_ms;       /* rt_platform.now_ms without its wrap; its low 32 bits are the last value */
    double turn_start;       /* CPU time (rt_platform.cpu) */
    uint64_t instr;          /* 這一輪已用的單位數（一個單位約一條指令，見 meter） */
    int turn_hit;            /* 這一輪是否被上限中止過 */
    uint64_t entry_instr;    /* instr and cpu when the scheduler started the entry that runs now (p_may_run) */
    double entry_start;
    int ended;               /* the turn was ended (end_turn): the code of the app does not run again until the next one */
    char end_msg[256];       /* why, with the place */
    size_t mem_used, mem_peak;
    int apps;                /* what is allocated now is for the app: its code runs, or a message becomes its values. It gets no room beyond its limit */
    size_t spent;            /* bytes allocated that are not a whole unit of the meter yet */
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

static double now_s(rt *r)
{
    if (r->p.now != NULL) {
        return r->p.now(r->p.ctx);
    }
    if (r->p.now_ms != NULL) {               /* 32 bits: what has passed since the last look is right across the wrap, and rt_timeout_ms looks at least once an hour while anything waits for a time */
        const uint32_t ms = r->p.now_ms(r->p.ctx);

        r->clock_ms += (uint32_t)(ms - (uint32_t)r->clock_ms);
        return (double)r->clock_ms / 1000.0;
    }
    return 0.0;
}

/* ---- 記憶體 -------------------------------------------------------------------- */

/* Bytes are work as well: whoever asks for them fills them. And after a refusal Lua goes over everything it holds (a full collection) and asks again, so a refusal is told as all of that. */
static void spend(rt *r, size_t bytes)
{
    if (r->L != NULL) {
        r->spent += bytes;
        lua_meterspend(r->L, r->spent / 64u);
        r->spent %= 64u;
    }
}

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
    spend(r, nsize);
    if (nsize > osize && r->lim.mem_limit != 0 && r->mem_used + (nsize - osize) > r->lim.mem_limit + (r->apps ? 0u : OWN_ROOM)) {
        r->turn_hit = 1;
        spend(r, r->mem_used);
        return NULL;
    }
    np = r->p.raw_alloc(r->p.ctx, ptr, nsize);
    if (np == NULL) {
        r->turn_hit = nsize > osize ? 1 : r->turn_hit;
        spend(r, r->mem_used);
        return nsize <= osize ? ptr : NULL;      /* 縮小失敗：保留原區塊（Lua 要求縮小不能失敗） */
    }
    r->mem_used = r->mem_used - osize + nsize;
    if (r->mem_used > r->mem_peak) {
        r->mem_peak = r->mem_used;
    }
    return np;
}

/* ---- the meter: how a turn ends (docs/design/app-turn-limits.md) --------------------
 *
 * Lua counts the work of the whole state at the points all work passes through (lua_setmeter, deps/lua/VERSION.md; the allocator above adds the bytes) and asks here after each METER_STEP units. The rule for whoever adds
 * C code that an app can call: a unit costs at most one pass over one value the app holds; a loop around such passes says how often it goes round (lua_meter). There is no list of places to keep.
 *
 * The code of the app runs in coroutines, the scheduler of weave.lua on the main thread and nothing of the app with it. The limit raises its error in coroutines only, so the scheduler is never cut in half; it asks
 * before it starts anything (P.may_run) whether the turn is over, and what it did not start waits in its lists for the next turn. */

/* Why the turn has to stop now; NULL = it goes on. The limits count from the start of the entry that runs (rt.entry_*): code is ended for what it did itself. `whole`: the same question for the turn as a whole. */
static const char *over(const rt *r, int whole, char *buf, size_t cap)
{
    const uint64_t units = r->instr - (whole ? 0u : r->entry_instr);

    if (r->abort_req) {
        return "app 被系統中止（回到首頁）";
    }
    if (r->lim.instr_limit != 0 && units > r->lim.instr_limit) {
        snprintf(buf, cap, "app 這一輪執行的指令太多（超過 %llu 條上限，無窮迴圈？）", (unsigned long long)r->lim.instr_limit);
        return buf;
    }
    if (r->lim.time_limit_s > 0.0 && r->p.cpu != NULL && r->p.cpu(r->p.ctx) - (whole ? r->turn_start : r->entry_start) > r->lim.time_limit_s) {
        return "app 執行太久沒有讓出（超過 CPU 時間上限，無窮迴圈？）";
    }
    return NULL;
}

/* The turn ends here. The reason gets the place of the app's code (built-in code has no line numbers) and stays in C: the memory of the app may be full. From now on every unit of every coroutine raises it again, past the
 * message handlers: whatever catches it (pcall, a coroutine, a __close) gets no further than its next instruction or call. */
static void end_turn(rt *r, lua_State *L, const char *why)
{
    lua_Debug ar;
    int level;

    r->turn_hit = 1;
    r->ended = 1;
    snprintf(r->end_msg, sizeof r->end_msg, "%s", why);
    for (level = 0; level < PLACE_LEVELS && lua_getstack(L, level, &ar); ++level) {
        if (lua_getinfo(L, "Sl", &ar) && ar.currentline > 0) {
            snprintf(r->end_msg, sizeof r->end_msg, "%s:%d: %s", ar.short_src, ar.currentline, why);
            break;
        }
    }
    lua_meterstep(L, 1);
}

static int meter(lua_State *L, size_t units)
{
    rt *r = rt_of(L);
    char buf[128];
    const char *why;

    r->instr = units > UINT64_MAX - r->instr ? UINT64_MAX : r->instr + units;
    if (L == r->L) {
        return 0;
    }
    if (!r->ended) {
        why = over(r, 0, buf, sizeof buf);
        if (why == NULL) {
            return 0;
        }
        end_turn(r, L, why);
    }
    lua_pushstring(L, r->end_msg);
    return 1;
}

/* ---- P 原語（weave.lua 用） ------------------------------------------------------ */

/* P.may_run(): may the scheduler start one more entry in this turn? If so its limits begin here. */
static int p_may_run(lua_State *L)
{
    rt *r = rt_of(L);
    char buf[128];
    const int yes = !r->ended && over(r, 1, buf, sizeof buf) == NULL;

    if (yes) {
        r->entry_instr = r->instr;
        r->entry_start = r->p.cpu != NULL ? r->p.cpu(r->p.ctx) : 0.0;
    }
    lua_pushboolean(L, yes);
    return 1;
}

/* P.resume(co [, arg]): runs code of the app. Returns true and the first two values it yields, nil when it came to its end, or false and the error. The one place where the app starts to run and where it stops: in between
 * the memory is the app's. */
static int p_resume(lua_State *L)
{
    rt *r = rt_of(L);
    lua_State *co = lua_tothread(L, 1);
    const int narg = lua_gettop(L) - 1;
    int st, n = 0;

    if (!lua_checkstack(co, narg)) {
        lua_pushboolean(L, 0);
        lua_pushliteral(L, "not enough memory");
        return 2;
    }
    lua_xmove(L, co, narg);
    r->apps = 1;
    st = lua_resume(co, L, narg, &n);
    r->apps = 0;
    if (st == LUA_YIELD || st == LUA_OK) {
        if (st == LUA_YIELD) { lua_pushboolean(L, 1); } else { lua_pushnil(L); }
        if (n > 2) {
            lua_pop(co, n - 2);
            n = 2;
        }
        lua_xmove(co, L, n);
        return 1 + n;
    }
    lua_pushboolean(L, 0);
    lua_xmove(co, L, 1);
    return 2;
}

/* P.close(co): the end of a coroutine that failed, or that nobody will resume. Its <close> variables run, on its own thread and within the limits. Returns the error: the last one, or the one it had. */
static int p_close(lua_State *L)
{
    rt *r = rt_of(L);
    lua_State *co = lua_tothread(L, 1);
    int st;

    r->apps = 1;
    st = lua_closethread(co, L);
    r->apps = 0;
    if (st == LUA_OK) {
        return 0;
    }
    lua_xmove(co, L, 1);
    return 1;
}

/* P.fits(): is the app within its limit? Asked before the scheduler makes something that stays there for the app, which is not what OWN_ROOM is for. */
static int p_fits(lua_State *L)
{
    rt *r = rt_of(L);

    if (r->lim.mem_limit != 0 && r->mem_used >= r->lim.mem_limit) {
        spend(r, r->mem_used);
        lua_gc(L, LUA_GCCOLLECT);
    }
    lua_pushboolean(L, r->lim.mem_limit == 0 || r->mem_used < r->lim.mem_limit);
    return 1;
}

/* P.ended(): was the entry that just ran ended by the limit or by the HOME key? The code itself may say otherwise: it may have caught the error, or left by a yield. */
static int p_ended(lua_State *L)
{
    lua_pushboolean(L, rt_of(L)->ended);
    return 1;
}

/* P.report(where, msg): an error for the host. No msg: the reason the turn was ended. Nothing here needs memory of the app that is not there (rt_emit_error). */
static int p_report(lua_State *L)
{
    rt *r = rt_of(L);
    const char *where = luaL_checkstring(L, 1);

    rt_emit_error(r, where, lua_type(L, 2) == LUA_TSTRING ? lua_tostring(L, 2) : r->end_msg);
    return 0;
}

static int encode_body(lua_State *L)
{
    wbuf *b = (wbuf *)lua_touserdata(L, 1);
    const char *err = wcbor_encode(L, 2, b);

    if (err == NULL) {
        return b->full ? luaL_error(L, "不能送出：太大（最多 %I 位元組）", (lua_Integer)b->max) : luaL_error(L, "記憶體不足");
    }
    return *err != '\0' ? luaL_error(L, "不能送出：%s", err) : 0;
}

static int p_send(lua_State *L)
{
    rt *r = rt_of(L);
    wbuf b = {NULL, 0, 0, 0, 0};
    int st;

    luaL_checktype(L, 1, LUA_TTABLE);
    b.max = r->lim.send_max != 0 && (r->lim.mem_limit == 0 || r->lim.send_max < r->lim.mem_limit) ? r->lim.send_max : r->lim.mem_limit;
    lua_pushcfunction(L, encode_body);
    lua_pushlightuserdata(L, &b);
    lua_pushvalue(L, 1);
    st = lua_pcall(L, 2, 0, 0);              /* it can raise, and the buffer is not Lua's */
    if (st == LUA_OK) {
        r->p.send(r->p.ctx, b.p, b.n);
    }
    wbuf_free(&b);
    return st == LUA_OK ? 0 : lua_error(L);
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
    r->apps = 1;
    rc = luaL_loadbufferx(L, buf, n, "=main.lua", "t");      /* protected: it returns */
    r->apps = 0;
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
    lua_meterspend(L, n / 4u);                           /* compiling; not lua_meter, which can raise, and buf is not Lua's */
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

/* setmetatable of the base library, and one refusal more: no metatable with __gc. A finalizer runs in the middle of whatever allocates, also outside a turn, and its errors are swallowed; lua_close runs the ones that are
 * left. The code of an app runs in turns and nowhere else. Lua looks for __gc when a metatable is set and never again, so refusing it here is the whole of it.
 * Written out and not a call of the original: the original's errors name the function and the line that called it, and through a wrapper they named the wrapper. */
static int sandbox_setmetatable(lua_State *L)
{
    const int t = lua_type(L, 2);

    luaL_checktype(L, 1, LUA_TTABLE);
    luaL_argexpected(L, t == LUA_TNIL || t == LUA_TTABLE, 2, "nil or table");
    if (t == LUA_TTABLE) {
        lua_pushliteral(L, "__gc");
        if (lua_rawget(L, 2) != LUA_TNIL) {
            return luaL_error(L, "setmetatable：app 的 metatable 不能有 __gc（回收函式不受執行上限管）");
        }
    }
    if (luaL_getmetafield(L, 1, "__metatable") != LUA_TNIL) {
        return luaL_error(L, "cannot change a protected metatable");
    }
    lua_settop(L, 2);
    lua_setmetatable(L, 1);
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
    lua_pushcfunction(L, sandbox_setmetatable);
    lua_setglobal(L, "setmetatable");
}

/* 載入一個內建的位元碼並呼叫：參數是堆疊頂端的那一個，換成回傳值；回傳堆疊上結果的個數（1）。失敗就丟錯，所以一定在 lua_pcall 裡面 */
static int run_embedded(lua_State *L, const char *bc, size_t len)
{
    if (luaL_loadbufferx(L, bc, len, "=?", "B") != LUA_OK) {
        lua_error(L);
    }
    lua_insert(L, -2);
    lua_call(L, 1, 1);
    return 1;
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
    lua_getfield(L, LUA_REGISTRYINDEX, "weave.module");
    lua_pop(L, run_embedded(L, c->bc, *c->len));
}

/* lazy_load(def, table): the files of one entry, and what its module loads itself when it is used */
static int lazy_load(lua_State *L)
{
    const lazy_def *d = (const lazy_def *)lua_touserdata(L, 1);
    unsigned j;

    for (j = 0; j < d->nchunks; ++j) {
        run_builtin(L, &d->chunks[j]);
    }
    if (d->sub != NULL) {
        lua_pushstring(L, d->name);
        lua_rawget(L, 2);
        if (lua_istable(L, -1)) {                        /* what the chunks just made; anything else gets no metatable (on a number it would be the metatable of every number) */
            install_lazy(L, d->sub, d->nsub);
        }
    }
    return 0;
}

/* 表的 __index：key 對上某個 lazy_def 就載入那一組，之後回 rawget(t, key)。upvalue 1、2：lazy_def 陣列與筆數；upvalue 3：the table this was installed on.
 * It works on that table and never on its first argument: a function an app can reach is called with whatever the app likes, and the raw calls below take any value for a table
 * (a number was read as the address of one). The metatable is closed (__metatable) so that the app neither gets this function nor replaces it.
 * A load can be cut off anywhere: the turn of the app that uses the name ends, or its memory is full. Then the table is put back to where the next use loads it again, with nothing that needs memory. */
static int lazy_index(lua_State *L)
{
    const lazy_def *defs = (const lazy_def *)lua_touserdata(L, lua_upvalueindex(1));
    unsigned n = (unsigned)lua_tointeger(L, lua_upvalueindex(2)), i;
    const int self = lua_upvalueindex(3);
    const char *key;

    lua_settop(L, 2);
    key = lua_type(L, 2) == LUA_TSTRING ? lua_tostring(L, 2) : NULL;
    for (i = 0; i < n; ++i) {
        if (defs[i].name == NULL || (key != NULL && strcmp(defs[i].name, key) == 0)) {
            const int all = defs[i].name == NULL && lua_getmetatable(L, self);      /* index 3: kept for the way back */

            if (all) {
                lua_pushnil(L);                          /* 只載一次：先拿掉 metatable，載入中讀到還沒有的名稱就不會再進來 */
                lua_setmetatable(L, self);
            }
            lua_pushcfunction(L, lazy_load);
            lua_pushlightuserdata(L, (void *)&defs[i]);
            lua_pushvalue(L, self);
            if (lua_pcall(L, 2, 0, 0) != LUA_OK) {
                if (all) {
                    lua_pushvalue(L, 3);
                    lua_setmetatable(L, self);
                } else if (defs[i].name != NULL) {       /* a module that is there without its own metatable would stay like that */
                    lua_pushvalue(L, 2);
                    lua_pushnil(L);
                    lua_rawset(L, self);
                }
                return lua_error(L);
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

static const char K_SLEEP, K_CALL;           /* only their addresses count */

/* Everything rt_new does with the state it made, in one protected call: each step allocates from the memory of the app, whose limit may be too small for any of them. */
static int setup_body(lua_State *L)
{
    rt *r = rt_of(L);

    open_sandbox_libs(L);
    lua_newtable(L);
    lua_setfield(L, LUA_REGISTRYINDEX, "weave.modules");

    lua_createtable(L, 0, 14);
    lua_pushlightuserdata(L, (void *)&K_SLEEP);          /* what weave.lua yields to its scheduler: values that no metatable and no __eq of the app gets near */
    lua_setfield(L, -2, "SLEEP");
    lua_pushlightuserdata(L, (void *)&K_CALL);
    lua_setfield(L, -2, "CALL");
    lua_pushcfunction(L, p_may_run);
    lua_setfield(L, -2, "may_run");
    lua_pushcfunction(L, p_resume);
    lua_setfield(L, -2, "resume");
    lua_pushcfunction(L, p_close);
    lua_setfield(L, -2, "close");
    lua_pushcfunction(L, p_fits);
    lua_setfield(L, -2, "fits");
    lua_pushcfunction(L, p_ended);
    lua_setfield(L, -2, "ended");
    lua_pushcfunction(L, p_report);
    lua_setfield(L, -2, "report");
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
    (void)run_embedded(L, rt_weave_bc, rt_weave_len);
    lua_pushvalue(L, -1);
    lua_setfield(L, LUA_REGISTRYINDEX, "weave.module");
    lua_getfield(L, -1, "_on_message");
    r->fn_message = luaL_ref(L, LUA_REGISTRYINDEX);
    lua_getfield(L, -1, "_tick");
    r->fn_tick = luaL_ref(L, LUA_REGISTRYINDEX);
    lua_getfield(L, -1, "_timeout");
    r->fn_timeout = luaL_ref(L, LUA_REGISTRYINDEX);
    install_lazy(L, LAZY_WEAVE, sizeof LAZY_WEAVE / sizeof LAZY_WEAVE[0]);       /* weave.nav／weave.layout／weave.forecast／weave.ui：第一次用到才載入 */
    return 0;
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
    lua_pushcfunction(L, setup_body);
    if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
        set_init_error(r, "weave.lua", lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : NULL);
        return r;
    }
    lua_setmeter(L, meter, METER_STEP);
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
    wbuf b = {NULL, 0, 0, 0, 0};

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

/* The one way an error leaves: a memory that is full does not stop it (OWN_ROOM), and "not enough memory", which is all that Lua says, gets the limit it was. */
void rt_emit_error(rt *r, const char *where, const char *msg)
{
    lua_State *L = r->L;
    error_job j;
    int top = lua_gettop(L);
    char full[256];

    if (strstr(msg, "not enough memory") != NULL) {
        snprintf(full, sizeof full, "%.120s（記憶體超過上限，這個 app 最多 %llu 位元組）", msg, (unsigned long long)r->lim.mem_limit);
        msg = full;
    }
    j.r = r;
    j.where = where;
    j.msg = msg;
    lua_pushcfunction(L, emit_error_body);
    lua_pushlightuserdata(L, &j);
    (void)lua_pcall(L, 1, 0, 0);             /* no room even for the report: it is not sent */
    lua_settop(L, top);
}

/* 一輪失敗（pcall 沒過，錯誤訊息在堆疊頂）：把錯誤送給 Hub。An error can be any value; only a text is read, since turning a number into text allocates. */
static void emit_failure(rt *r)
{
    rt_emit_error(r, "runtime", lua_type(r->L, -1) == LUA_TSTRING ? lua_tostring(r->L, -1) : "未知的錯誤");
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
    r->ended = 0;
    lua_meterstep(L, METER_STEP);
    r->turn_start = r->entry_start = r->p.cpu != NULL ? r->p.cpu(r->p.ctx) : 0.0;
    r->instr = r->entry_instr = 0;
    r->turn_hit = 0;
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

typedef struct {
    int64_t id;
    const char *error;
} refusal_job;

static int refusal_body(lua_State *L)
{
    const refusal_job *j = (const refusal_job *)lua_touserdata(L, 1);

    lua_createtable(L, 0, 4);
    lua_pushstring(L, "reply");
    lua_setfield(L, -2, "op");
    lua_pushinteger(L, (lua_Integer)j->id);
    lua_setfield(L, -2, "id");
    lua_pushboolean(L, 0);
    lua_setfield(L, -2, "ok");
    lua_pushstring(L, j->error);
    lua_setfield(L, -2, "error");
    return 1;
}

/* A message did not become Lua values (the error of decode_body is on the stack, or in j). A reply has a call that waits for it, and nothing else would ever wake that one: the reply is replaced by one
 * that says why there is none, for which there is always room (OWN_ROOM). Returns 1 with that reply on the stack. Any other message is reported and let go. */
static int refuse(rt *r, const uint8_t *cbor, size_t n, int status, const char *err)
{
    lua_State *L = r->L;
    refusal_job j;
    char why[96];

    if (wcbor_reply_id(cbor, n, &j.id)) {
        snprintf(why, sizeof why, "result_unreadable: %s", err != NULL ? err : "?");
        j.error = status == LUA_ERRMEM ? "result_too_large" : why;
        lua_pushcfunction(L, refusal_body);
        lua_pushlightuserdata(L, &j);
        status = lua_pcall(L, 1, 1, 0);
        if (status == LUA_OK) {
            return 1;
        }
        err = NULL;
    }
    if (err != NULL) {
        rt_emit_error(r, "runtime", err);
    } else {
        emit_failure(r);
    }
    return 0;
}

/* ---- a top-level "key" of a message, read from the raw CBOR (no Lua values made: a message without the key
 * costs nothing, which the scheduler's exact-memory tests rely on; definite lengths only, the way the system
 * layer writes them). seen/mark are validated here, before decode: present but not an unsigned int, over
 * uint32, or written twice is refused -- never silently treated as absent (for seen that would bring back
 * the stale tap this field exists to prevent). Unreadable structure returns 0 and decode_body says why. ---- */
static int cbor_head(const uint8_t *p, const uint8_t *end, unsigned *major, uint64_t *arg, const uint8_t **next)
{
    unsigned ai;
    int i;

    if (p >= end) return 0;
    *major = (unsigned)(*p >> 5);
    ai = (unsigned)(*p & 31u);
    p++;
    if (ai < 24) {
        *arg = ai;
    } else if (ai == 24) {
        if (end - p < 1) return 0;
        *arg = *p++;
    } else if (ai == 25) {
        if (end - p < 2) return 0;
        *arg = ((uint64_t)p[0] << 8) | p[1];
        p += 2;
    } else if (ai == 26) {
        if (end - p < 4) return 0;
        *arg = ((uint64_t)p[0] << 24) | ((uint64_t)p[1] << 16) | ((uint64_t)p[2] << 8) | p[3];
        p += 4;
    } else if (ai == 27) {
        uint64_t v = 0;

        if (end - p < 8) return 0;
        for (i = 0; i < 8; i++) v = (v << 8) | p[i];
        *arg = v;
        p += 8;
    } else {
        return 0;   /* reserved or indefinite: not ours to guess */
    }
    *next = p;
    return 1;
}

static const uint8_t *cbor_skip(const uint8_t *p, const uint8_t *end, int depth)
{
    unsigned major;
    uint64_t arg, i;
    const uint8_t *q;

    if (depth > 32 || !cbor_head(p, end, &major, &arg, &q)) return NULL;
    switch (major) {
    case 0:
    case 1:
        return q;
    case 6:
        return cbor_skip(q, end, depth + 1);   /* a tag: its item follows */
    case 2:
    case 3:
        return arg <= (uint64_t)(end - q) ? q + arg : NULL;
    case 4:
        for (i = 0; i < arg; i++) {
            q = cbor_skip(q, end, depth + 1);
            if (q == NULL) return NULL;
        }
        return q;
    case 5:
        for (i = 0; i < arg; i++) {
            q = cbor_skip(q, end, depth + 1);
            if (q == NULL) return NULL;
            q = cbor_skip(q, end, depth + 1);
            if (q == NULL) return NULL;
        }
        return q;
    default:
        return q;   /* simple/float: the head already took its bytes */
    }
}

/* 1: key present, value an unsigned int in uint32 range (*out set). 0: absent, or the message is not readable
 * as a definite-length map (decode_body refuses it with its own reason). -1: present but refused. */
static int cbor_top_uint(const uint8_t *cbor, size_t n, const char *key, uint32_t *out)
{
    unsigned major;
    uint64_t cnt, i;
    const uint8_t *p = cbor, *end = cbor + n, *q;
    int found = 0;

    if (!cbor_head(p, end, &major, &cnt, &q) || major != 5) return 0;
    p = q;
    for (i = 0; i < cnt; i++) {
        unsigned km;
        uint64_t kn;
        const uint8_t *kstart = p, *after_key;

        if (!cbor_head(p, end, &km, &kn, &q)) return 0;
        after_key = cbor_skip(kstart, end, 0);
        if (after_key == NULL) return 0;
        if (km == 3 && kn == strlen(key) && (uint64_t)(end - q) >= kn && memcmp(q, key, kn) == 0) {
            unsigned vm;
            uint64_t vv;
            const uint8_t *vq;

            if (found) return -1;   /* written twice: one reading only, and it is not this */
            if (!cbor_head(after_key, end, &vm, &vv, &vq)) return 0;
            if (vm != 0 || vv > 4294967295ull) return -1;
            *out = (uint32_t)vv;
            found = 1;
        }
        p = cbor_skip(after_key, end, 0);
        if (p == NULL) return 0;
    }
    return found;
}

/* Is the top-level "op" this text? (A duplicated op, or an unreadable message, is neither.) */
static int cbor_top_text_eq(const uint8_t *cbor, size_t n, const char *key, const char *want)
{
    unsigned major;
    uint64_t cnt, i;
    const uint8_t *p = cbor, *end = cbor + n, *q;
    int found = 0, yes = 0;

    if (!cbor_head(p, end, &major, &cnt, &q) || major != 5) return 0;
    p = q;
    for (i = 0; i < cnt; i++) {
        unsigned km;
        uint64_t kn;
        const uint8_t *kstart = p, *after_key;

        if (!cbor_head(p, end, &km, &kn, &q)) return 0;
        after_key = cbor_skip(kstart, end, 0);
        if (after_key == NULL) return 0;
        if (km == 3 && kn == strlen(key) && (uint64_t)(end - q) >= kn && memcmp(q, key, kn) == 0) {
            unsigned vm;
            uint64_t vv;
            const uint8_t *vq;

            if (found) return 0;
            found = 1;
            if (cbor_head(after_key, end, &vm, &vv, &vq) && vm == 3 && vv == strlen(want) &&
                (uint64_t)(end - vq) >= vv && memcmp(vq, want, vv) == 0) {
                yes = 1;
            }
        }
        p = cbor_skip(after_key, end, 0);
        if (p == NULL) return 0;
    }
    return yes;
}

/* seen（觸控那一下看到的畫面編號）與 mark（show 的畫面編號）就是訊息裡的欄位：seen 的型別/範圍先在這裡拒絕，合法的由 weave.lua 從解好的訊息綁到 handler task（不經任何全域暫存）；mark 摺進該 reply 的 result。不合法一律走 refuse，不當作沒有。 */
int rt_deliver(rt *r, const uint8_t *cbor, size_t n)
{
    lua_State *L = r->L;
    decode_job j;
    int top = lua_gettop(L), st;
    uint32_t mark_v;
    int mark_on = 0;

    if (cbor_top_text_eq(cbor, n, "op", "data")) {
        uint32_t seen_v;

        if (cbor_top_uint(cbor, n, "seen", &seen_v) < 0) {
            (void)refuse(r, cbor, n, LUA_OK, "seen 不是畫面編號（unsigned int，不超過 4294967295）：這則觸控不處理");
            lua_settop(L, top);
            return 0;
        }
    } else if (cbor_top_text_eq(cbor, n, "op", "reply")) {
        int mark_st = cbor_top_uint(cbor, n, "mark", &mark_v);

        if (mark_st < 0) {
            if (refuse(r, cbor, n, LUA_OK, "mark 不是畫面編號（unsigned int，不超過 4294967295）")) {
                if (call_weave(r, r->fn_message, 1) != LUA_OK) {
                    emit_failure(r);
                }
            }
            lua_settop(L, top);
            return 0;
        }
        mark_on = mark_st;
    }
    j.cbor = cbor;
    j.n = n;
    j.err = NULL;
    lua_pushcfunction(L, decode_body);
    lua_pushlightuserdata(L, &j);
    r->apps = 1;
    st = lua_pcall(L, 1, 1, 0);              /* not LUA_OK: the message does not fit in what the app has left */
    r->apps = 0;
    if ((st != LUA_OK || j.err != NULL) && !refuse(r, cbor, n, st, j.err)) {
        lua_settop(L, top);
        return -1;
    }
    if (mark_on) {   /* a reply's mark (the picture a show made) folds into its result, where weave.ui's flush reads it (validated above: one unsigned int in uint32 range, written once) */
        int base = lua_gettop(L);

        lua_getfield(L, base, "result");
        if (lua_istable(L, base + 1)) {
            lua_pushinteger(L, (lua_Integer)mark_v);
            lua_setfield(L, base + 1, "mark");
        }
        lua_pop(L, 1);
        lua_settop(L, base);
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
    if (call_weave(r, r->fn_timeout, 0) == LUA_OK && lua_isnumber(L, -1)) {
        double d = lua_tonumber(L, -1) * 1000.0;
        ms = d > 3600000.0 ? 3600000 : (int)(d + 0.999);
    }
    lua_settop(L, top);
    return ms;
}

void rt_disable_meter(rt *r)
{
    lua_setmeter(r->L, NULL, METER_STEP);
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
