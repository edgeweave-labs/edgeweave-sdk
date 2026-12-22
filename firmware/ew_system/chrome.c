/* 外框（ui.chrome）：每個前景 app 最上面的狀態列與 app 標題列、最下面的軟鍵窄帶，全部由系統畫。這個檔案決定外框長什麼樣（ew_chrome_build 把它變成元素），
 * 也是唯一決定「app 可以畫的矩形」的地方（ew_chrome_rect）：狀態列、標題列、軟鍵窄帶的高度只在這裡算一次。把元素附加到 app 場景上的是 scene_compose.c。
 *
 * 為什麼由系統畫：每個 app 自己畫狀態列會有十份不一樣的複本（時間、鈴鐺、Wi-Fi、電量、點鈴鐺跳到通知…），而且 SD 卡來的 app 沒有系統 app 的函式庫；
 * 系統畫的話 app 只要選 full／bare／fullscreen，狀態列的內容、版面與點擊全在 C 裡一份。
 *
 * 畫的方式：app 的每一次 show 經過 apphost 時，scene_compose.c 把外框的元素附加在場景的 elements 最後面（疊在最上面）才交給節點：先擦白（app 不小心畫進去的看不到）、再畫上去。
 * 場景最後一張（pre-compose）記在 s->lastshow：分鐘到了、未讀數或連線變了，系統拿它重畫外框（ew_chrome_refresh），不用 app 重畫。
 *
 * 版面（寬高是板子宣告的場景，1 bit；下面的 y 是由上往下的位置，B＝狀態列的高 ew_chrome_bar_h：shell 的 chrome.bar_h，沒給是 38）：
 *   狀態列 y＝0 到 B-1：左邊時間；右邊由右往左 電量％、電池（有外部供電時左邊多一個閃電）、網路（Wi-Fi 五張圖之一，或 4G）、鈴鐺與未讀數（有未讀才畫，沒有就沒有鈴鐺也點不到）；最下面 2 px 一條粗線；上面的東西對著粗線以上那一塊的中線排（bar_layout），字的大小是 shell 的 chrome.bar_px（沒給是 16）。
 *   標題列 y＝B 到 B+59（full）：28 px 標題（有返回箭頭時右移）、右邊的齒輪（app 有設定頁才有）、最下面 2 px 一條線。
 *   軟鍵窄帶（有標籤時）：最下面 36 px。 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

#define SK_TEXT_PX 16                /* 軟鍵標籤：窄帶的高是固定的（EW_SK_STRIP_H），不跟著狀態列的字級 */
#define BAR_RULE_H 2
#define BAR_TEXT_DROP 2              /* 狀態列的字比中線低這麼多：行盒上半是留白，數字的墨看起來才和圖示同一排 */
#define TITLE_PX 28
#define MARGIN 16
#define STATUS_CACHE_MS 30000u

/* 小圖示：用字串畫的 1 bpp 點陣（# 是黑點）。鈴鐺與 Wi-Fi 的五張圖只有一份來源：runtime/icons 底下的 .art 檔，runtime/embed.py 同時把它編成這裡用的 C 陣列（rt_embed.c，NULL 結尾）
 * 和 weave.ui 的 bell／wifi_* 遮罩，所以兩邊不可能不一樣；下面只有狀態列自己才有的圖示（閃電、齒輪）。 */
extern const char *const rt_icon_bell_default[];
extern const char *const rt_icon_wifi_good[];
extern const char *const rt_icon_wifi_fair[];
extern const char *const rt_icon_wifi_weak[];
extern const char *const rt_icon_wifi_none[];
extern const char *const rt_icon_wifi_sleep[];
extern const char *const rt_icon_wifi_borrow[];
/* 順序就是 wifi_level.h 的 EW_WIFI_ICON_* */
static const char *const *const ART_WIFI[EW_WIFI_ICON_COUNT] = {rt_icon_wifi_good, rt_icon_wifi_fair, rt_icon_wifi_weak, rt_icon_wifi_none, rt_icon_wifi_sleep, rt_icon_wifi_borrow};
/* 實心小閃電（11×16）：有外部供電時畫在電池圖示的左邊 */
static const char *const ART_BOLT[] = {"...........", "......###..", ".....###...", ".....###...", "....###....", "...###.....", "..####.....", "..########.", ".########..",
                                        ".....####..", "....####...", "....###....", "....###....", "....##.....", "...##......", "..........."};
static const char *const ART_GEAR[] = {".......##.......", "..##...##...##..", ".####.####.####.", "..############..", "...####..####...", ".#####....#####.", "..####....####..",
                                        "####........####", "####........####", "..####....####..", ".#####....#####.", "...####..####...", "..############..", ".####.####.####.", "..##...##...##..", ".......##......."};

/* 漫遊的標記（9×9）：「4G」旁邊的一個 R。登記在漫遊網路上的 4G 才畫（net.status 的 roaming）；漫遊可能有費用，狀態列要看得出來。不在 owner 的畫布上：隨 NET-1U 提出（docs/design/metalio-ui.md），owner 確認或重畫。 */
static const char *const ART_ROAM[] = {"########.", "##.....##", "##.....##", "##.....##", "########.", "##..##...", "##...##..", "##....##.", "##.....##"};

static int art_rows(const char *const *art)
{
    int n = 0;
    while (art[n] != NULL) {
        ++n;
    }
    return n;
}

int ew_screen_w(const ew_system *s)
{
    return s->node->cfg.board->scene.width;
}

int ew_screen_h(const ew_system *s)
{
    return s->node->cfg.board->scene.height;
}

int ew_chrome_bar_h(const ew_system *s)
{
    const int h = s->p.shell->chrome.bar_h;
    return h > 0 ? h : EW_CHROME_DEFAULT_BAR_H;
}

static int bar_px(const ew_system *s)
{
    const int px = s->p.shell->chrome.bar_px;
    return px > 0 ? px : EW_CHROME_DEFAULT_BAR_PX;
}

static int top_h(const ew_system *s)
{
    if (s->chrome_mode == EW_CHROME_FULLSCREEN) {
        return 0;
    }
    return s->chrome_mode == EW_CHROME_FULL ? ew_chrome_bar_h(s) + EW_CHROME_TITLE_H : ew_chrome_bar_h(s);
}

void ew_chrome_rect(const ew_system *s, int *x, int *y, int *w, int *h)
{
    const int top = top_h(s);
    const int bottom = ew_softkeys_usable_h(s);          /* 窄帶的上緣（沒有標籤＝整個螢幕高） */

    *x = 0;
    *y = top;
    *w = ew_screen_w(s);
    *h = bottom - top;
}

void ew_chrome_reset(ew_system *s, const ew_app_def *def)
{
    s->chrome_mode = def != NULL ? def->chrome : EW_CHROME_FULL;
    s->chrome_back = 0;
    s->chrome_title[0] = '\0';
    s->chrome_sig = 0xFFFFFFFFu;
    s->chrome_touch = 0;
    memset(s->hit_bell, 0, sizeof(s->hit_bell));
    memset(s->hit_gear, 0, sizeof(s->hit_gear));
    memset(s->hit_back, 0, sizeof(s->hit_back));
}

/* ---- 資料來源（狀態列畫什麼） */

/* 電量、外部供電與 4G、借網路的狀態：plat.status 要讀電量計（I2C），所以快取 30 秒；整分鐘、sys.status 與外部供電的邊緣（ew_system_charging_changed）會更新它 */
static void apply_status(ew_system *s, const ew_status *st)
{
    s->bat_pct = st->battery;
    s->bat_charging = st->charging;
    s->cell_up = st->cellular != 0;
    s->cell_state = (uint8_t)(st->cellular != 0 ? EW_CELLST_UP : st->cellular_state);
    s->cell_roaming = (uint8_t)(st->cellular != 0 && st->cellular_roaming != 0);
    memcpy(s->cell_carrier, st->cellular != 0 ? st->cellular_carrier : "", sizeof(s->cell_carrier));
    s->cell_carrier[sizeof(s->cell_carrier) - 1] = '\0';
    s->borrow_up = st->borrowed != 0;
    s->borrow_paired = st->borrow_paired != 0;
    s->borrow_fault = st->borrow_fault != 0;
    ew_net_note_status(s, st);                      /* Wi-Fi：是不是被刻意關著、訊號等級（prov_net.c 擁有，帶遲滯） */
}

static void sample_status(ew_system *s, int force)
{
    const uint32_t now = s->p.now_ms(s->p.ctx);

    if (!force && s->bat_valid && (uint32_t)(now - s->bat_at) < STATUS_CACHE_MS) {
        return;
    }
    s->bat_valid = 1;
    s->bat_at = now;
    s->bat_pct = -1;
    s->bat_charging = -1;
    s->cell_up = s->borrow_up = s->borrow_paired = s->borrow_fault = 0;
    s->cell_state = EW_CELLST_ABSENT;
    s->cell_roaming = 0;
    s->cell_carrier[0] = '\0';
    {
        ew_status st;
        memset(&st, 0, sizeof(st));
        st.battery = -1;
        st.charging = -1;
        st.heap_free_kb = -1;
        if (s->p.status != NULL) {
            s->p.status(s->p.ctx, &st);
        }
        apply_status(s, &st);                       /* 平台不回報＝電量不知道、沒有 4G、Wi-Fi 圖示一律「好」 */
    }
}

void ew_chrome_resample(ew_system *s)
{
    sample_status(s, 1);
}

void ew_chrome_note_status(ew_system *s, const ew_status *st)
{
    s->bat_valid = 1;
    s->bat_at = s->p.now_ms(s->p.ctx);
    apply_status(s, st);
}

typedef struct {
    int have_time, h, mi;
    unsigned unread;
    int link;
    int wifi_icon;                                  /* EW_WIFI_ICON_*（prov_net.c 的 ew_net_wifi_icon） */
    int roaming;                                    /* 4G 是漫遊的（只在 link 是 cellular 時有意義） */
    int battery;
    int charging;
} bar_data;

static void bar_read(ew_system *s, bar_data *d)
{
    node_clock c;

    memset(d, 0, sizeof(*d));
    if (s->node->plat.clock_now != NULL && s->node->plat.clock_now(s->node->plat.ctx, &c) == 0 && c.source != NULL && strcmp(c.source, "none") != 0) {
        d->have_time = 1;
        d->h = c.h;
        d->mi = c.mi;
    }
    sample_status(s, 0);
    d->unread = ew_notify_unread(s);
    d->link = ew_net_link(s);
    d->wifi_icon = ew_net_wifi_icon(s);
    d->roaming = d->link == EW_LINK_CELLULAR && s->cell_roaming != 0;
    d->battery = s->bat_pct;
    d->charging = s->bat_charging == 1;
}

static uint32_t fnv(uint32_t h, uint32_t v)
{
    unsigned i;
    for (i = 0; i < 4; ++i) {
        h = (h ^ ((v >> (8 * i)) & 0xFFu)) * 16777619u;
    }
    return h;
}

/* 狀態列與標題列現在該畫的內容的指紋：和上次畫上去的一樣就不用重畫 */
static uint32_t bar_sig(const ew_system *s, const bar_data *d)
{
    uint32_t h = 2166136261u;
    const char *t;

    h = fnv(h, (uint32_t)d->have_time);
    h = fnv(h, (uint32_t)(d->h * 60 + d->mi));
    h = fnv(h, d->unread);
    h = fnv(h, (uint32_t)d->link);
    h = fnv(h, (uint32_t)d->roaming);
    h = fnv(h, (uint32_t)d->wifi_icon);             /* 圖示本身（不是原始的 dBm）：訊號在等級之內抖動不會讓狀態列重畫 */
    h = fnv(h, (uint32_t)(d->battery + 1));
    h = fnv(h, (uint32_t)d->charging);
    h = fnv(h, s->chrome_mode);
    h = fnv(h, s->chrome_back);
    h = fnv(h, ew_softkeys_active(s));
    for (t = s->chrome_title; *t != '\0'; ++t) {
        h = fnv(h, (uint8_t)*t);
    }
    return h;
}

/* 電池：外框＋電量條，右緣在 right、垂直置中在 cy；回傳左緣 */
static int add_battery(ew_items *c, int right, int cy, int pct)
{
    const int w = 24, h = 12, x = right - w - 3, y = cy - h / 2;

    ew_items_rect(c, x, y, w, h, "black", 0, 2);
    ew_items_rect(c, x + w, y + 3, 3, h - 6, "black", 1, 0);
    if (pct >= 0) {
        int fill = (w - 6) * (pct > 100 ? 100 : pct) / 100;
        ew_items_rect(c, x + 3, y + 3, fill < 1 ? 1 : fill, h - 6, "black", 1, 0);
    }
    return x;
}

static void set_hit(int16_t *hit, int x, int y, int w, int h)
{
    hit[0] = (int16_t)x;
    hit[1] = (int16_t)y;
    hit[2] = (int16_t)w;
    hit[3] = (int16_t)h;
}

/* 狀態列裡一排東西的垂直位置：全部由列高與字型的行高算出來 */
typedef struct {
    int mid;                                        /* 粗線以上那一塊的中線：電池與圖示對著它 */
    int text_y;                                     /* 字的行盒頂端 */
    int base_y;                                     /* 字的基線：漫遊的小 R 站在上面 */
} bar_layout;

static bar_layout layout_bar(const ew_system *s)
{
    const ew_font *f = s->p.font_for_px != NULL ? s->p.font_for_px(s->p.ctx, bar_px(s)) : NULL;
    bar_layout l;

    l.mid = (ew_chrome_bar_h(s) - BAR_RULE_H) / 2;
    l.text_y = l.mid + BAR_TEXT_DROP - (f != NULL ? (int)ew_font_line_height(f) / 2 : 0);
    l.base_y = l.text_y + (f != NULL ? (int)f->ascent : 0);
    return l;
}

/* 狀態列：左邊時間，右邊由右往左 電量％、電池（有外部供電時左邊多一個閃電）、網路、鈴鐺與未讀數；擦白在前、粗線在後 */
static void build_bar(ew_items *c, const bar_data *d)
{
    ew_system *s = c->s;
    const int W = ew_screen_w(s), px = bar_px(s), bar_h = ew_chrome_bar_h(s);
    const bar_layout l = layout_bar(s);
    int x = W - MARGIN, w;
    char buf[16];

    ew_items_rect(c, 0, 0, W, top_h(s), "white", 1, 0);                      /* 先擦白：app 不小心畫進外框的東西看不到 */
    if (d->have_time) {
        snprintf(buf, sizeof(buf), "%d:%02d", d->h, d->mi);
        (void)ew_items_text(c, px, buf, MARGIN, l.text_y, 120, 0, NULL);
    }
    if (d->battery >= 0) {
        snprintf(buf, sizeof(buf), "%d%%", d->battery);
        w = ew_items_text(c, px, buf, x, l.text_y, 80, 1, NULL);
        x -= w + 4;
        x = add_battery(c, x, l.mid, d->battery);
        if (d->charging) {                                                       /* 有外部供電（充電中或充滿還插著）：電池左邊一個實心閃電 */
            x -= 4;
            w = ew_items_art(c, ART_BOLT, 16, x - 11, l.mid - 8);
            x -= (w > 0 ? w : 11);
        }
        x -= 10;
    }
    if (d->link == EW_LINK_CELLULAR) {
        if (d->roaming) {                                                        /* 漫遊：「4G」右邊多一個小 R（右緣對著 x） */
            (void)ew_items_art(c, ART_ROAM, art_rows(ART_ROAM), x - 9, l.base_y - art_rows(ART_ROAM));
            x -= 9 + 4;
        }
        w = ew_items_text(c, px, "4G", x, l.text_y, 60, 1, NULL);
        x -= w + 12;
    } else {
        const char *const *art = ART_WIFI[d->wifi_icon];                         /* 好、普通、弱、沒有網路（斜線）、網路休眠（z）、借網路（箭頭）：每一張就是一份完整的點陣，右緣對著 x */
        const int aw = (int)strlen(art[0]);
        (void)ew_items_art(c, art, art_rows(art), x - aw, l.mid - 7);
        x -= aw + 12;
    }
    if (d->unread > 0) {                                                         /* 有未讀才畫鈴鐺（和數字）；沒有就什麼都沒有，點擊區也是空的（forget_hits） */
        const int bx = x;
        snprintf(buf, sizeof(buf), "%u", d->unread);
        w = ew_items_text(c, px, buf, x, l.text_y, 60, 1, NULL);
        x -= w + 4;
        (void)ew_items_art(c, rt_icon_bell_default, art_rows(rt_icon_bell_default), x - 16, l.mid - 7);
        set_hit(s->hit_bell, x - 24, 0, bx - x + 40, bar_h);
    }
    ew_items_rect(c, 0, bar_h - BAR_RULE_H, W, BAR_RULE_H, "black", 1, 0);
}

/* 標題列（full）：標題（有返回箭頭時右移）、右邊的齒輪、下面一條線 */
static void build_title(ew_items *c)
{
    ew_system *s = c->s;
    const int W = ew_screen_w(s), y0 = ew_chrome_bar_h(s);
    int x = 20, avail;
    char title[EW_CHROME_TITLE_MAX];
    const char *src = s->chrome_title[0] != '\0' ? s->chrome_title : (s->fg_def != NULL ? s->fg_def->name : "");
    const int gear = s->fg_def != NULL && s->fg_def->ndecls > 0;
    size_t n;

    if (s->chrome_back) {
        const int bw = ew_items_text(c, TITLE_PX, "\xE2\x80\xB9", 20, y0 + 8, 60, 0, NULL);      /* ‹ */
        set_hit(s->hit_back, 0, y0, 88, EW_CHROME_TITLE_H);
        x = 20 + (bw > 0 ? bw : 12) + 14;
    }
    avail = W - x - (gear ? 64 : 20);
    snprintf(title, sizeof(title), "%s", src);
    n = strlen(title);
    for (;;) {                                                                    /* 一行放不下就從尾巴一個字一個字拿掉 */
        const ew_font *f = s->p.font_for_px != NULL ? s->p.font_for_px(s->p.ctx, TITLE_PX) : NULL;
        int mw = 0, mh = 0, miss = 0;
        if (f == NULL || n == 0) {
            break;
        }
        if (ew_text_render(f, title, n, 4096, c->scratch + c->used, c->cap - c->used - 32u, &mw, &mh, &miss) == EW_FONT_OK && mw <= avail) {
            break;
        }
        do {
            --n;
        } while (n > 0 && ((unsigned char)title[n] & 0xC0u) == 0x80u);
        title[n] = '\0';
    }
    (void)ew_items_text(c, TITLE_PX, title, x, y0 + 8, avail > 40 ? avail : 40, 0, NULL);
    if (gear) {
        (void)ew_items_art(c, ART_GEAR, 16, W - 20 - 16, y0 + 14);
        set_hit(s->hit_gear, W - 72, y0, 72, EW_CHROME_TITLE_H);
    }
    ew_items_rect(c, 20, y0 + EW_CHROME_TITLE_H - 2, W - 40, 2, "black", 1, 0);
}

/* 軟鍵窄帶：擦白、細線、兩顆鍵的標籤（中心對著實體鍵，x 是 shell 的 soft_x） */
static void build_strip(ew_items *c)
{
    ew_system *s = c->s;
    const int W = ew_screen_w(s), y0 = ew_screen_h(s) - (int)EW_SK_STRIP_H;
    int k;

    ew_items_rect(c, 0, y0, W, (int)EW_SK_STRIP_H, "white", 1, 0);
    ew_items_rect(c, 0, y0, W, 1, "black", 1, 0);
    for (k = 0; k < EW_SK_KEYS; ++k) {
        int mh = 0, mw;
        if (s->sk_label[k][0] == '\0') {
            continue;
        }
        mw = ew_items_text(c, SK_TEXT_PX, s->sk_label[k], s->p.shell->keys.soft_x[k], 0, 150, 2, &mh);
        if (mw > 0) {
            ew_item *it = &c->it[c->n - 1];
            if (it->x + mw > W - 2) {
                it->x = W - 2 - mw;
            }
            if (it->x < 2) {
                it->x = 2;
            }
            it->y = y0 + ((int)EW_SK_STRIP_H - mh) / 2 + 1;
        }
    }
}

/* ---- Building the chrome items (scene_compose.c appends them to the scene) */

/* The chrome of the foreground app: status bar, title row, soft key strip. Also the one place that sets the hit rectangles the touch handler uses. */
void ew_chrome_forget_hits(ew_system *s)
{
    memset(s->hit_bell, 0, sizeof(s->hit_bell));
    memset(s->hit_gear, 0, sizeof(s->hit_gear));
    memset(s->hit_back, 0, sizeof(s->hit_back));
}

void ew_chrome_build(ew_items *c)
{
    ew_system *s = c->s;
    bar_data d;

    ew_chrome_forget_hits(s);
    if (s->chrome_mode == EW_CHROME_FULLSCREEN && !ew_softkeys_active(s)) {
        return;
    }
    bar_read(s, &d);
    if (s->chrome_mode != EW_CHROME_FULLSCREEN) {
        build_bar(c, &d);
        if (s->chrome_mode == EW_CHROME_FULL) {
            build_title(c);
        }
    }
    if (ew_softkeys_active(s)) {
        build_strip(c);
    }
    c->chrome_sig = bar_sig(s, &d);
    c->chrome_built = 1;
}

/* ---- 重畫與點擊 */

void ew_chrome_refresh(ew_system *s, int force)
{
    bar_data d;

    if (s->fg_kind != EW_FG_APP || s->chrome_mode == EW_CHROME_FULLSCREEN || s->lastshow_len == 0 || s->standby) {
        return;
    }
    if (force) {
        sample_status(s, 1);
    }
    bar_read(s, &d);
    if (!force && bar_sig(s, &d) == s->chrome_sig) {
        return;                                     /* 外框的內容沒變：什麼都不做（墨水屏：沒變就不刷） */
    }
    ew_present_last(s, NULL);
}

static int in_rect(const int16_t *h, int x, int y)
{
    return h[2] > 0 && x >= h[0] && x < h[0] + h[2] && y >= h[1] && y < h[1] + h[3];
}

static void deliver_kind(ew_system *s, const char *kind, const char *name, const uint8_t *cbor, size_t len)
{
    unsigned i;
    for (i = 0; i < s->nlcaps; ++i) {
        if (strcmp(s->lcaps[i].kind, kind) == 0) {
            ew_apphost_deliver_data(s, &s->lcaps[i], name, cbor, len);
            ew_fg_after_turn(s);
            return;
        }
    }
}

/* 一次點擊落在外框的某個區域：鈴鐺（前景 app 沒訂閱 bell 就去首頁的通知片）、返回箭頭（送 back）、齒輪（開這個 app 的設定頁） */
static void act_tap(ew_system *s, int x, int y)
{
    if (in_rect(s->hit_bell, x, y)) {
        if (ew_apphost_subscribed_data(s, "ui.chrome", "bell")) {
            uint8_t buf[24];
            ncbor_w w;
            ncbor_w_init(&w, buf, sizeof(buf));
            ncbor_w_map(&w, 1);
            ncbor_w_text(&w, "unread");
            ncbor_w_int(&w, ew_notify_unread(s));
            deliver_kind(s, "ui.chrome", "bell", buf, w.len);
        } else {
            s->home_panel = 1;                       /* 和左鍵長按同一條路：首頁的通知片 */
            ew_fg_go_home(s, NULL);
        }
    } else if (s->chrome_back && in_rect(s->hit_back, x, y)) {
        uint8_t buf[EW_CHROME_TITLE_MAX + 16];
        ncbor_w w;
        ncbor_w_init(&w, buf, sizeof(buf));
        ncbor_w_map(&w, 1);
        ncbor_w_text(&w, "title");
        ncbor_w_text(&w, s->chrome_title);
        deliver_kind(s, "ui.chrome", "back", buf, w.len);
    } else if (in_rect(s->hit_gear, x, y) && s->fg_def != NULL && ew_app_find(s, "settings") != NULL) {
        snprintf(s->open_arg, sizeof(s->open_arg), "%s", s->fg_def->id);
        ew_fg_launch(s, "settings", NULL);
    }
}

int ew_chrome_touch(ew_system *s, int kind, int x, int y)
{
    const int top = top_h(s);

    if (s->fg_kind != EW_FG_APP || top == 0) {
        s->chrome_touch = 0;
        return 0;
    }
    if (kind == 2) {                                 /* down */
        s->chrome_touch = y < top ? 1 : 0;
        return s->chrome_touch;
    }
    if (kind == 3) {                                 /* move */
        return s->chrome_touch == 1;
    }
    if (kind == 4) {                                 /* up：之後如果是輕點，緊跟著會有一個 tap */
        if (s->chrome_touch == 1) {
            s->chrome_touch = 2;
            return 1;
        }
        return 0;
    }
    if (kind == 1) {                                 /* tap */
        const int mine = s->chrome_touch == 2 || y < top;
        s->chrome_touch = 0;
        if (mine && y < top) {
            act_tap(s, x, y);
        }
        return mine;
    }
    return 0;
}

/* ---- ui.chrome 能力 */

static void rect_put(ncbor_w *w, const ew_system *s)
{
    int x, y, ww, h;
    ew_chrome_rect(s, &x, &y, &ww, &h);
    ncbor_w_map(w, 4);
    ncbor_w_text(w, "x");
    ncbor_w_int(w, x);
    ncbor_w_text(w, "y");
    ncbor_w_int(w, y);
    ncbor_w_text(w, "w");
    ncbor_w_int(w, ww);
    ncbor_w_text(w, "h");
    ncbor_w_int(w, h);
}

const char *ew_chrome_mode_name(int m)
{
    return m == EW_CHROME_FULL ? "full" : (m == EW_CHROME_BARE ? "bare" : "fullscreen");
}

size_t ew_prov_chrome(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    ncbor_w w;

    if (strcmp(method, "get") == 0) {
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, 4);
        ncbor_w_text(&w, "mode");
        ncbor_w_text(&w, ew_chrome_mode_name(s->chrome_mode));
        ncbor_w_text(&w, "title");
        ncbor_w_text(&w, s->chrome_title[0] != '\0' ? s->chrome_title : (s->fg_def != NULL ? s->fg_def->name : ""));
        ncbor_w_text(&w, "back");
        ncbor_w_bool(&w, s->chrome_back);
        ncbor_w_text(&w, "rect");
        rect_put(&w, s);
        return w.overflow ? ew_result_error(s, "too_large") : w.len;
    }
    if (strcmp(method, "set") == 0) {
        ncbor_r r;
        uint64_t outer, pairs, o, i;
        int mode = s->chrome_mode, back = s->chrome_back;
        char title[EW_CHROME_TITLE_MAX];
        int have_title = 0;

        ncbor_r_init(&r, args, n);
        if (n == 0 || ncbor_r_map(&r, &outer) != 0) {
            return ew_result_error(s, "bad_args: need a table: set({ mode, title, back })");
        }
        for (o = 0; o < outer; ++o) {
            const char *ok;
            size_t okl;
            if (ew_r_str(&r, &ok, &okl) != 0) {
                return ew_result_error(s, "bad_args");
            }
            if (!(okl == 4 && memcmp(ok, "opts", 4) == 0)) {
                if (ncbor_r_skip(&r) != 0) {
                    return ew_result_error(s, "bad_args");
                }
                continue;
            }
            if (ncbor_r_map(&r, &pairs) != 0) {
                return ew_result_error(s, "bad_args: need a table: set({ mode, title, back })");
            }
            for (i = 0; i < pairs; ++i) {
                const char *k;
                size_t kl;
                if (ew_r_str(&r, &k, &kl) != 0) {
                    return ew_result_error(s, "bad_args");
                }
                if (kl == 4 && memcmp(k, "mode", 4) == 0) {
                    const char *v;
                    size_t vl;
                    if (ew_r_str(&r, &v, &vl) != 0) {
                        if (ncbor_r_skip(&r) != 0) {
                            return ew_result_error(s, "bad_args: mode");
                        }
                        continue;                                  /* nil：不變 */
                    }
                    if (vl == 4 && memcmp(v, "full", 4) == 0) {
                        mode = EW_CHROME_FULL;
                    } else if (vl == 4 && memcmp(v, "bare", 4) == 0) {
                        mode = EW_CHROME_BARE;
                    } else if (vl == 10 && memcmp(v, "fullscreen", 10) == 0) {
                        mode = EW_CHROME_FULLSCREEN;
                    } else {
                        return ew_result_error(s, "bad_args: mode must be full, bare or fullscreen");
                    }
                } else if (kl == 5 && memcmp(k, "title", 5) == 0) {
                    const char *v;
                    size_t vl, m = 0;
                    if (ew_r_str(&r, &v, &vl) != 0) {
                        if (ncbor_r_skip(&r) != 0) {
                            return ew_result_error(s, "bad_args: title");
                        }
                        continue;
                    }
                    while (m < vl && m < sizeof(title) - 1u) {
                        ++m;
                    }
                    if (m < vl) {                                  /* 不切斷 UTF-8 */
                        while (m > 0 && ((unsigned char)v[m] & 0xC0u) == 0x80u) {
                            --m;
                        }
                    }
                    memcpy(title, v, m);
                    title[m] = '\0';
                    have_title = 1;
                } else if (kl == 4 && memcmp(k, "back", 4) == 0) {
                    int b = 0;
                    if (ncbor_r_bool(&r, &b) != 0) {
                        r.err = 0;
                        if (ncbor_r_skip(&r) != 0) {
                            return ew_result_error(s, "bad_args: back");
                        }
                        continue;
                    }
                    back = b != 0;
                } else if (ncbor_r_skip(&r) != 0) {
                    return ew_result_error(s, "bad_args");
                }
            }
        }
        s->chrome_mode = (uint8_t)mode;
        s->chrome_back = (uint8_t)back;
        if (have_title) {
            memcpy(s->chrome_title, title, strlen(title) + 1u);
        }
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, 3);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        ncbor_w_text(&w, "mode");
        ncbor_w_text(&w, ew_chrome_mode_name(s->chrome_mode));
        ncbor_w_text(&w, "rect");
        rect_put(&w, s);
        return w.overflow ? ew_result_error(s, "too_large") : w.len;
    }
    return ew_result_not_supported(s, "ui.chrome", method);
}
