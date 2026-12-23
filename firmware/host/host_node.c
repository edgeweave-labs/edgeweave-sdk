#define _POSIX_C_SOURCE 200809L
/*
 * edgeweave-node-host：節點核心的 Linux 平台層。它就是「用 C 寫的模擬節點」：
 * POSIX socket、framebuffer 在記憶體、持久資料放在一個目錄裡的檔案、時間用 CLOCK_MONOTONIC。
 *
 * 兩種用法：
 *   預設（awake）：不睡覺，連上 Hub 後一直服務到連線結束，行為對應平台測試用的假裝置（tests/fake_device/node.py 的 FakeDevice）。
 *               stdin 的一行 `press click|down|up|long` 會發布按鈕事件，`quit` 結束。
 *   --deep：宣告 node.sleep deep＝true，一次一次醒來。每次醒來結束時在 stdout 印一行 JSON（event=cycle），
 *           接著等 stdin 一行：`wake <first_boot|timer|button|other>` 開始下一次醒來，`quit` 結束。
 *           「睡多久」只是 JSON 裡的數字，不真的睡；呼叫它的測試用虛擬時鐘撥過去（tests/test_node_fw.py）。
 *
 * 金鑰／token 只從命令列參數進來（測試用的假值）；真的金鑰不會經過這個程式。只連 --host 指定的位址（預設 127.0.0.1）。
 */
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "node_core.h"
#include <weave_contract.h>
#include <molt/logring.h>

#include BOARD_HEADER

/* 試開機的 log（firmware/ew_system/ew_triallog.c）：這個檔案直接編進來，下游的建置規則不用改。 */
#include "../ew_system/ew_triallog.c"
#include "../ew_system/ew_triallog_node.h"
/* 除錯模式的額度邏輯（firmware/ew_system/ew_debugmode.c）：同樣直接編進來。 */
#include "../ew_system/ew_debugmode.c"

static void tl_pump(int force);          /* 下面「試開機的 log」；h_log 在它前面 */
static void dbg_pump(int force);         /* 除錯 log 的泵（在試開機 log 那段下面）；h_log 在它前面 */

typedef struct {
    int fd;
    const char *host;
    int port;
    const char *state_dir;
    int deep;
    int verbose;
    int wake;
    const char *reset;          /* --reset NAME：woke 帶的 reset（契約 ResetReason）；沒給就不帶 */
    uint32_t boot;              /* --boot N：woke 帶的 boot；0＝不帶 */
    int power_record;           /* --power-record：woke 帶一筆固定的電源紀錄（測試契約的 PowerRecord）；2＝再帶一筆固定的互動延遲（lat） */
    int power_sent;             /* woke 送出之後核心呼叫 power_record_sent 的次數（cycle 事件帶出來，測「送出才歸零」） */
    double temp, humidity, battery, battery_mv;
    int have_temp, have_humidity, have_battery, have_battery_mv;
    char line[256];
    size_t line_len;
    int stdin_eof;
    int pend_button, pend_key;    /* 另一邊讀走的 press，先暫存在這裡（pend_key＝它按的是第幾顆鍵） */
    int press_key;                /* 最近一次回給核心的 press 是第幾顆鍵（h_key 用） */
    int wake_key;                 /* --wake-key N：按鍵喚醒時是第幾顆（-1＝不知道，核心當第 0 顆） */
    int pend_touch, pend_kind, pend_x, pend_y;
    int presents;
    int present_events;         /* --present-events：每次交給面板就在 stdout 印一行 present（含模式、外框），測試靠它看「什麼時候上屏」 */
    int present_block_ms;       /* --present-block-ms N：交給面板時阻塞 N 毫秒（模擬電子紙約 20 秒的刷新：這段時間主迴圈不收也不回任何請求） */
    int partial_clean;          /* --partial-clean 0|1：覆蓋板子宣告的 partial_clean（局部刷新的機制測試要能開關洗白）；-1＝照板子 */
    int partial_area_pct;       /* --partial-area-pct N／--partial-budget-pct N／--full-after-s N／--clean-fast 0|1：覆蓋板子宣告的同名 spec 欄位（測試局部刷新的清殘影規則）；-1＝照板子 */
    int ghost_low;
    int clean_fast;
    int ghost_hard;             /* --ghost-hard N：覆蓋板子宣告的 ghost_hard（板子 toml 把局部刷新關掉之後，局部刷新的機制仍要能測）；-1＝照板子 */
    int fail_present;           /* --fail-present N：第 N 次交給面板的刷新回傳失敗（測試「面板上是什麼不確定→下一次一定整頁」）；0＝不失敗 */
    int sleeping_cmd_quit;
    int usb;                    /* --usb：假裝 USB host 接著（有線待命測試） */
    int standby_announced;
    int fail_code;              /* WEAVE_FAILCODE_*：最近一次 h_connect 為什麼沒連上（h_net_fail 回它；woke 的 fail_log 帶它） */
    uint32_t trial_windows;     /* --trial-windows N：試用中的映像在 N 個不同的同步窗口裡出現「網路在、映像用不了」的證據就自己退回（node_config.trial_windows；主機版每一輪各算一個窗口）；0＝不退回 */
    unsigned connects;          /* h_connect 被呼叫幾次＝跑過幾輪（有線待命的定時 check-in 測試數這個） */
    int ota_switched, ota_validated;
    int rescue_delay_ms;        /* --rescue-delay-ms N：sys.firmware.rescue 切 factory 前先等 N 毫秒（證明回覆比切換先送出） */
    int ota_ask;                /* --ota-ask 1：像「更新方式＝先問我」的裝置：沒帶 confirmed 的 begin 都被擋下（ota_deferred、defer＝ask） */
    int ota_gate_refuse;        /* --ota-gate-refuse N：頭 N 次 sys.firmware.begin 被平台閘門擋下（ota_deferred，像真機電量太低）；之後放行 */
    int factory_fail;           /* --factory fail：切 factory 回失敗；--factory none：不登記這個 hook（這台沒有救援映像） */
    int factory_none;
    const char *trial_file;     /* --trial-file PATH：試開機 log 的 flash（真機是 flash 上一塊 28 KB 的區域；這裡是一個檔案，行程結束之後還在）；沒給＝這台不留試開機 log */
    const char *debug_file;     /* --debug-file PATH：除錯 log 的 flash（同 trial 的檔案的玩法）；沒給＝sys.debug 的 log／ack_log 不宣告 */
    const char *debug_state;    /* --debug-state PATH：Debug Mode 的持久狀態（ew_db_state＋boots 的二進位）；沒給＝只活在這次行程裡（sys.debug 照常宣告、重開機忘記） */
    int trial_pending;          /* --trial-pending 1：這次開機像剛從 OTA 切過來、映像還沒被標成有效（sys.firmware.status 的 pending_verify）：開始存這次開機的 log，連上 Hub 被接受就作廢 */
    const char *crash_file;     /* --crash-file PATH：當機證據的檔案（真機是 flash 的 coredump 分區）；沒給＝這台不留當機紀錄。檔案由測試寫（一次「當機」），ack 才刪（見 h_crash_last／h_crash_ack） */
    uint32_t ota_expected;
    int backlight;              /* display.backlight 的現值；0＝還沒設過（冷開機是 100，深睡醒來沿用同一行程裡的值，像裝置上的 RTC 變數） */
    /* display.backlight 的螢幕亮滅（模擬真機：關著時第一次接觸只叫醒、整段不報給 app；閒置計時；亮滅的 state 待發布） */
    int screen_on, scr_idle_s, scr_swallow, scr_swallow_tap;
    uint32_t scr_active_ms;
    int scr_pending, scr_pend_on, scr_pend_why;
    /* 電池模式（--battery-mode，對應真機 cfg.battery_mode）：螢幕亮著就不收尾、不深睡（有沒有 --usb 都一樣）；沒有 --usb ＝ 靠電池，idle＝0 才封頂；
     * 深睡醒來照真機的規則決定螢幕（timer 不亮、touch／button 亮、first_boot 亮）。測試用 stdin 的 touch／press 行在一輪進行中碰它。 */
    int battery_mode;
    uint32_t idle_cap_s;        /* --battery-idle-cap S：測試把 300 秒縮短；預設 NODE_BATTERY_IDLE_CAP_S */
    int sim_boot;               /* --sim-boot：模擬真機的 reset／boot 回報（深睡醒來＝deep_sleep、boot 每次醒來加一、冷開機歸 1） */
    uint32_t boot_n;
    const char *reset_sim;
    int no_fb_scratch;          /* --no-fb-scratch：framebuffer 只給 width*height（像 lcd349：沒有存檔打包用的暫存區），打包後放不進收訊緩衝的畫面就存不起來 */
    /* 本機入口（node_local_call 等）的測試鉤子：鎖的記帳（天天裝著，跟真機一樣有 lock／unlock）、on_publish／scene_gate 的記錄 */
    int lock_depth, lock_max_depth, lock_count, unlock_count, lock_in_recv, lock_nested;
    int on_publish_events;      /* --on-publish-events：on_publish 收到的每個數據點印一行 on_publish（含 cbor 十六進位） */
    int gate_stash_remote;      /* --scene-gate stash：Hub 送來的 show 一律暫存不渲染（模擬「這個 app 不是前景」）；本機呼叫照常渲染 */
    int no_fb_store;            /* --no-fb-store：像 lcd349 那樣不存畫面（"fb" 的 get／put 一律失敗）；沒存檔時 node_core 靠 RAM 裡的畫面（fb_live） */
} host_ctx;

static host_ctx G;
static node N;
static molt_logring LOGRING;
static uint8_t LOGBUF[8192];
static uint8_t *FB;               /* node_fb_needed()：大螢幕多一段存檔用的暫存區 */

/* ---- 網路 */

static int h_connect(void *ctx)
{
    host_ctx *h = (host_ctx *)ctx;
    struct addrinfo hints, *res = NULL, *it;

    ++h->connects;
    h->standby_announced = 0;                /* 每輪結束進待命都要再報一次 */
    char service[16];
    int fd = -1;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(service, sizeof(service), "%d", h->port);
    h->fail_code = WEAVE_FAILCODE_OTHER;
    if (getaddrinfo(h->host, service, &hints, &res) != 0) {
        h->fail_code = WEAVE_FAILCODE_HUB_DNS;
        return -1;
    }
    for (it = res; it != NULL; it = it->ai_next) {
        int one = 1;

        fd = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (fd < 0) {
            continue;
        }
        if (connect(fd, it->ai_addr, it->ai_addrlen) == 0) {
            (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            break;
        }
        h->fail_code = errno == ETIMEDOUT ? WEAVE_FAILCODE_HUB_TIMEOUT : WEAVE_FAILCODE_HUB_REFUSED;   /* the TCP connect says refused or unreachable, or nothing answered */
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    h->fd = fd;
    return fd < 0 ? -1 : 0;
}

static int h_net_fail(void *ctx) { return ((host_ctx *)ctx)->fail_code; }

static int h_send(void *ctx, const uint8_t *b, size_t n)
{
    host_ctx *h = (host_ctx *)ctx;

    while (n != 0u) {
        ssize_t w = send(h->fd, b, n, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        b += (size_t)w;
        n -= (size_t)w;
    }
    return 0;
}

static int h_recv(void *ctx, uint8_t *buf, size_t cap, int timeout_ms)
{
    host_ctx *h = (host_ctx *)ctx;
    struct pollfd p;
    int r;
    ssize_t n;

    if (h->lock_depth != 0) {                /* 持鎖等網路：UI 會跟著網路卡住，記一筆讓測試抓 */
        h->lock_in_recv++;
    }

    p.fd = h->fd;
    p.events = POLLIN;
    p.revents = 0;
    do {
        r = poll(&p, 1, timeout_ms);
    } while (r < 0 && errno == EINTR);
    if (r < 0) {
        return -1;
    }
    if (r == 0) {
        return NODE_RECV_TIMEOUT;
    }
    do {
        n = recv(h->fd, buf, cap, 0);
    } while (n < 0 && errno == EINTR);
    return n < 0 ? -1 : (int)n;
}

static void h_close(void *ctx)
{
    host_ctx *h = (host_ctx *)ctx;

    if (h->fd >= 0) {
        close(h->fd);
        h->fd = -1;
    }
}

static uint32_t h_now(void *ctx)
{
    struct timespec ts;

    (void)ctx;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

static int h_random(void *ctx, void *buf, size_t n)
{
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    uint8_t *p = (uint8_t *)buf;

    (void)ctx;
    if (fd < 0) {
        return -1;
    }
    while (n != 0u) {
        ssize_t r = read(fd, p, n);
        if (r <= 0) {
            close(fd);
            return -1;
        }
        p += (size_t)r;
        n -= (size_t)r;
    }
    close(fd);
    return 0;
}

/* ---- 面板與持久資料 */

static int h_present_common(void *ctx, const node_present *info)
{
    host_ctx *h = (host_ctx *)ctx;

    h->presents++;
    if (h->fail_present > 0 && h->presents == h->fail_present) {
        return -1;
    }
    if (h->battery_mode || h->present_events) {      /* 連線一直開著時畫面要立刻上屏：測試看這一行 */
        if (info != NULL) {
            printf("{\"event\":\"present\",\"n\":%d,\"partial\":%d,\"rect\":[%d,%d,%d,%d]}\n", h->presents, info->partial,
                   info->rect.x, info->rect.y, info->rect.w, info->rect.h);
        } else {
            printf("{\"event\":\"present\",\"n\":%d}\n", h->presents);
        }
        fflush(stdout);
    }
    if (h->present_block_ms > 0) {                   /* 真機的刷新就是這樣：阻塞到面板忙完，期間沒有人在收連線 */
        struct timespec ts;

        ts.tv_sec = h->present_block_ms / 1000;
        ts.tv_nsec = (long)(h->present_block_ms % 1000) * 1000000L;
        nanosleep(&ts, NULL);
    }
    return 0;
}

static int h_present(void *ctx, const uint8_t *fb, int w, int hgt)
{
    (void)fb; (void)w; (void)hgt;
    return h_present_common(ctx, NULL);
}

/* 帶刷新指示的版本：Linux 版沒有面板，只記帳（和 h_present 一樣）；整頁還是局部、外框在哪由核心的 node_result 在 cycle 那一行印出來。 */
static int h_present_ex(void *ctx, const uint8_t *fb, int w, int hgt, const node_present *info)
{
    (void)fb; (void)w; (void)hgt;
    return h_present_common(ctx, info);
}

static int path_of(host_ctx *h, const char *key, char *out, size_t cap)
{
    if (h->state_dir == NULL || strchr(key, '/') != NULL) {
        return -1;
    }
    return snprintf(out, cap, "%s/%s", h->state_dir, key) < (int)cap ? 0 : -1;
}

/* 沒給 --state-dir 就存在這個行程的記憶體裡 */
static struct { char key[16]; uint8_t data[200000]; int len; } MEM[4];

static int h_get(void *ctx, const char *key, void *buf, size_t cap)
{
    host_ctx *h = (host_ctx *)ctx;
    char path[512];
    unsigned i;

    if (h->no_fb_store && strcmp(key, "fb") == 0) {
        return -1;
    }
    if (h->state_dir == NULL) {
        for (i = 0; i < 4; ++i) {
            if (MEM[i].len > 0 && strcmp(MEM[i].key, key) == 0) {
                if ((size_t)MEM[i].len > cap) {
                    return -1;
                }
                memcpy(buf, MEM[i].data, (size_t)MEM[i].len);
                return MEM[i].len;
            }
        }
        return -1;
    }
    if (path_of(h, key, path, sizeof(path)) == 0) {
        FILE *f = fopen(path, "rb");
        size_t n;

        if (f == NULL) {
            return -1;
        }
        n = fread(buf, 1, cap, f);
        fclose(f);
        return (int)n;
    }
    return -1;
}

static int h_put(void *ctx, const char *key, const void *buf, size_t len)
{
    host_ctx *h = (host_ctx *)ctx;
    char path[512];
    unsigned i;

    if (h->no_fb_store && strcmp(key, "fb") == 0) {
        return -1;
    }
    if (h->state_dir == NULL) {
        for (i = 0; i < 4; ++i) {
            if (MEM[i].len == 0 || strcmp(MEM[i].key, key) == 0) {
                if (len > sizeof(MEM[i].data)) {
                    return -1;
                }
                snprintf(MEM[i].key, sizeof(MEM[i].key), "%s", key);
                memcpy(MEM[i].data, buf, len);
                MEM[i].len = (int)len;
                return 0;
            }
        }
        return -1;
    }
    if (path_of(h, key, path, sizeof(path)) == 0) {
        FILE *f = fopen(path, "wb");

        if (f == NULL) {
            return -1;
        }
        fwrite(buf, 1, len, f);
        fclose(f);
        return 0;
    }
    return -1;
}

static int h_sensor(void *ctx, int which, double *v)
{
    host_ctx *h = (host_ctx *)ctx;

    if (which == NODE_SENSOR_TEMP && h->have_temp) { *v = h->temp; return 0; }
    if (which == NODE_SENSOR_HUMIDITY && h->have_humidity) { *v = h->humidity; return 0; }
    if (which == NODE_SENSOR_BATTERY && h->have_battery) { *v = h->battery; return 0; }
    if (which == NODE_SENSOR_BATTERY_MV && h->have_battery_mv) { *v = h->battery_mv; return 0; }
    return -1;
}

static int h_wake(void *ctx) { return ((host_ctx *)ctx)->wake; }

static int h_backlight_set(void *ctx, int level) { ((host_ctx *)ctx)->backlight = level; return 0; }

static int h_backlight_get(void *ctx)
{
    int level = ((host_ctx *)ctx)->backlight;

    return level != 0 ? level : 100;
}

static void screen_set(host_ctx *h, int on, int why)
{
    if (h->screen_on == on) { return; }
    h->screen_on = on;
    h->scr_pending = 1;                    /* 沒連線時發生的變化留著，連上後補發最新的一則 */
    h->scr_pend_on = on;
    h->scr_pend_why = why;
}

static int h_screen_off(void *ctx) { screen_set((host_ctx *)ctx, 0, WEAVE_SCREENWHY_OFF); return 0; }

static int h_screen_wake(void *ctx)
{
    host_ctx *h = (host_ctx *)ctx;

    if (!h->screen_on) {
        h->scr_active_ms = h_now(ctx);                /* 亮起算一次活動：閒置從現在重數 */
        screen_set(h, 1, WEAVE_SCREENWHY_APP);
    }
    return 0;
}

static int on_battery(const host_ctx *h) { return h->battery_mode && !h->usb; }

static uint32_t idle_effective_s(const host_ctx *h)
{
    return node_idle_effective_s((uint32_t)h->scr_idle_s, on_battery(h), h->idle_cap_s);
}

static int h_screen_idle(void *ctx, int seconds)
{
    host_ctx *h = (host_ctx *)ctx;

    h->scr_idle_s = seconds;
    if (h->battery_mode) {                  /* 測試要看得到「app 要的」和「實際用的」差多少（永不在電池上被封頂） */
        printf("{\"event\":\"idle\",\"requested\":%d,\"effective\":%u}\n", seconds, (unsigned)idle_effective_s(h));
        fflush(stdout);
    }
    return 0;
}

static int h_screen_is_on(void *ctx) { return ((host_ctx *)ctx)->screen_on; }

/* 閒置計時：有效秒數到了就關螢幕。一輪進行中（h_touch）與螢幕待命中（h_wired_wait）都要顧。 */
static void idle_check(host_ctx *h, uint32_t now)
{
    uint32_t eff = idle_effective_s(h);

    if (h->screen_on && eff != 0u && (uint32_t)(now - h->scr_active_ms) >= eff * 1000u) {
        screen_set(h, 0, WEAVE_SCREENWHY_IDLE);
    }
}

static int h_screen_poll(void *ctx, int *on, int *why)
{
    host_ctx *h = (host_ctx *)ctx;

    if (!h->scr_pending) { return 0; }
    h->scr_pending = 0;
    *on = h->scr_pend_on;
    *why = h->scr_pend_why;
    return 1;
}

static int h_power_record(void *ctx, node_power_record *out)
{
    host_ctx *h = (host_ctx *)ctx;
    out->mv = 4012u;
    out->pct = 87;
    out->vbus = 0;
    out->awake_ms[0] = 0u; out->awake_ms[1] = 3000u; out->awake_ms[2] = 61000u; out->awake_ms[3] = 0u;
    out->asleep_ms = 1200000u;
    out->ticks = 0u;
    out->syncs = 2u;
    out->wakes = 7u;
    out->wifi_ms = 64000u;
    if (h->power_record >= 2) {              /* 輕點：5 次，畫完很快、等刷新 40 至 130 毫秒；按鍵：1 次，畫完花了 3 秒多 */
        node_lat_stat *t = out->lat.stat[WEAVE_LATKIND_TAP];
        node_lat_stat *k = out->lat.stat[WEAVE_LATKIND_KEY];
        const uint32_t tap[3][WEAVE_LAT_BUCKETS] = {{4, 1, 0, 0, 0, 0, 0}, {0, 0, 0, 0, 5, 0, 0}, {0, 0, 0, 0, 0, 5, 0}};
        unsigned p, b;

        for (p = 0; p < 3; ++p) {
            for (b = 0; b < WEAVE_LAT_BUCKETS; ++b) { t[p].hist[b] = tap[p][b]; }
        }
        t[0].max = 60u; t[1].max = 790u; t[2].max = 1100u;
        for (p = 0; p < 3; ++p) { k[p].hist[WEAVE_LAT_BUCKETS - 1] = 1u; k[p].max = 3600u; }
    }
    return 0;
}

static void h_power_record_sent(void *ctx)
{
    ++((host_ctx *)ctx)->power_sent;
}

static void h_boot_info(void *ctx, const char **reset, uint32_t *boot)
{
    host_ctx *h = (host_ctx *)ctx;

    *reset = h->sim_boot ? h->reset_sim : h->reset;
    *boot = h->sim_boot ? h->boot_n : h->boot;
}

/* --sim-boot：一次（再次）開機。first_boot＝冷開機（power_on、boot 歸 1）；其餘是深睡醒來（deep_sleep）或軟重開（other＝software），boot 加一。 */
static void boot_sim(host_ctx *h, const char *wake_name)
{
    if (strcmp(wake_name, "first_boot") == 0) {
        h->reset_sim = "power_on";
        h->boot_n = 1u;
    } else {
        h->reset_sim = strcmp(wake_name, "other") == 0 ? "software" : "deep_sleep";
        h->boot_n += 1u;
    }
}

static void h_log(void *ctx, const char *line)
{
    molt_logring_write(&LOGRING, line, strlen(line));       /* sys.log：和裝置一樣，log 同時進環形緩衝 */
    molt_logring_write(&LOGRING, "\n", 1u);
    if (((host_ctx *)ctx)->verbose) {
        fprintf(stderr, "node: %s\n", line);
    }
    tl_pump(0);                                              /* 真機是一個背景 task 每隔一下做這件事；這裡每行 log 之後做一次 */
    dbg_pump(0);                                             /* 除錯 log：Debug Mode 開著才寫進 flash（真機是背景 task） */
}

/* sys.log.tail：環形緩衝是 Molt 的（molt/logring.h）；這裡只是把 node_core 的讀取結果型別對上去。 */
static int h_log_tail(void *ctx, int has_after, uint32_t after, uint32_t epoch, uint32_t max_lines,
                      char *text, size_t text_cap, node_logline *lines, uint32_t lines_cap, node_logread *res)
{
    molt_logline ml[NODE_LOG_TAIL_MAX];
    molt_logread mr;
    uint32_t i;

    (void)ctx;
    if (lines_cap > NODE_LOG_TAIL_MAX) { lines_cap = NODE_LOG_TAIL_MAX; }
    molt_logring_read(&LOGRING, has_after, after, epoch, max_lines, text, text_cap, ml, lines_cap, &mr);
    for (i = 0; i < mr.count; ++i) {
        lines[i].seq = ml[i].seq; lines[i].off = ml[i].off; lines[i].len = ml[i].len;
    }
    res->count = mr.count; res->epoch = mr.epoch; res->next = mr.next; res->dropped = mr.dropped;
    res->more = mr.more; res->reset = mr.reset;
    return 0;
}

/* 試開機的 log：flash 是一個檔案（EW_TL_MIN_SECTORS 的 sector 數以上，這裡 7 個＝28 KB，和真機同大），寫入照 NOR 的規則（只能 1 寫成 0），違反就回錯，所以測試也證明了 ew_triallog 守規矩。 */
#define TRIAL_SECTORS 7u

static ew_tl TL;
static ew_tl_node_source TLSRC;
static FILE *TLF;
static int tl_on;

static int tl_fread(void *ctx, uint32_t off, void *buf, size_t len)
{
    (void)ctx;
    return fseek(TLF, (long)off, SEEK_SET) == 0 && fread(buf, 1, len, TLF) == len ? 0 : -1;
}

static int tl_fwrite(void *ctx, uint32_t off, const void *buf, size_t len)
{
    uint8_t cur[EW_TL_PAGE];
    const uint8_t *b = (const uint8_t *)buf;
    size_t i;

    if (len > sizeof(cur) || off / EW_TL_PAGE != (off + (uint32_t)len - 1u) / EW_TL_PAGE || tl_fread(ctx, off, cur, len) != 0) { return -1; }
    for (i = 0; i < len; ++i) {
        if ((cur[i] & b[i]) != b[i]) { return -1; }           /* 0 不能寫回 1：沒抹就寫 */
        cur[i] = b[i];
    }
    return fseek(TLF, (long)off, SEEK_SET) == 0 && fwrite(cur, 1, len, TLF) == len && fflush(TLF) == 0 ? 0 : -1;
}

static int tl_ferase(void *ctx, uint32_t off)
{
    uint8_t ff[EW_TL_SECTOR];

    (void)ctx;
    memset(ff, 0xff, sizeof(ff));
    return fseek(TLF, (long)off, SEEK_SET) == 0 && fwrite(ff, 1, sizeof(ff), TLF) == sizeof(ff) && fflush(TLF) == 0 ? 0 : -1;
}

static int h_trial_read(void *ctx, uint32_t offset, char *text, size_t cap, node_trial *out)
{
    (void)ctx;
    return ew_tl_node_read(&TL, offset, text, cap, out);
}

static int h_trial_ack(void *ctx, uint32_t id)
{
    (void)ctx;
    return ew_tl_node_ack(&TL, id);
}

static void tl_pump(int force)
{
    if (tl_on) { (void)ew_tl_pump(&TL, h_now(NULL), ew_tl_node_source_read, &TLSRC, force); }
}

/* 行程結束＝計畫內的重開機：把還在暫存裡的 log 寫完（被 SIGKILL 殺掉就不會，和真機斷電一樣：最後不到一個 page 與沒湊滿的暫存會遺失） */
static void tl_at_exit(void)
{
    tl_pump(1);
}

/* 除錯模式（sys.debug）：flash 是 --debug-file 的檔案（和試開機 log 同一台 ew_tl 引擎、另一份），
 * 額度與誰開的在 ew_db_state（--debug-state 的二進位檔；沒給只活在行程裡）；boots 在狀態檔尾端加一個 uint32。
 * tick 在每次 hook／泵的時候用單調時間推進（--usb＝接電源停扣，--battery＝電量，沒有就 -1）。 */
static ew_tl DBG;
static ew_tl_node_source DBGSRC;
static FILE *DBGF;
static ew_db_state DBS;
static int dbg_on;                     /* 檔案開好了（hooks 已註冊） */
static int dbg_active;                 /* 這次開機的 ew_tl session 已 begin（還在寫、read 回 present=false） */
static uint32_t dbg_boots;             /* 開機序號（每次行程啟動＋1，存狀態檔） */
static uint32_t dbg_session_boot;      /* 現在這段 session 是第幾次開機 begin 的 */
static uint32_t dbg_last_ms;           /* 上次 tick 的毫秒（h_now 的刻度） */

static int dbg_fread(void *ctx, uint32_t off, void *buf, size_t len)
{
    (void)ctx;
    return fseek(DBGF, (long)off, SEEK_SET) == 0 && fread(buf, 1, len, DBGF) == len ? 0 : -1;
}

static int dbg_fwrite(void *ctx, uint32_t off, const void *buf, size_t len)
{
    uint8_t cur[EW_TL_PAGE];
    const uint8_t *b = (const uint8_t *)buf;
    size_t i;

    if (len > sizeof(cur) || off / EW_TL_PAGE != (off + (uint32_t)len - 1u) / EW_TL_PAGE || dbg_fread(ctx, off, cur, len) != 0) { return -1; }
    for (i = 0; i < len; ++i) {
        if ((cur[i] & b[i]) != b[i]) { return -1; }
        cur[i] = b[i];
    }
    return fseek(DBGF, (long)off, SEEK_SET) == 0 && fwrite(cur, 1, len, DBGF) == len && fflush(DBGF) == 0 ? 0 : -1;
}

static int dbg_erase_gate(void *ctx);

static int dbg_ferase(void *ctx, uint32_t off)
{
    uint8_t ff[EW_TL_SECTOR];

    (void)ctx;
    memset(ff, 0xff, sizeof(ff));
    return fseek(DBGF, (long)off, SEEK_SET) == 0 && fwrite(ff, 1, sizeof(ff), DBGF) == sizeof(ff) && fflush(DBGF) == 0 ? 0 : -1;
}

static void dbg_persist(void)
{
    FILE *f;

    if (!dbg_on || G.debug_state == NULL) { return; }
    f = fopen(G.debug_state, "w+b");
    if (f == NULL) { return; }
    (void)fwrite(&DBS, sizeof(DBS), 1, f);
    (void)fwrite(&dbg_boots, sizeof(dbg_boots), 1, f);
    (void)fwrite(&dbg_session_boot, sizeof(dbg_session_boot), 1, f);   /* 上一段是哪次開機 begin 的，跨行程讀回來才對得上 */
    fclose(f);
    DBS.dirty = 0;
}

/* flash 每小時上限的閘（ew_db_flash_take 在准的時候記帳，跨行程靠 --debug-state 的桶）：超過就先不抹、晚點再來，不算錯。 */
static int dbg_erase_gate(void *ctx)
{
    (void)ctx;
    return ew_db_flash_take(&DBS, h_now(NULL) / 1000u);
}

static void dbg_advance(void)
{
    uint32_t now_ms = h_now(NULL);
    uint32_t dt_s = (now_ms - dbg_last_ms) / 1000u;

    if (!dbg_on) { return; }
    if (dt_s > 0u) {
        const int batt = G.have_battery ? (int)G.battery : -1;
        (void)ew_db_tick(&DBS, dt_s, G.usb, batt);
        dbg_last_ms += dt_s * 1000u;
        if (DBS.dirty) { dbg_persist(); }
    }
}

static void dbg_begin_if_needed(void)
{
    ew_tl_page pg;
    char scratch[64];

    if (!dbg_on || !DBS.enabled || dbg_active) { return; }
    /* 上一段還沒被 Hub ack：先不開新的一段（開了會取代它——證據先讓 Hub 收走，規格「已收走就可蓋掉」）。
     * 這段期間的 log 只進 RAM 環；ack 之後下一個泵就開新段從那裡開始寫。 */
    if (ew_tl_read(&DBG, 0, scratch, sizeof(scratch), &pg) == 1) { return; }
    if (ew_tl_begin(&DBG, "host", "hostdbg", h_now(NULL)) == 0) {
        dbg_active = 1;
        dbg_session_boot = dbg_boots;
        dbg_persist();
    }
}

static int h_debug_status(void *ctx, node_debug_status *out)
{
    (void)ctx;
    dbg_advance();
    memset(out, 0, sizeof(*out));
    out->enabled = DBS.enabled;
    out->on_power = G.usb;
    out->budget_left_min = ew_db_left_minutes(&DBS);
    if (DBS.have_opener) {
        out->have_opener = 1;
        memcpy(out->by, DBS.by, sizeof(out->by));
        memcpy(out->from, DBS.from, sizeof(out->from));
        out->at = DBS.opened_at_s;
    }
    return 0;
}

static int h_debug_enable(void *ctx, int32_t minutes, const char *by, const char *from, uint32_t *left_min)
{
    (void)ctx;
    dbg_advance();
    if (ew_db_enable(&DBS, minutes, by, from, h_now(NULL) / 1000u) == 0u) { return -1; }
    *left_min = ew_db_left_minutes(&DBS);
    dbg_begin_if_needed();
    dbg_persist();
    return 0;
}

static int h_debug_disable(void *ctx, const char *by, const char *from)
{
    (void)ctx;
    dbg_advance();
    (void)ew_db_disable(&DBS, by, from, h_now(NULL) / 1000u);
    dbg_persist();
    return 0;
}

static int h_debug_read(void *ctx, uint32_t offset, char *text, size_t cap, node_debug_log *out)
{
    ew_tl_page pg;
    int rc;

    (void)ctx;
    dbg_advance();
    rc = ew_tl_read(&DBG, offset, text, cap, &pg);
    if (rc != 1) { return rc; }
    memset(out, 0, sizeof(*out));
    out->id = pg.id;
    out->boot = dbg_session_boot;
    out->size = pg.size;
    out->omitted = pg.omitted;
    out->len = pg.len;
    out->next = pg.next;
    out->more = pg.more;
    return 1;
}

static int h_debug_ack(void *ctx, uint32_t id)
{
    (void)ctx;
    return ew_tl_ack(&DBG, id);
}

static void dbg_pump(int force)
{
    if (!dbg_on) { return; }
    dbg_advance();
    dbg_begin_if_needed();                   /* ack 過之後、或第一次打開，能寫了就開一段 */
    if (DBS.enabled && dbg_active) {
        (void)ew_tl_pump(&DBG, h_now(NULL), ew_tl_node_source_read, &DBGSRC, force);
    }
}

static void dbg_at_exit(void)
{
    dbg_pump(1);
    dbg_persist();
}

/* 當機證據（真機是 ESP-IDF 的 core dump 分區；這裡是一個檔案，測試把「當機」寫進去）：每次問都重新讀檔，所以重開機（新行程）之後還在，ack 才刪。
 * 檔案：第 1 行 id（十進位）、第 2 行 same_image（1／0／-1）、其餘每行一行摘要文字。 */
static int crash_read(const char *path, node_crash *out)
{
    FILE *f = fopen(path, "r");
    char buf[32];
    unsigned long id = 0;
    int same = -1;

    if (f == NULL) {
        return 0;
    }
    memset(out, 0, sizeof(*out));
    if (fgets(buf, sizeof(buf), f) == NULL || sscanf(buf, "%lu", &id) != 1 || id == 0ul || id > 0xfffffffful) {
        fclose(f);
        return -1;
    }
    if (fgets(buf, sizeof(buf), f) == NULL || sscanf(buf, "%d", &same) != 1) {
        fclose(f);
        return -1;
    }
    out->id = (uint32_t)id;
    out->same_image = same;
    while (out->count < NODE_CRASH_LINES && fgets(out->lines[out->count], NODE_CRASH_LINE, f) != NULL) {
        out->lines[out->count][strcspn(out->lines[out->count], "\r\n")] = '\0';
        ++out->count;
    }
    fclose(f);
    return 1;
}

static int h_crash_last(void *ctx, node_crash *out)
{
    return crash_read(((host_ctx *)ctx)->crash_file, out);
}

static int h_crash_ack(void *ctx, uint32_t id)
{
    const char *path = ((host_ctx *)ctx)->crash_file;
    static node_crash cur;
    const int rc = crash_read(path, &cur);

    if (rc < 0) {
        return -1;
    }
    if (rc == 0 || cur.id != id) {
        return 0;
    }
    return remove(path) == 0 ? 1 : -1;
}

/* ---- 本機入口的鉤子（node_core 的 plat.lock／on_publish／scene_gate；Linux 版單執行緒，鎖只記帳：測試靠它看「配對、不巢狀、不在收訊時持有」） */

static void h_lock(void *ctx)
{
    host_ctx *h = (host_ctx *)ctx;

    if (h->lock_depth != 0) {
        h->lock_nested++;                    /* 非遞迴鎖：node_core 不該在持鎖時又取鎖（真機的 FreeRTOS mutex 會死鎖） */
    }
    h->lock_depth++;
    if (h->lock_depth > h->lock_max_depth) {
        h->lock_max_depth = h->lock_depth;
    }
    h->lock_count++;
}

static void h_unlock(void *ctx)
{
    host_ctx *h = (host_ctx *)ctx;

    h->lock_depth--;
    h->unlock_count++;
}

static void print_hex(const uint8_t *b, size_t n)
{
    size_t i;

    for (i = 0; i < n; ++i) {
        printf("%02x", b[i]);
    }
}

static void h_on_publish(void *ctx, const char *cap_id, const char *data_name, const uint8_t *cbor, size_t len)
{
    if (!((host_ctx *)ctx)->on_publish_events) {
        return;
    }
    printf("{\"event\":\"on_publish\",\"cap\":\"%s\",\"data\":\"%s\",\"cbor\":\"", cap_id, data_name);
    print_hex(cbor, len);
    printf("\"}\n");
    fflush(stdout);
}

static int h_scene_gate(void *ctx, int origin)
{
    return ((host_ctx *)ctx)->gate_stash_remote && origin == NODE_ORIGIN_REMOTE ? NODE_GATE_STASH : NODE_GATE_PASS;
}

static void h_scene_stash(void *ctx, const uint8_t *cbor, size_t len)
{
    (void)ctx;
    printf("{\"event\":\"stash\",\"cbor\":\"");
    print_hex(cbor, len);
    printf("\"}\n");
    fflush(stdout);
}

/* stdin 的本機入口指令（只在 awake 模式、一輪進行中收）：
 *   local <cap> <method> <args 檔案路徑|->   經 node_local_call 呼叫，印一行 local（rc 與 result 的十六進位）
 *   sample                                    node_local_sample，印一行 sample
 *   stats                                     印鎖的記帳 */
static int host_cmd(host_ctx *h, const char *l)
{
    static uint8_t args[NODE_RPC_MAX], out[8192];

    if (strncmp(l, "local ", 6) == 0) {
        char cap[48], method[48], path[160];
        size_t alen = 0u, olen = 0u;
        int rc;

        if (sscanf(l + 6, "%47s %47s %159s", cap, method, path) != 3) {
            return 1;
        }
        if (strcmp(path, "-") != 0) {
            FILE *f = fopen(path, "rb");

            if (f == NULL) {
                printf("{\"event\":\"local\",\"rc\":-2}\n");
                fflush(stdout);
                return 1;
            }
            alen = fread(args, 1, sizeof(args), f);
            fclose(f);
        }
        rc = node_local_call(&N, cap, method, alen != 0u ? args : NULL, alen, out, sizeof(out), &olen);
        printf("{\"event\":\"local\",\"rc\":%d,\"result\":\"", rc);
        print_hex(out, olen);
        printf("\"}\n");
        fflush(stdout);
        return 1;
    }
    if (strcmp(l, "sample") == 0) {
        printf("{\"event\":\"sample\",\"rc\":%d}\n", node_local_sample(&N));
        fflush(stdout);
        return 1;
    }
    if (strcmp(l, "stats") == 0) {
        printf("{\"event\":\"stats\",\"locks\":%d,\"unlocks\":%d,\"depth\":%d,\"max_depth\":%d,\"in_recv\":%d,\"nested\":%d}\n",
               h->lock_count, h->unlock_count, h->lock_depth, h->lock_max_depth, h->lock_in_recv, h->lock_nested);
        fflush(stdout);
        return 1;
    }
    return 0;
}

/* ---- stdin 的控制行 */

/* 讀一行（blocking 為真時等到有為止）。回傳 1 有一行、0 沒有、-1 EOF。 */
static int read_line(host_ctx *h, char *out, size_t cap, int blocking)
{
    for (;;) {
        char *nl = memchr(h->line, '\n', h->line_len);

        if (nl != NULL) {
            size_t n = (size_t)(nl - h->line);
            size_t k = n < cap - 1u ? n : cap - 1u;

            memcpy(out, h->line, k);
            out[k] = '\0';
            memmove(h->line, nl + 1, h->line_len - n - 1u);
            h->line_len -= n + 1u;
            return 1;
        }
        if (h->stdin_eof) {
            return -1;
        }
        {
            struct pollfd p = {0, POLLIN, 0};
            int r = poll(&p, 1, blocking ? -1 : 0);

            if (r <= 0) {
                return 0;
            }
            if (h->line_len >= sizeof(h->line) - 1u) {
                h->line_len = 0;
            }
            {
                ssize_t n = read(0, h->line + h->line_len, sizeof(h->line) - h->line_len);
                if (n <= 0) {
                    h->stdin_eof = 1;
                } else {
                    h->line_len += (size_t)n;
                }
            }
        }
    }
}

/* press／touch 共用 stdin：讀到對方的行就暫存起來，不要吃掉。 */
static int parse_press(const char *s, int *key)
{
    char w[8] = {0};
    int k = 0, n = sscanf(s, "%7s %d", w, &k);        /* press <down|up|click|long> [第幾顆鍵，預設 0] */

    if (n < 1 || (n == 2 && k < 0)) { return 0; }
    *key = n == 2 ? k : 0;
    if (strcmp(w, "down") == 0) { return 1; }
    if (strcmp(w, "up") == 0) { return 2; }
    if (strcmp(w, "click") == 0) { return 3; }
    if (strcmp(w, "long") == 0) { return 4; }
    return 0;
}

static int parse_touch(const char *s, int *kind, int *x, int *y)
{
    char k[8] = {0};
    int xx = -1, yy = -1;

    if (sscanf(s, "%7s %d %d", k, &xx, &yy) != 3 || xx < 0 || yy < 0) {
        return 0;
    }
    if (strcmp(k, "tap") == 0) { *kind = 1; }
    else if (strcmp(k, "down") == 0) { *kind = 2; }
    else if (strcmp(k, "move") == 0) { *kind = 3; }
    else if (strcmp(k, "up") == 0) { *kind = 4; }
    else { return 0; }
    *x = xx;
    *y = yy;
    return 1;
}

static int h_button(void *ctx)
{
    host_ctx *h = (host_ctx *)ctx;
    char l[200];
    int r;

    if (h->deep && !h->battery_mode) {
        return 0;                            /* deep 模式的 stdin 是給「wake」指令的；電池模式要在一輪進行中收 touch／press 行 */
    }
    if (h->pend_button) {
        int code = h->pend_button;
        h->pend_button = 0;
        h->press_key = h->pend_key;
        return code;
    }
    if (h->pend_touch) {
        return 0;                            /* 上一個 touch 還沒被 h_touch_raw 取走：先不讀（暫存只有一格） */
    }
    for (;;) {
        int code, kind, x, y, key = 0;

        r = read_line(h, l, sizeof(l), 0);
        if (r != 1) {
            return 0;
        }
        if (strcmp(l, "quit") == 0) {
            h->sleeping_cmd_quit = 1;
            raise(SIGTERM);
            return 0;
        }
        if (host_cmd(h, l)) {
            continue;
        }
        if (strncmp(l, "press ", 6) == 0 && (code = parse_press(l + 6, &key)) != 0) {
            h->press_key = key;
            return code;
        }
        if (strncmp(l, "touch ", 6) == 0 && parse_touch(l + 6, &kind, &x, &y)) {
            h->pend_touch = 1;
            h->pend_kind = kind;
            h->pend_x = x;
            h->pend_y = y;
            return 0;                        /* 一次只收一行：後面的 touch 行留給下一圈（暫存只有一格，連續收會蓋掉前一個） */
        }
        return 0;
    }
}

/* 多顆鍵：和 h_button 同一條 stdin（press <how> [key]），多回報是第幾顆。 */
static int h_key(void *ctx, int *key, int *code)
{
    host_ctx *h = (host_ctx *)ctx;
    int c = h_button(ctx);

    if (c == 0) {
        return 0;
    }
    *key = h->press_key;
    *code = c;
    return 1;
}

static int h_wake_key(void *ctx) { return ((host_ctx *)ctx)->wake_key; }

/* LED 與蜂鳴器：沒有硬體，把收到的命令印成一行 JSON 給測試看（不要在 deep 模式用：那邊的第一行要是 cycle 結果） */
static int h_led(void *ctx, const char *color, int on)
{
    (void)ctx;
    printf("{\"event\":\"led\",\"color\":\"%s\",\"on\":%d}\n", color, on);
    fflush(stdout);
    return 0;
}

static int h_tone(void *ctx, int hz, int ms)
{
    (void)ctx;
    printf("{\"event\":\"tone\",\"hz\":%d,\"ms\":%d}\n", hz, ms);
    fflush(stdout);
    return 0;
}

static int h_touch_raw(void *ctx, int *kind, int *x, int *y)
{
    host_ctx *h = (host_ctx *)ctx;
    char l[200];
    int r;

    if (h->deep && !h->battery_mode) {
        return 0;                            /* deep 模式的 stdin 是給「wake」指令的；電池模式要在一輪進行中收 touch／press 行 */
    }
    if (h->pend_touch) {
        h->pend_touch = 0;
        *kind = h->pend_kind;
        *x = h->pend_x;
        *y = h->pend_y;
        return 1;
    }
    for (;;) {
        int code, key = 0;

        r = read_line(h, l, sizeof(l), 0);
        if (r != 1) {
            return 0;
        }
        if (host_cmd(h, l)) {
            continue;
        }
        if (strncmp(l, "touch ", 6) == 0 && parse_touch(l + 6, kind, x, y)) {
            return 1;
        }
        if (strncmp(l, "press ", 6) == 0 && (code = parse_press(l + 6, &key)) != 0) {
            h->pend_button = code;
            h->pend_key = key;
            continue;
        }
        return 0;
    }
}

/* 觸控：閒置計時到了就關螢幕；螢幕關著時，下一次接觸（down 或單獨的 tap）只用來叫醒——整段（move、up、之後的 tap）都不報給 app
 * （和真機韌體的 touch_swallow_contact 同一個規則）。 */
static int h_touch(void *ctx, int *kind, int *x, int *y)
{
    host_ctx *h = (host_ctx *)ctx;
    uint32_t now = h_now(ctx);

    idle_check(h, now);
    if (!h_touch_raw(ctx, kind, x, y)) { return 0; }
    h->scr_active_ms = now;
    if (h->scr_swallow) {
        if (*kind == 4) { h->scr_swallow = 0; h->scr_swallow_tap = 1; }     /* 被吃掉的接觸的 up；真機上之後還會有它的 tap */
        return 0;
    }
    if (h->scr_swallow_tap && *kind == 1) { h->scr_swallow_tap = 0; return 0; }
    h->scr_swallow_tap = 0;
    if (!h->screen_on && (*kind == 2 || *kind == 1)) {
        screen_set(h, 1, WEAVE_SCREENWHY_TOUCH);
        h->scr_swallow = *kind == 2;
        return 0;
    }
    /* 校準：stdin 的 touch 行是「手指真的在螢幕哪裡」；真機的 poll_touch 給晶片的原始座標，node_core 再套校準才發布。
     * 這裡用板子的預設轉換（touch_cal.h，和 lcd349 韌體的預設一樣）反推原始座標，所以預設校準下 app 看到的座標就是 touch 行給的座標，
     * 換了校準（calibration_set）就會偏掉，和真機一樣。座標是負的照舊不發布。 */
    if (*x < 0 || *y < 0) { return 0; }
    {
        ew_tcal hw = ew_tcal_default();
        ew_tcal_invert(&hw, *x, *y, (int)EDGEWEAVE_BOARD.scene.width, (int)EDGEWEAVE_BOARD.scene.height, x, y);
    }
    return 1;
}

/* ---- 有線待命與 OTA（測試用；真的寫入只寫 state-dir 裡的 ota.bin） */

static uint8_t OTA_BUF[2u * 1024u * 1024u];
static uint32_t ota_len;
static int ota_open;           /* 和 Molt 的 PushUpdate 一樣：開著一份時再 begin 會被拒絕（忙碌），要先 abort 或 finish */

static int h_wired_present(void *ctx) { return ((host_ctx *)ctx)->usb; }

static int h_wired_wait(void *ctx, int timeout_ms)
{
    host_ctx *h = (host_ctx *)ctx;
    uint32_t start = h_now(ctx);

    if (!h->standby_announced) {
        h->standby_announced = 1;
        static const char *const W[] = {"first_boot", "timer", "button", "other"};

        printf("{\"event\":\"standby\",\"connects\":%u,\"wake\":\"%s\",\"standby_checkin_s\":%u}\n", h->connects,
               W[N.result.wake_reason & 3], (unsigned)N.cfg.standby_checkin_s);
        fflush(stdout);
    }
    for (;;) {
        char l[64];
        int r;

        idle_check(h, h_now(ctx));                 /* 螢幕待命中也要顧閒置關屏（真機在 p_wired_wait 裡顧） */
        r = read_line(h, l, sizeof(l), 0);
        if (r == 1) {
            int kind, x, y, code, key = 0;

            if (strcmp(l, "usbwake") == 0) { h->standby_announced = 0; return 1; }
            if (strcmp(l, "usbout") == 0) { h->usb = 0; h->standby_announced = 0; return -1; }
            if (strcmp(l, "quit") == 0) { exit(0); }
            if (h->battery_mode && strncmp(l, "touch ", 6) == 0 && parse_touch(l + 6, &kind, &x, &y)) {
                h->pend_touch = 1; h->pend_kind = kind; h->pend_x = x; h->pend_y = y;
                h->standby_announced = 0;
                return 1;                          /* 螢幕待命中碰一下：叫醒再跑一輪（觸控本身留給那一輪） */
            }
            if (h->battery_mode && strncmp(l, "press ", 6) == 0 && (code = parse_press(l + 6, &key)) != 0) {
                h->pend_button = code;
                h->pend_key = key;
                h->standby_announced = 0;
                return 1;
            }
        }
        if (r < 0) { return -1; }
        if ((int)(h_now(ctx) - start) >= timeout_ms) { return 0; }
        {
            struct timespec ts = {0, 20000000L};
            nanosleep(&ts, NULL);
        }
    }
}

static int h_ota_begin(void *ctx, uint32_t size)
{
    if (size > sizeof(OTA_BUF) || ota_open) { return -1; }
    ota_open = 1;
    ota_len = 0;
    ((host_ctx *)ctx)->ota_expected = size;
    return 0;
}

static int h_ota_write(void *ctx, uint32_t offset, const uint8_t *data, size_t len)
{
    (void)ctx;
    if (offset + len > sizeof(OTA_BUF)) { return -1; }
    memcpy(OTA_BUF + offset, data, len);
    if (offset + len > ota_len) { ota_len = offset + (uint32_t)len; }
    return 0;
}

static int h_ota_finish(void *ctx)
{
    host_ctx *h = (host_ctx *)ctx;
    char path[512];

    ota_open = 0;                  /* Molt 的 PushUpdate::finish 不管結果都放掉那一份 */
    if (h->state_dir != NULL && path_of(h, "ota.bin", path, sizeof(path)) == 0) {
        FILE *f = fopen(path, "wb");
        if (f == NULL) { return -1; }
        fwrite(OTA_BUF, 1, ota_len, f);
        fclose(f);
    }
    h->ota_switched = 1;
    return 0;
}

static int h_ota_ask(void *ctx, const char *version, uint32_t size, int confirmed)
{
    (void)ctx; (void)version; (void)size;
    return G.ota_ask && !confirmed;
}

static int h_ota_gate(void *ctx, char *why, size_t cap)
{
    (void)ctx;
    if (G.ota_gate_refuse > 0) {
        --G.ota_gate_refuse;
        snprintf(why, cap, "battery 12%%, an update needs more than 30%% or USB power");
        return -1;
    }
    return 0;
}

static void h_ota_abort(void *ctx) { (void)ctx; ota_len = 0; ota_open = 0; }

static void h_ota_info(void *ctx, char *slot, size_t cap, int *pending, char *image, size_t image_cap, int *rejected)
{
    host_ctx *h = (host_ctx *)ctx;
    snprintf(slot, cap, "%s", h->ota_switched ? "host-ota" : "host");
    snprintf(image, image_cap, "host-image");
    *pending = h->ota_switched && !h->ota_validated;
    *rejected = 0;
}

static int h_ota_mark_valid(void *ctx)
{
    ((host_ctx *)ctx)->ota_validated = 1;
    if (tl_on) { (void)ew_tl_validate(&TL); }                /* 映像標成有效：試開機的 log 作廢，不再寫 */
    return 0;
}

static void h_restart(void *ctx)
{
    (void)ctx;
    tl_pump(1);
    printf("{\"event\":\"restart\"}\n");
    fflush(stdout);
}

static int h_ota_boot_factory(void *ctx)
{
    (void)ctx;
    /* --rescue-delay-ms：切 factory 之前先等一下（測試用：證明回覆比這一步先送出）；--factory fail：模擬沒切成 */
    if (G.rescue_delay_ms > 0) {
        struct timespec ts = {G.rescue_delay_ms / 1000, (long)(G.rescue_delay_ms % 1000) * 1000000L};
        nanosleep(&ts, NULL);
    }
    if (G.factory_fail) {
        printf("{\"event\":\"boot_factory_failed\"}\n");
        fflush(stdout);
        return -1;
    }
    printf("{\"event\":\"boot_factory\"}\n");
    fflush(stdout);
    return 0;
}

static int wake_from_name(const char *s)
{
    if (strcmp(s, "first_boot") == 0) { return NODE_WAKE_FIRST_BOOT; }
    if (strcmp(s, "timer") == 0) { return NODE_WAKE_TIMER; }
    if (strcmp(s, "button") == 0) { return NODE_WAKE_BUTTON; }
    return NODE_WAKE_OTHER;
}

/* deep 模式：一次醒來結束了。印結果，等下一個指令。 */
static void h_sleep(void *ctx, uint32_t seconds)
{
    host_ctx *h = (host_ctx *)ctx;
    static const char *const W[] = {"first_boot", "timer", "button", "other"};
    static const char *const P[] = {"none", "skip", "full", "partial"};
    const node_result *r = &N.result;
    char l[64];

    if (!h->deep) {
        return;                              /* awake 模式沒有「睡」：失敗就直接結束 */
    }
    if (h->battery_mode) {
        h->screen_on = 0;                    /* 深睡前關螢幕；亮滅的待發布 state 在 RAM 裡，睡一覺就沒了（真機同） */
        h->scr_pending = 0;
        h->scr_swallow = h->scr_swallow_tap = 0;
    }
    printf("{\"event\":\"cycle\",\"connected\":%d,\"answered\":%d,\"sleep_seconds\":%u,\"missed\":%u,\"failures\":%u,"
           "\"offline\":%d,\"presented\":%d,\"wake\":\"%s\",\"boot_id\":\"%s\","
           "\"present\":\"%s\",\"rect\":[%d,%d,%d,%d],\"ghost_max\":%u,\"settled\":%d,\"power_sent\":%d}\n",
           r->connected, r->answered, (unsigned)seconds, (unsigned)r->missed, (unsigned)r->failures, r->offline,
           r->presented, W[r->wake_reason & 3], r->boot_id,
           P[r->present_mode & 3], r->present_rect.x, r->present_rect.y, r->present_rect.w, r->present_rect.h, r->ghost_max,
           node_hub_settled(&N), h->power_sent);
    fflush(stdout);
    for (;;) {
        int rc = read_line(h, l, sizeof(l), 1);

        if (rc <= 0 || strcmp(l, "quit") == 0) {
            exit(0);
        }
        if (strncmp(l, "wake ", 5) == 0) {
            const char *name = l + 5;

            h->wake = wake_from_name(name);
            /* touch：觸控喚醒的醒來原因記 other（不是按鍵，契約 WakeReason 沒有 touch；wake_from_name 對不認得的名字就是 other） */
            if (h->sim_boot) { boot_sim(h, name); }
            if (h->battery_mode) {
                /* 醒來的螢幕（真機 boot_wake.h）：timer 不亮（只留一則 off/idle 的 state 讓 app 知道），touch／button／冷開機亮；
                 * 叫醒的那次接觸整段吃掉（之後測試送的 touch 行就是它）。 */
                h->scr_active_ms = h_now(ctx);
                h->scr_swallow = h->scr_swallow_tap = 0;
                if (strcmp(name, "timer") == 0) {
                    h->screen_on = 0;
                    h->scr_pending = 1; h->scr_pend_on = 0; h->scr_pend_why = WEAVE_SCREENWHY_IDLE;
                } else {
                    h->screen_on = 1;
                    h->scr_pending = 1; h->scr_pend_on = 1;
                    h->scr_pend_why = strcmp(name, "touch") == 0 ? WEAVE_SCREENWHY_TOUCH
                                    : strcmp(name, "button") == 0 ? WEAVE_SCREENWHY_BUTTON : WEAVE_SCREENWHY_BOOT;
                    h->scr_swallow = strcmp(name, "touch") == 0;
                }
            }
            return;
        }
    }
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') { return c - '0'; }
    if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
    if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
    return -1;
}

static void usage(const char *a0)
{
    fprintf(stderr,
            "usage: %s --port N [--host H] [--name NAME] [--token T [--trust-unproven-hub] | --key-hex HEX] [--deep] [--state-dir DIR]\n"
            "          [--temp C] [--humidity P] [--battery P] [--battery-mv MV] [--wake REASON] [--reset NAME] [--boot N] [--power-record 1] [--wait-ms MS] [--linger-ms MS]\n"
            "          [--default-interval S] [--min-sleep S]\n"
            "          [--backoff-base S] [--backoff-max S] [--standby-checkin S] [--usb] [--fw-version V] [--verbose]\n"
            "          [--battery-mode] [--battery-idle-cap S] [--sim-boot] [--no-fb-store] [--no-fb-scratch] [--wake-key N] [--fail-present N]\n"
            "          [--trial-windows N] [--rescue-delay-ms MS] [--crash-file PATH] [--trial-file PATH] [--trial-pending 0|1] [--factory ok|fail|none] [--ota-gate-refuse N] [--ota-ask 0|1]\n          [--present-events] [--present-block-ms MS] [--present-settle-ms MS] [--ghost-hard N] [--ghost-low N] [--partial-clean 0|1]\n          [--debug-file PATH] [--debug-state PATH]\n          [--partial-area-pct N] [--clean-fast 0|1]\n", a0);
}

int main(int argc, char **argv)
{
    node_config cfg;
    node_platform plat;
    static node_board board;               /* EDGEWEAVE_BOARD 的副本：--ghost-hard 等要改它 */
    static uint8_t key[64];
    const char *name = "epaper-c";
    size_t key_len = 0;
    int i;

    signal(SIGPIPE, SIG_IGN);
    memset(&G, 0, sizeof(G));
    G.fd = -1;
    G.wake_key = -1;
    G.screen_on = 1;                       /* 開機點亮（待發布 boot）；閒置 60 秒關 */
    G.scr_idle_s = 60;
    G.idle_cap_s = NODE_BATTERY_IDLE_CAP_S;
    G.scr_pending = 1;
    G.scr_pend_on = 1;
    G.scr_pend_why = WEAVE_SCREENWHY_BOOT;
    G.scr_active_ms = h_now(&G);
    G.host = "127.0.0.1";
    node_config_defaults(&cfg);
    G.ghost_hard = -1;
    G.partial_clean = -1;
    G.partial_area_pct = G.ghost_low = G.clean_fast = -1;
    cfg.board = &EDGEWEAVE_BOARD;
    cfg.token = "";
    for (i = 1; i < argc; ++i) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;

        if (strcmp(a, "--deep") == 0) { G.deep = 1; }
        else if (strcmp(a, "--verbose") == 0) { G.verbose = 1; }
        else if (strcmp(a, "--usb") == 0) { G.usb = 1; }
        else if (strcmp(a, "--battery-mode") == 0) { G.battery_mode = 1; }
        else if (strcmp(a, "--sim-boot") == 0) { G.sim_boot = 1; }
        else if (strcmp(a, "--no-fb-store") == 0) { G.no_fb_store = 1; }
        else if (strcmp(a, "--no-fb-scratch") == 0) { G.no_fb_scratch = 1; }
        else if (strcmp(a, "--on-publish-events") == 0) { G.on_publish_events = 1; }
        else if (strcmp(a, "--trust-unproven-hub") == 0) { cfg.trust_unproven_hub = 1; }   /* with --token only: the peer, which proved nothing, may write firmware and use Debug Mode (a simulation, a test) */
        else if (strcmp(a, "--fw-version") == 0 && v != NULL) { cfg.fw_version = v; ++i; }
        else if (v == NULL) { usage(argv[0]); return 2; }
        else if (strcmp(a, "--host") == 0) { G.host = v; ++i; }
        else if (strcmp(a, "--port") == 0) { G.port = atoi(v); ++i; }
        else if (strcmp(a, "--name") == 0) { name = v; ++i; }
        else if (strcmp(a, "--token") == 0) { cfg.token = v; ++i; }
        else if (strcmp(a, "--key-hex") == 0) {
            size_t n = strlen(v), k;
            if (n % 2 != 0 || n / 2 > sizeof(key)) { usage(argv[0]); return 2; }
            for (k = 0; k < n / 2; ++k) {
                int hi = hexval(v[2 * k]), lo = hexval(v[2 * k + 1]);
                if (hi < 0 || lo < 0) { usage(argv[0]); return 2; }
                key[k] = (uint8_t)(hi * 16 + lo);
            }
            key_len = n / 2;
            ++i;
        }
        else if (strcmp(a, "--state-dir") == 0) { G.state_dir = v; ++i; }
        else if (strcmp(a, "--temp") == 0) { G.temp = atof(v); G.have_temp = 1; ++i; }
        else if (strcmp(a, "--humidity") == 0) { G.humidity = atof(v); G.have_humidity = 1; ++i; }
        else if (strcmp(a, "--battery") == 0) { G.battery = atof(v); G.have_battery = 1; ++i; }
        else if (strcmp(a, "--battery-mv") == 0) { G.battery_mv = atof(v); G.have_battery_mv = 1; ++i; }
        else if (strcmp(a, "--wake") == 0) { G.wake = wake_from_name(v); ++i; }
        else if (strcmp(a, "--fail-present") == 0) { G.fail_present = atoi(v); ++i; }
        else if (strcmp(a, "--scene-gate") == 0) { G.gate_stash_remote = strcmp(v, "stash") == 0; ++i; }
        else if (strcmp(a, "--present-events") == 0) { G.present_events = 1; }
        else if (strcmp(a, "--present-block-ms") == 0) { G.present_block_ms = atoi(v); ++i; }
        else if (strcmp(a, "--present-settle-ms") == 0) { cfg.present_settle_ms = (uint32_t)atoi(v); ++i; }
        else if (strcmp(a, "--ghost-hard") == 0) { G.ghost_hard = atoi(v); ++i; }
        else if (strcmp(a, "--ghost-low") == 0) { G.ghost_low = atoi(v); ++i; }
        else if (strcmp(a, "--partial-clean") == 0) { G.partial_clean = atoi(v) != 0; ++i; }
        else if (strcmp(a, "--partial-area-pct") == 0) { G.partial_area_pct = atoi(v); ++i; }
        else if (strcmp(a, "--clean-fast") == 0) { G.clean_fast = atoi(v) != 0; ++i; }
        else if (strcmp(a, "--wake-key") == 0) { G.wake_key = atoi(v); ++i; }
        else if (strcmp(a, "--reset") == 0) { G.reset = v; ++i; }
        else if (strcmp(a, "--boot") == 0) { G.boot = (uint32_t)atoi(v); ++i; }
        else if (strcmp(a, "--power-record") == 0) { G.power_record = atoi(v); ++i; }
        else if (strcmp(a, "--ota-gate-refuse") == 0) { G.ota_gate_refuse = atoi(v); ++i; }
        else if (strcmp(a, "--ota-ask") == 0) { G.ota_ask = atoi(v); ++i; }
        else if (strcmp(a, "--rescue-delay-ms") == 0) { G.rescue_delay_ms = atoi(v); ++i; }
        else if (strcmp(a, "--crash-file") == 0) { G.crash_file = v; ++i; }
        else if (strcmp(a, "--trial-file") == 0) { G.trial_file = v; ++i; }
        else if (strcmp(a, "--debug-file") == 0) { G.debug_file = v; ++i; }
        else if (strcmp(a, "--debug-state") == 0) { G.debug_state = v; ++i; }
        else if (strcmp(a, "--trial-pending") == 0) { G.trial_pending = atoi(v); G.ota_switched = G.trial_pending != 0; ++i; }
        else if (strcmp(a, "--trial-windows") == 0) { G.trial_windows = (uint32_t)atoi(v); ++i; }
        else if (strcmp(a, "--factory") == 0) { G.factory_fail = strcmp(v, "fail") == 0; G.factory_none = strcmp(v, "none") == 0; ++i; }
        else if (strcmp(a, "--wait-ms") == 0) { cfg.wait_ms = (uint32_t)atoi(v); ++i; }
        else if (strcmp(a, "--linger-ms") == 0) { cfg.linger_ms = (uint32_t)atoi(v); ++i; }
        else if (strcmp(a, "--battery-idle-cap") == 0) { G.idle_cap_s = (uint32_t)atoi(v); ++i; }
        else if (strcmp(a, "--min-sleep") == 0) { cfg.min_sleep_s = (uint32_t)atoi(v); ++i; }
        else if (strcmp(a, "--backoff-base") == 0) { cfg.backoff_base_s = (uint32_t)atoi(v); ++i; }
        else if (strcmp(a, "--backoff-max") == 0) { cfg.backoff_max_s = (uint32_t)atoi(v); ++i; }
        else if (strcmp(a, "--standby-checkin") == 0) { cfg.standby_checkin_s = (uint32_t)atoi(v); ++i; }
        else if (strcmp(a, "--default-interval") == 0) { cfg.default_interval_s = (uint32_t)atoi(v); ++i; }
        else { usage(argv[0]); return 2; }
    }
    if (G.port <= 0 || G.port > 65535) {
        usage(argv[0]);
        return 2;
    }
    if (G.ghost_hard >= 0 || G.ghost_low >= 0 || G.partial_clean >= 0 || G.partial_area_pct >= 0 || G.clean_fast >= 0) {
        board = EDGEWEAVE_BOARD;
        if (G.partial_area_pct >= 0) {
            board.partial_area_pct = (unsigned)G.partial_area_pct;
        }
        if (G.ghost_low >= 0) {
            board.ghost_low = (unsigned)G.ghost_low;
        }
        if (G.clean_fast >= 0) {
            board.clean_fast = G.clean_fast;
        }
        if (G.ghost_hard >= 0) {
            board.ghost_hard = (unsigned)G.ghost_hard;
        }
        if (G.partial_clean >= 0) {
            board.partial_clean = G.partial_clean;
        }
        cfg.board = &board;
    }
    cfg.name = name;
    cfg.deep = G.deep;
    cfg.awake_forever = !G.deep;
    cfg.battery_mode = G.battery_mode;
    cfg.battery_idle_cap_s = G.idle_cap_s;
    cfg.trial_windows = G.trial_windows;
    cfg.touch_calibration = 1;       /* h_touch 給的是原始座標（見 h_touch）；板子沒有 input.touch 時三個方法根本不會被宣告 */
    if (key_len != 0u) {
        cfg.key = key;
        cfg.key_len = key_len;
    }
    memset(&plat, 0, sizeof(plat));
    plat.ctx = &G;
    plat.net_connect = h_connect; plat.net_fail = h_net_fail; plat.net_send = h_send; plat.net_recv = h_recv; plat.net_close = h_close;
    plat.now_ms = h_now; plat.random = h_random; plat.display_present = h_present; plat.display_present_ex = h_present_ex;
    plat.store_get = h_get; plat.store_put = h_put; plat.read_sensor = h_sensor; plat.wake_reason = h_wake;
    plat.poll_button = h_button; plat.poll_key = h_key; plat.wake_key = h_wake_key; plat.led_set = h_led; plat.tone_play = h_tone;
    plat.poll_touch = h_touch; plat.deep_sleep = h_sleep; plat.log = h_log;
    plat.wired_present = h_wired_present; plat.wired_wait = h_wired_wait;
    plat.ota_begin = h_ota_begin; plat.ota_write = h_ota_write; plat.ota_finish = h_ota_finish;
    plat.ota_gate = G.ota_gate_refuse > 0 ? h_ota_gate : NULL;
    plat.ota_ask = G.ota_ask ? h_ota_ask : NULL;
    plat.ota_abort = h_ota_abort; plat.ota_info = h_ota_info; plat.ota_mark_valid = h_ota_mark_valid;
    plat.restart = h_restart;
    plat.ota_boot_factory = G.factory_none ? NULL : h_ota_boot_factory;
    plat.backlight_set = h_backlight_set; plat.backlight_get = h_backlight_get;
    plat.screen_off = h_screen_off; plat.screen_idle = h_screen_idle; plat.screen_poll = h_screen_poll; plat.screen_wake = h_screen_wake;
    plat.screen_is_on = h_screen_is_on;
    plat.lock = h_lock; plat.unlock = h_unlock; plat.on_publish = h_on_publish;
    plat.scene_gate = h_scene_gate; plat.scene_stash = h_scene_stash;
    if (G.sim_boot) { boot_sim(&G, G.wake == NODE_WAKE_FIRST_BOOT ? "first_boot" : G.wake == NODE_WAKE_TIMER ? "timer" : "other"); }
    if (G.sim_boot || G.reset != NULL || G.boot != 0u) { plat.boot_info = h_boot_info; }
    if (G.power_record) { plat.power_record = h_power_record; plat.power_record_sent = h_power_record_sent; }
    if (molt_logring_init(&LOGRING, LOGBUF, sizeof(LOGBUF), (uint32_t)getpid() ^ (uint32_t)time(NULL)) != 0) {
        return 4;
    }
    plat.log_tail = h_log_tail;
    if (G.crash_file != NULL) {
        plat.crash_last = h_crash_last;
        plat.crash_ack = h_crash_ack;
    }
    if (G.trial_file != NULL) {
        plat.trial_read = h_trial_read;
        plat.trial_ack = h_trial_ack;
    }
    if (G.debug_file != NULL) {
        plat.debug_status = h_debug_status;
        plat.debug_enable = h_debug_enable;
        plat.debug_disable = h_debug_disable;
        plat.debug_read = h_debug_read;
        plat.debug_ack = h_debug_ack;
    }
    if (cfg.fw_version == NULL) { cfg.fw_version = "host-0"; }
    {
        size_t fb_bytes = G.no_fb_scratch ? (size_t)EDGEWEAVE_BOARD.scene.width * (size_t)EDGEWEAVE_BOARD.scene.height : node_fb_needed(&EDGEWEAVE_BOARD);

        FB = (uint8_t *)calloc(1, fb_bytes);
        if (FB == NULL || node_init(&N, &cfg, &plat, FB, fb_bytes) != 0) {
            fprintf(stderr, "node: init failed\n");
            return 4;
        }
    }
    if (G.state_dir != NULL) {
        (void)mkdir(G.state_dir, 0700);
    }
    if (G.trial_file != NULL) {
        ew_tl_flash fl;
        memset(&fl, 0, sizeof(fl));   /* erase_gate 等新欄位留 NULL；debug 那份在下面自己設 */
        uint8_t ff[EW_TL_SECTOR];
        long have;

        TLF = fopen(G.trial_file, "r+b");
        if (TLF == NULL) { TLF = fopen(G.trial_file, "w+b"); }
        if (TLF == NULL) { return 4; }
        fseek(TLF, 0, SEEK_END);
        have = ftell(TLF);
        memset(ff, 0xff, sizeof(ff));
        for (; have < (long)(TRIAL_SECTORS * EW_TL_SECTOR); have += (long)sizeof(ff)) { fwrite(ff, 1, sizeof(ff), TLF); }   /* 新的 flash 是全 0xFF */
        fl.ctx = NULL; fl.read = tl_fread; fl.write = tl_fwrite; fl.erase = tl_ferase; fl.size = TRIAL_SECTORS * EW_TL_SECTOR;
        if (ew_tl_init(&TL, &fl) != 0) { return 4; }
        TLSRC.log_tail = h_log_tail;
        TLSRC.ctx = &G;
        (void)ew_tl_end_previous(&TL, G.reset != NULL ? G.reset : "power_on");      /* 上一次試開機的結局＝這次開機的重置原因 */
        tl_on = 1;
        if (G.trial_pending && ew_tl_begin(&TL, cfg.fw_version, "hostapp", h_now(NULL)) != 0) { return 4; }
        atexit(tl_at_exit);
        tl_pump(0);
    }
    if (G.debug_file != NULL) {
        ew_tl_flash fl;
        memset(&fl, 0, sizeof(fl));   /* erase_gate 等新欄位留 NULL；debug 那份在下面自己設 */
        uint8_t ff[EW_TL_SECTOR];
        long have;
        FILE *sf;

        DBGF = fopen(G.debug_file, "r+b");
        if (DBGF == NULL) { DBGF = fopen(G.debug_file, "w+b"); }
        if (DBGF == NULL) { return 4; }
        fseek(DBGF, 0, SEEK_END);
        have = ftell(DBGF);
        memset(ff, 0xff, sizeof(ff));
        for (; have < (long)(TRIAL_SECTORS * EW_TL_SECTOR); have += (long)sizeof(ff)) { fwrite(ff, 1, sizeof(ff), DBGF); }
        fl.ctx = NULL; fl.read = dbg_fread; fl.write = dbg_fwrite; fl.erase = dbg_ferase; fl.size = TRIAL_SECTORS * EW_TL_SECTOR; fl.erase_gate = dbg_erase_gate;
        if (ew_tl_init(&DBG, &fl) != 0) { return 4; }
        DBGSRC.log_tail = h_log_tail;
        DBGSRC.ctx = &G;
        ew_db_init(&DBS, NULL);
        dbg_boots = 0u;
        if (G.debug_state != NULL && (sf = fopen(G.debug_state, "r+b")) != NULL) {
            ew_db_state saved;
            uint32_t saved_boots = 0u;
            if (fread(&saved, sizeof(saved), 1, sf) == 1 &&
                fread(&saved_boots, sizeof(saved_boots), 1, sf) == 1 &&
                fread(&dbg_session_boot, sizeof(dbg_session_boot), 1, sf) == 1) {
                ew_db_init(&DBS, &saved);
            }
            fclose(sf);
            dbg_boots = saved_boots;
        }
        ++dbg_boots;                       /* 這次行程＝一次開機 */
        dbg_on = 1;
        dbg_last_ms = h_now(NULL);
        (void)ew_tl_end_previous(&DBG, G.reset != NULL ? G.reset : "power_on");   /* 上一次開機那段除錯 log 到這裡收尾，Hub 下次連上讀得到 */
        dbg_begin_if_needed();           /* 額度還在（NVS 還記得開著）就繼續寫這次 */
        atexit(dbg_at_exit);
        dbg_persist();
        dbg_pump(0);
    }
    for (;;) {
        if (node_run_cycle(&N) != 0) {
            return 4;
        }
        if (!G.deep) {
            return N.result.connected ? 0 : 3;       /* awake：連線結束就結束 */
        }
    }
}
