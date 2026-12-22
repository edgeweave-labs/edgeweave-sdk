/* weave-rt：app 執行器的 Linux 平台（Hub 上跑 app 的行程）。核心在 rt_core.c，這裡只有平台的事：
 * stdin／stdout 的行式訊息（每行是 CBOR map 的十六進位字串）、讀 app 目錄裡的檔案（含沙箱：realpath 之後一定要在 app 目錄裡面）、
 * 單調時鐘、命令列選項。
 *
 * 用法：weave-rt <main.lua> [--budget 秒] [--virtual-clock] [--instr-limit N] [--mem-limit 位元組] [--abort-after-ms N] [--print-stats]
 *       weave-rt --syntax <檔.lua>…      只編譯、不執行：語法錯誤逐行印到 stdout，有錯結束碼 1
 *       --no-meter：沒有計量器，只剩外層（on_guard）；測試用。
 *       --abort-after-ms N：每 N 毫秒從程式外面要求中止一次（rt_request_abort），就是裝置上有人按 HOME；測試用。
 * 預設上限：記憶體 64 MB、每個回呼 CPU 時間 2 秒、指令數不限；一輪超過兩倍上限加 5 秒還沒結束，整個行程以狀態 70 結束（docs/design/app-turn-limits.md 的外層）。
 */
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700          /* realpath */
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "lauxlib.h"
#include "lua.h"
#include "rt_core.h"

#define DEFAULT_MEM_LIMIT (64u * 1024u * 1024u)
#define DEFAULT_CPU_BUDGET_S 2.0
#define GUARD_EXIT 70                   /* the status of a process that the outer layer ended (on_guard) */
#define MAX_LINE (32u * 1024u * 1024u)
#define MAX_OUT_LINE (64u * 1024u * 1024u)      /* the longest line the parent has to take (the Hub: the limit of its reader in hub/apphost.py); a message is two digits a byte */
#define MAX_MODULE_BYTES (4L * 1024L * 1024L)

typedef struct {
    const char *app_path;          /* main.lua 的路徑（命令列給的） */
    char app_root[PATH_MAX];       /* app 目錄的真實路徑；require 只讀這底下的檔案 */
    char why[PATH_MAX + 32];
} linux_ctx;

static double l_now(void *ctx)
{
    struct timespec ts;
    (void)ctx;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static double l_cpu(void *ctx)
{
    struct timespec ts;
    (void)ctx;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* ---- the outer layer (docs/design/app-turn-limits.md): a turn that the meter did not end is ended with the process, by the kernel, whatever the thread is doing. Twice the limit, since a turn is at most two limits long,
 * and time for one pass over a full memory. The Hub sees the process end and reports the app as stopped, with this line. */
#define GUARD_SPARE_S 5.0

static double g_guard_s;                /* 0 = no time limit, no guard */

static void on_guard(int sig)
{
    static const char why[] = "weave-rt: the turn of the app went on past every limit; the process ends\n";
    (void)sig;
    if (write(2, why, sizeof why - 1) < 0) {
        /* nothing else can be done about it */
    }
    _exit(GUARD_EXIT);
}

/* The CPU time of the process from now on, user and system; 0 switches it off. */
static void guard(double s)
{
    struct itimerval t;

    if (g_guard_s <= 0.0) {
        return;
    }
    memset(&t, 0, sizeof t);
    t.it_value.tv_sec = (time_t)s;
    t.it_value.tv_usec = (suseconds_t)((s - (double)(time_t)s) * 1e6);
    setitimer(ITIMER_PROF, &t, NULL);
}

static int l_send(void *ctx, const uint8_t *p, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    size_t i;
    (void)ctx;
    for (i = 0; i < n; ++i) {
        fputc(hex[p[i] >> 4], stdout);
        fputc(hex[p[i] & 15], stdout);
    }
    fputc('\n', stdout);
    fflush(stdout);
    return 0;
}

static void *l_alloc(void *ctx, void *ptr, size_t n)
{
    (void)ctx;
    if (n == 0) {
        free(ptr);
        return NULL;
    }
    return realloc(ptr, n);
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

/* main.lua 讀命令列給的路徑；其他檔案（require）解析後的真實路徑（連符號連結一起算）一定要在 app 目錄裡面 */
static int l_load(void *ctx, const char *relpath, const char **buf, size_t *len, const char **why)
{
    linux_ctx *c = (linux_ctx *)ctx;
    char path[PATH_MAX], real[PATH_MAX];
    size_t root_len = strlen(c->app_root), n = 0;
    const char *w = NULL;
    char *data;
    struct stat st;

    if (strcmp(relpath, "main.lua") == 0) {
        data = read_whole_file(c->app_path, &n, &w);
        if (data == NULL) {
            snprintf(c->why, sizeof c->why, "%s %s", w, c->app_path);
            *why = c->why;
            return RT_LOAD_FAIL;
        }
        *buf = data;
        *len = n;
        return RT_LOAD_OK;
    }
    if (root_len + 1 + strlen(relpath) >= sizeof path) {
        return RT_LOAD_TOO_LONG;
    }
    memcpy(path, c->app_root, root_len);
    path[root_len] = '/';
    strcpy(path + root_len + 1, relpath);
    if (realpath(path, real) == NULL) {
        return RT_LOAD_NOT_FOUND;
    }
    if (strncmp(real, c->app_root, root_len) != 0 || real[root_len] != '/') {
        return RT_LOAD_OUTSIDE;
    }
    if (stat(real, &st) != 0 || !S_ISREG(st.st_mode)) {
        return RT_LOAD_NOT_FILE;
    }
    data = read_whole_file(real, &n, &w);
    if (data == NULL) {
        *why = w;
        return RT_LOAD_FAIL;
    }
    *buf = data;
    *len = n;
    return RT_LOAD_OK;
}

static void l_unload(void *ctx, const char *buf)
{
    (void)ctx;
    free((void *)buf);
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

static void handle_line(rt *r, const char *line, size_t n)
{
    uint8_t *raw;
    size_t i;
    if (n % 2 != 0) {
        rt_emit_error(r, "runtime", "收到奇數長度的十六進位");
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
            rt_emit_error(r, "runtime", "收到不是十六進位的資料");
            return;
        }
        raw[i] = (uint8_t)(h * 16 + l);
    }
    guard(g_guard_s);
    rt_deliver(r, raw, n / 2);
    guard(0.0);
    free(raw);
}

static void tick(rt *r)
{
    guard(g_guard_s);
    rt_tick(r);
    guard(0.0);
}

/* --syntax: compiles each file the way the runtime does (text only) and runs nothing */
static int check_syntax(int n, char **files)
{
    lua_State *L = luaL_newstate();
    int i, bad = 0;
    if (L == NULL) {
        return 3;
    }
    for (i = 0; i < n; ++i) {
        if (luaL_loadfilex(L, files[i], "t") != LUA_OK) {
            printf("%s\n", lua_tostring(L, -1));
            bad = 1;
        }
        lua_settop(L, 0);
    }
    lua_close(L);
    return bad;
}

static rt *g_abort_rt;                  /* --abort-after-ms only: a signal handler has no other way to the instance */

static void on_abort_timer(int sig)
{
    (void)sig;
    rt_request_abort(g_abort_rt);
}

static void start_abort_timer(rt *r, int ms)
{
    struct itimerval t;
    struct sigaction a;

    g_abort_rt = r;
    memset(&a, 0, sizeof a);
    a.sa_handler = on_abort_timer;
    a.sa_flags = SA_RESTART;
    sigaction(SIGALRM, &a, NULL);
    t.it_interval.tv_sec = t.it_value.tv_sec = ms / 1000;
    t.it_interval.tv_usec = t.it_value.tv_usec = (ms % 1000) * 1000;
    setitimer(ITIMER_REAL, &t, NULL);
}

int main(int argc, char **argv)
{
    static linux_ctx ctx;
    rt_platform plat;
    rt_limits lim;
    rt *r;
    rt_stats stats;
    char *buf = NULL;
    size_t blen = 0, bcap = 0;
    int eof = 0, virtual_clock = 0, print_stats = 0, abort_ms = 0, no_meter = 0;

    if (argc < 2) {
        fprintf(stderr, "用法：weave-rt <main.lua> [--budget 秒] [--virtual-clock] [--instr-limit N] [--mem-limit 位元組] [--abort-after-ms N] [--print-stats]\n");
        return 2;
    }
    if (strcmp(argv[1], "--syntax") == 0) {
        return check_syntax(argc - 2, argv + 2);
    }
    ctx.app_path = argv[1];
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
        if (realpath(dir, ctx.app_root) == NULL) {
            fprintf(stderr, "找不到 app 目錄 %s\n", dir);
            return 2;
        }
    }
    memset(&lim, 0, sizeof lim);
    lim.mem_limit = DEFAULT_MEM_LIMIT;
    lim.time_limit_s = DEFAULT_CPU_BUDGET_S;
    lim.send_max = (MAX_OUT_LINE - 2u) / 2u;
    {
        int i;
        for (i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--budget") == 0 && i + 1 < argc) {
                lim.time_limit_s = atof(argv[++i]);
            } else if (strcmp(argv[i], "--virtual-clock") == 0) {
                virtual_clock = 1;
            } else if (strcmp(argv[i], "--instr-limit") == 0 && i + 1 < argc) {
                lim.instr_limit = strtoull(argv[++i], NULL, 10);
            } else if (strcmp(argv[i], "--mem-limit") == 0 && i + 1 < argc) {
                lim.mem_limit = (size_t)strtoull(argv[++i], NULL, 10);
            } else if (strcmp(argv[i], "--abort-after-ms") == 0 && i + 1 < argc) {
                abort_ms = atoi(argv[++i]);
            } else if (strcmp(argv[i], "--no-meter") == 0) {
                no_meter = 1;
            } else if (strcmp(argv[i], "--print-stats") == 0) {
                print_stats = 1;
            }
        }
    }
    memset(&plat, 0, sizeof plat);
    plat.ctx = &ctx;
    plat.now = l_now;
    plat.cpu = l_cpu;
    plat.send = l_send;
    plat.load = l_load;
    plat.unload = l_unload;
    plat.raw_alloc = l_alloc;
    r = rt_new(&plat, &lim, virtual_clock);
    if (r == NULL) {
        return 3;
    }
    if (rt_init_error(r) != NULL) {
        fprintf(stderr, "%s\n", rt_init_error(r));
        return 4;
    }
    if (no_meter) {
        rt_disable_meter(r);
    }
    if (abort_ms > 0) {
        start_abort_timer(r, abort_ms);
    }

    if (lim.time_limit_s > 0.0) {
        g_guard_s = 2.0 * lim.time_limit_s + GUARD_SPARE_S;
        signal(SIGPROF, on_guard);
    }

    while (!rt_quit_requested(r) && !eof) {
        int ms = rt_timeout_ms(r);
        struct pollfd pfd;
        int pr;
        pfd.fd = 0;
        pfd.events = POLLIN;
        pr = poll(&pfd, 1, ms);
        if (pr == 0) {
            tick(r);
            continue;
        }
        if (pr < 0) {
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
            handle_line(r, buf, linelen);
            memmove(buf, nl + 1, blen - linelen - 1);
            blen -= linelen + 1;
            if (rt_quit_requested(r)) {
                break;
            }
        }
        tick(r);          /* 剛收到的訊息可能讓某個睡眠到期 */
    }
    if (print_stats) {
        rt_stats_get(r, &stats);
        fprintf(stderr, "mem_peak=%zu instr_max_turn=%llu limit_hits=%u\n", stats.mem_peak, (unsigned long long)stats.instr_max_turn, stats.limit_hits);
    }
    if (abort_ms > 0) {
        signal(SIGALRM, SIG_IGN);
    }
    rt_free(r);
    free(buf);
    return 0;
}
