/* 外框（ui.chrome）：每個前景 app 最上面的狀態列與 app 標題列、最下面的軟鍵窄帶，全部由系統畫。這個檔案是唯一把這些東西附加到 app 場景上的地方，
 * 也是唯一決定「app 可以畫的矩形」的地方（ew_chrome_rect）：狀態列、標題列、軟鍵窄帶的高度只在這裡算一次。
 *
 * 為什麼由系統畫：每個 app 自己畫狀態列會有十份不一樣的複本（時間、鈴鐺、Wi-Fi、電量、點鈴鐺跳到通知…），而且 SD 卡來的 app 沒有系統 app 的函式庫；
 * 系統畫的話 app 只要選 full／bare／fullscreen，狀態列的內容、版面與點擊全在 C 裡一份。
 *
 * 畫的方式：app 的每一次 show 經過 apphost 時，系統把外框的元素附加在場景的 elements 最後面（疊在最上面）才交給節點：先擦白（app 不小心畫進去的看不到）、再畫上去。
 * 場景最後一張（pre-compose）記在 s->lastshow：分鐘到了、未讀數或連線變了，系統拿它重畫外框（ew_chrome_refresh），不用 app 重畫。
 *
 * 版面（480 × 800，1 bit）：
 *   狀態列 y＝0–37：左邊時間；右邊由右往左 電量％、電池、網路、鈴鐺與未讀數；y＝36–37 一條粗線。
 *   標題列 y＝38–97（full）：28 px 標題（有返回箭頭時右移）、右邊的齒輪（app 有設定頁才有）、y＝96–97 一條線。
 *   軟鍵窄帶（有標籤時）：最下面 36 px。 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

#define BAR_TEXT_PX 16
#define TITLE_PX 28
#define MARGIN 16
#define STATUS_CACHE_MS 30000u

/* 小圖示：用字串畫的 1 bpp 點陣（# 是黑點） */
static const char *const ART_BELL[] = {"......####......", "....########....", "...##########...", "...##########...", "..############..", "..############..", "..############..",
                                        "..############..", ".##############.", ".##############.", "################", "................", "......####......", "......####......"};
static const char *const ART_WIFI[] = {"..############..", ".##############.", "###..........###", "................", "....########....", "...##########...", "..###......###..",
                                        "................", ".....######.....", "....########....", "................", "......####......", "......####......"};
static const char *const ART_GEAR[] = {".......##.......", "..##...##...##..", ".####.####.####.", "..############..", "...####..####...", ".#####....#####.", "..####....####..",
                                        "####........####", "####........####", "..####....####..", ".#####....#####.", "...####..####...", "..############..", ".####.####.####.", "..##...##...##..", ".......##......."};

typedef struct {
    uint8_t kind;                    /* 0 rect、1 mask、2 polyline（兩點的線） */
    uint8_t filled;
    uint8_t radius;
    const char *color;
    int x, y, w, h;                  /* polyline：x、y＝起點，w、h＝終點 */
    size_t bits;                     /* mask：scratch 裡的位移 */
    size_t bits_len;
} citem;

typedef struct {
    ew_system *s;
    uint8_t *scratch;
    size_t cap;
    size_t used;
    citem it[EW_CHROME_ITEMS];
    unsigned n;
    int ok;
} cctx;

static int screen_w(const ew_system *s)
{
    return s->node->cfg.board->scene.width;
}

static int screen_h(const ew_system *s)
{
    return s->node->cfg.board->scene.height;
}

static unsigned top_h(const ew_system *s)
{
    if (s->chrome_mode == EW_CHROME_FULLSCREEN) {
        return 0;
    }
    return s->chrome_mode == EW_CHROME_FULL ? EW_CHROME_BAR_H + EW_CHROME_TITLE_H : EW_CHROME_BAR_H;
}

void ew_chrome_rect(const ew_system *s, int *x, int *y, int *w, int *h)
{
    const int top = (int)top_h(s);
    const int bottom = ew_softkeys_usable_h(s);          /* 窄帶的上緣（沒有標籤＝整個螢幕高） */

    *x = 0;
    *y = top;
    *w = screen_w(s);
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

/* 電量與 4G、借網路的狀態：plat.status 要讀電量計（I2C），所以快取 30 秒；整分鐘與 sys.status 會更新它 */
static void sample_status(ew_system *s, int force)
{
    const uint32_t now = s->p.now_ms(s->p.ctx);

    if (!force && s->bat_valid && (uint32_t)(now - s->bat_at) < STATUS_CACHE_MS) {
        return;
    }
    s->bat_valid = 1;
    s->bat_at = now;
    s->bat_pct = -1;
    s->cell_up = s->borrow_up = 0;
    if (s->p.status != NULL) {
        ew_status st;
        memset(&st, 0, sizeof(st));
        st.battery = -1;
        st.heap_free_kb = -1;
        s->p.status(s->p.ctx, &st);
        s->bat_pct = st.battery;
        s->cell_up = st.cellular != 0;
        s->borrow_up = st.borrowed != 0;
    }
}

void ew_chrome_resample(ew_system *s)
{
    sample_status(s, 1);
}

void ew_chrome_note_battery(ew_system *s, int pct)
{
    s->bat_valid = 1;
    s->bat_at = s->p.now_ms(s->p.ctx);
    s->bat_pct = pct;
}

typedef struct {
    int have_time, h, mi;
    unsigned unread;
    int link;
    int battery;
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
    d->battery = s->bat_pct;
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
    h = fnv(h, (uint32_t)(d->battery + 1));
    h = fnv(h, s->chrome_mode);
    h = fnv(h, s->chrome_back);
    h = fnv(h, ew_softkeys_active(s));
    for (t = s->chrome_title; *t != '\0'; ++t) {
        h = fnv(h, (uint8_t)*t);
    }
    return h;
}

/* ---- 元素的累積 */

static citem *next_item(cctx *c)
{
    if (c->n >= EW_CHROME_ITEMS) {
        c->ok = 0;
        return NULL;
    }
    return &c->it[c->n++];
}

static void add_rect(cctx *c, int x, int y, int w, int h, const char *color, int filled, int radius)
{
    citem *i = next_item(c);
    if (i == NULL) {
        return;
    }
    memset(i, 0, sizeof(*i));
    i->kind = 0;
    i->x = x;
    i->y = y;
    i->w = w;
    i->h = h;
    i->color = color;
    i->filled = (uint8_t)filled;
    i->radius = (uint8_t)radius;
}

static void add_line(cctx *c, int x0, int y0, int x1, int y1)
{
    citem *i = next_item(c);
    if (i == NULL) {
        return;
    }
    memset(i, 0, sizeof(*i));
    i->kind = 2;
    i->x = x0;
    i->y = y0;
    i->w = x1;
    i->h = y1;
    i->color = "black";
}

/* 文字遮罩。align：0＝x 是左緣、1＝x 是右緣、2＝x 是中心。回傳寬；失敗回 0 */
static int add_text(cctx *c, int px, const char *str, int x, int y, int max_w, int align, int *out_h)
{
    const ew_font *f = c->s->p.font_for_px != NULL ? c->s->p.font_for_px(c->s->p.ctx, px) : NULL;
    int mw = 0, mh = 0, miss = 0;
    citem *i;
    size_t len;

    if (f == NULL || str[0] == '\0') {
        return 0;
    }
    if (c->cap - c->used < 64u) {
        c->ok = 0;
        return 0;
    }
    if (ew_text_render(f, str, strlen(str), max_w, c->scratch + c->used, c->cap - c->used - 32u, &mw, &mh, &miss) != EW_FONT_OK || mw <= 0 || mh <= 0) {
        return 0;
    }
    i = next_item(c);
    if (i == NULL) {
        return 0;
    }
    len = (size_t)((mw + 7) / 8) * (size_t)mh;
    memset(i, 0, sizeof(*i));
    i->kind = 1;
    i->x = align == 1 ? x - mw : (align == 2 ? x - mw / 2 : x);
    i->y = y;
    i->w = mw;
    i->h = mh;
    i->color = "black";
    i->bits = c->used;
    i->bits_len = len;
    c->used += len;
    if (out_h != NULL) {
        *out_h = mh;
    }
    return mw;
}

/* 字串畫的圖示 → 遮罩。回傳寬 */
static int add_art(cctx *c, const char *const *art, int rows, int x, int y)
{
    const int w = (int)strlen(art[0]);
    const size_t stride = (size_t)(w + 7) / 8, len = stride * (size_t)rows;
    citem *i;
    int r, col;

    if (c->cap - c->used < len) {
        c->ok = 0;
        return 0;
    }
    i = next_item(c);
    if (i == NULL) {
        return 0;
    }
    memset(c->scratch + c->used, 0, len);
    for (r = 0; r < rows; ++r) {
        for (col = 0; col < w; ++col) {
            if (art[r][col] == '#') {
                c->scratch[c->used + (size_t)r * stride + (size_t)(col / 8)] |= (uint8_t)(0x80u >> (col % 8));
            }
        }
    }
    memset(i, 0, sizeof(*i));
    i->kind = 1;
    i->x = x;
    i->y = y;
    i->w = w;
    i->h = rows;
    i->color = "black";
    i->bits = c->used;
    i->bits_len = len;
    c->used += len;
    return w;
}

/* 電池：外框＋電量條，右緣在 right、垂直置中在 cy；回傳左緣 */
static int add_battery(cctx *c, int right, int cy, int pct)
{
    const int w = 24, h = 12, x = right - w - 3, y = cy - h / 2;

    add_rect(c, x, y, w, h, "black", 0, 2);
    add_rect(c, x + w, y + 3, 3, h - 6, "black", 1, 0);
    if (pct >= 0) {
        int fill = (w - 6) * (pct > 100 ? 100 : pct) / 100;
        add_rect(c, x + 3, y + 3, fill < 1 ? 1 : fill, h - 6, "black", 1, 0);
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

/* 狀態列：左邊時間，右邊由右往左 電量％、電池、網路、鈴鐺與未讀數；擦白在前、粗線在後 */
static void build_bar(cctx *c, const bar_data *d)
{
    ew_system *s = c->s;
    const int W = screen_w(s);
    int x = W - MARGIN, w;
    char buf[16];

    add_rect(c, 0, 0, W, (int)top_h(s), "white", 1, 0);                      /* 先擦白：app 不小心畫進外框的東西看不到 */
    if (d->have_time) {
        snprintf(buf, sizeof(buf), "%d:%02d", d->h, d->mi);
        (void)add_text(c, BAR_TEXT_PX, buf, MARGIN, 8, 120, 0, NULL);
    }
    if (d->battery >= 0) {
        snprintf(buf, sizeof(buf), "%d%%", d->battery);
        w = add_text(c, BAR_TEXT_PX, buf, x, 8, 80, 1, NULL);
        x -= w + 4;
        x = add_battery(c, x, 18, d->battery) - 10;
    }
    if (d->link == EW_LINK_CELLULAR) {
        w = add_text(c, BAR_TEXT_PX, "4G", x, 8, 60, 1, NULL);
        x -= w + 12;
    } else {
        w = add_art(c, ART_WIFI, 13, x - 16, 11);
        if (d->link == EW_LINK_NONE) {                                           /* 沒有網路：斜線劃掉 */
            add_line(c, x - 17, 27, x + 1, 9);
        }
        x -= w + 12;
    }
    {
        const int bx = x;
        if (d->unread > 0) {
            snprintf(buf, sizeof(buf), "%u", d->unread);
            w = add_text(c, BAR_TEXT_PX, buf, x, 8, 60, 1, NULL);
            x -= w + 4;
        }
        (void)add_art(c, ART_BELL, 14, x - 16, 11);
        set_hit(s->hit_bell, x - 24, 0, bx - x + 40, (int)EW_CHROME_BAR_H);
    }
    add_rect(c, 0, 36, W, 2, "black", 1, 0);
}

/* 標題列（full）：標題（有返回箭頭時右移）、右邊的齒輪、下面一條線 */
static void build_title(cctx *c)
{
    ew_system *s = c->s;
    const int W = screen_w(s);
    int x = 20, avail;
    char title[EW_CHROME_TITLE_MAX];
    const char *src = s->chrome_title[0] != '\0' ? s->chrome_title : (s->fg_def != NULL ? s->fg_def->name : "");
    const int gear = s->fg_def != NULL && s->fg_def->ndecls > 0;
    size_t n;

    if (s->chrome_back) {
        const int bw = add_text(c, TITLE_PX, "\xE2\x80\xB9", 20, 46, 60, 0, NULL);      /* ‹ */
        set_hit(s->hit_back, 0, (int)EW_CHROME_BAR_H, 88, (int)EW_CHROME_TITLE_H);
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
    (void)add_text(c, TITLE_PX, title, x, 46, avail > 40 ? avail : 40, 0, NULL);
    if (gear) {
        (void)add_art(c, ART_GEAR, 16, W - 20 - 16, 52);
        set_hit(s->hit_gear, W - 72, (int)EW_CHROME_BAR_H, 72, (int)EW_CHROME_TITLE_H);
    }
    add_rect(c, 20, (int)(EW_CHROME_BAR_H + EW_CHROME_TITLE_H) - 2, W - 40, 2, "black", 1, 0);
}

/* 軟鍵窄帶：擦白、細線、兩顆鍵的標籤（中心對著實體鍵 x＝240、400） */
static void build_strip(cctx *c)
{
    static const int key_x[EW_SK_KEYS] = {240, 400};
    ew_system *s = c->s;
    const int W = screen_w(s), y0 = screen_h(s) - (int)EW_SK_STRIP_H;
    int k;

    add_rect(c, 0, y0, W, (int)EW_SK_STRIP_H, "white", 1, 0);
    add_rect(c, 0, y0, W, 1, "black", 1, 0);
    for (k = 0; k < EW_SK_KEYS; ++k) {
        int mh = 0, mw;
        if (s->sk_label[k][0] == '\0') {
            continue;
        }
        mw = add_text(c, BAR_TEXT_PX, s->sk_label[k], key_x[k], 0, 150, 2, &mh);
        if (mw > 0) {
            citem *it = &c->it[c->n - 1];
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

/* ---- 附加到場景 */

static void put_item(ncbor_w *w, const citem *i, const uint8_t *scratch)
{
    if (i->kind == 0) {
        ncbor_w_map(w, i->radius > 0 ? 8 : 7);
        ncbor_w_text(w, "kind");
        ncbor_w_text(w, "rect");
        ncbor_w_text(w, "x");
        ncbor_w_int(w, i->x);
        ncbor_w_text(w, "y");
        ncbor_w_int(w, i->y);
        ncbor_w_text(w, "w");
        ncbor_w_int(w, i->w);
        ncbor_w_text(w, "h");
        ncbor_w_int(w, i->h);
        ncbor_w_text(w, "color");
        ncbor_w_text(w, i->color);
        ncbor_w_text(w, "filled");
        ncbor_w_bool(w, i->filled);
        if (i->radius > 0) {
            ncbor_w_text(w, "radius");
            ncbor_w_int(w, i->radius);
        }
    } else if (i->kind == 1) {
        ncbor_w_map(w, 7);
        ncbor_w_text(w, "kind");
        ncbor_w_text(w, "mask");
        ncbor_w_text(w, "x");
        ncbor_w_int(w, i->x);
        ncbor_w_text(w, "y");
        ncbor_w_int(w, i->y);
        ncbor_w_text(w, "w");
        ncbor_w_int(w, i->w);
        ncbor_w_text(w, "h");
        ncbor_w_int(w, i->h);
        ncbor_w_text(w, "color");
        ncbor_w_text(w, i->color);
        ncbor_w_text(w, "bits");
        ncbor_w_bytes(w, scratch + i->bits, i->bits_len);
    }
}

size_t ew_chrome_compose(ew_system *s, const uint8_t *src, size_t n, uint8_t *dst, size_t cap)
{
    ncbor_r r;
    uint64_t pairs, i, count = 0, scene_pairs, j;
    size_t hdr_start = 0, hdr_end = 0, arr_end = 0;
    int found = 0;
    cctx c;
    bar_data d;
    ncbor_w w;
    unsigned k;

    memset(s->hit_bell, 0, sizeof(s->hit_bell));
    memset(s->hit_gear, 0, sizeof(s->hit_gear));
    memset(s->hit_back, 0, sizeof(s->hit_back));
    if (s->fg_kind != EW_FG_APP || (s->chrome_mode == EW_CHROME_FULLSCREEN && !ew_softkeys_active(s))) {
        return 0;
    }
    ncbor_r_init(&r, src, n);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return 0;
    }
    for (i = 0; i < pairs && !found; ++i) {
        const char *key;
        size_t kl;
        if (ew_r_str(&r, &key, &kl) != 0) {
            return 0;
        }
        if (!(kl == 5 && memcmp(key, "scene", 5) == 0)) {
            if (ncbor_r_skip(&r) != 0) {
                return 0;
            }
            continue;
        }
        if (ncbor_r_map(&r, &scene_pairs) != 0) {
            return 0;
        }
        for (j = 0; j < scene_pairs && !found; ++j) {
            if (ew_r_str(&r, &key, &kl) != 0) {
                return 0;
            }
            if (kl == 8 && memcmp(key, "elements", 8) == 0) {
                uint64_t e;
                hdr_start = r.pos;
                if (ncbor_r_array(&r, &count) != 0) {
                    return 0;
                }
                hdr_end = r.pos;
                for (e = 0; e < count; ++e) {
                    if (ncbor_r_skip(&r) != 0) {
                        return 0;
                    }
                }
                arr_end = r.pos;
                found = 1;
            } else if (ncbor_r_skip(&r) != 0) {
                return 0;
            }
        }
    }
    if (!found) {
        return 0;
    }
    memset(&c, 0, sizeof(c));
    c.s = s;
    c.scratch = s->outbuf;                           /* 點陣的暫存：outbuf 在 show 回覆之前沒人用 */
    c.cap = EW_OUT_MAX;
    c.ok = 1;
    bar_read(s, &d);
    if (s->chrome_mode != EW_CHROME_FULLSCREEN) {
        build_bar(&c, &d);
        if (s->chrome_mode == EW_CHROME_FULL) {
            build_title(&c);
        }
    }
    if (ew_softkeys_active(s)) {
        build_strip(&c);
    }
    if (!c.ok || c.n == 0) {
        memset(s->hit_bell, 0, sizeof(s->hit_bell));
        memset(s->hit_gear, 0, sizeof(s->hit_gear));
        memset(s->hit_back, 0, sizeof(s->hit_back));
        return 0;
    }
    s->chrome_sig = bar_sig(s, &d);
    ncbor_w_init(&w, dst, cap);
    ncbor_w_raw(&w, src, hdr_start);
    ncbor_w_array(&w, count + c.n);
    ncbor_w_raw(&w, src + hdr_end, arr_end - hdr_end);
    for (k = 0; k < c.n; ++k) {
        const citem *it = &c.it[k];
        if (it->kind == 2) {                         /* 折線：map 欄位順序不影響，color 補在後面 */
            ncbor_w_map(&w, 4);
            ncbor_w_text(&w, "kind");
            ncbor_w_text(&w, "polyline");
            ncbor_w_text(&w, "points");
            ncbor_w_array(&w, 4);
            ncbor_w_int(&w, it->x);
            ncbor_w_int(&w, it->y);
            ncbor_w_int(&w, it->w);
            ncbor_w_int(&w, it->h);
            ncbor_w_text(&w, "stroke");
            ncbor_w_int(&w, 2);
            ncbor_w_text(&w, "color");
            ncbor_w_text(&w, it->color);
            continue;
        }
        put_item(&w, it, c.scratch);
    }
    ncbor_w_raw(&w, src + arr_end, n - arr_end);
    return w.overflow ? 0 : w.len;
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
    } else if (in_rect(s->hit_gear, x, y) && s->fg_def != NULL && ew_fg_find("settings") != NULL) {
        snprintf(s->open_arg, sizeof(s->open_arg), "%s", s->fg_def->id);
        ew_fg_launch(s, "settings", NULL);
    }
}

int ew_chrome_touch(ew_system *s, int kind, int x, int y)
{
    const int top = (int)top_h(s);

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

static const char *mode_name(int m)
{
    return m == EW_CHROME_FULL ? "full" : (m == EW_CHROME_BARE ? "bare" : "fullscreen");
}

size_t ew_prov_chrome(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    ncbor_w w;
    char err[64];

    if (strcmp(method, "get") == 0) {
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, 4);
        ncbor_w_text(&w, "mode");
        ncbor_w_text(&w, mode_name(s->chrome_mode));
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
        ncbor_w_text(&w, mode_name(s->chrome_mode));
        ncbor_w_text(&w, "rect");
        rect_put(&w, s);
        return w.overflow ? ew_result_error(s, "too_large") : w.len;
    }
    snprintf(err, sizeof(err), "not_supported: ui.chrome.%.32s", method);
    return ew_result_error(s, err);
}
