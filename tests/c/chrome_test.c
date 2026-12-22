/*
 * chrome-test: what the system draws around an app (firmware/ew_system/chrome.c, scene_compose.c) for a given shell, without a node, a Hub or a screen.
 * The real chrome.c, scene_compose.c, ew_cbor.c and ew_font.c; everything they ask the rest of the system layer for is a stub in this file. One run draws one chrome and prints one JSON line.
 * The fonts are synthetic, with the line metrics and the digit boxes of the embedded 16, 20 and 28 px text fonts (solid boxes instead of glyph shapes): the geometry is the real one.
 *
 *   chrome-test <bar_h> <bar_px> <mode: full|bare|fullscreen> [charging] [cell] [roaming] [bell] [back] [gear] [banner] [slim]
 *     bar_h, bar_px: ew_shell.chrome (0 = the shell gives none)
 *   chrome-test layout       where the fields of ew_shell are, for the ctypes mirror in tests/support_shell.py
 *   {"rect":[x,y,w,h], "bell":[..], "gear":[..], "back":[..], "ok":1, "items":[{"k":"rect"|"mask","x","y","w","h","c":color,"f":filled,"ink":[x,y,w,h]}, ...]}
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ew_sys_priv.h"

/* ---- Fonts */

typedef struct {
    uint16_t px, ascent, descent;
    uint8_t adv, w, h;
    int8_t x_off, y_off;             /* the box of a digit */
} metrics;
static const metrics M[] = {{16, 19, 5, 9, 8, 12, 1, 7}, {20, 24, 6, 12, 10, 15, 1, 9}, {28, 33, 9, 17, 14, 21, 1, 12}};
#define NFONT 3
#define NCH 96                       /* 0x20 to 0x7E, and U+2039 */
static uint8_t g_blob[NFONT][16 + NCH * 13 + 64];
static ew_font g_font[NFONT];
static const ew_font *g_ptr[NFONT];
static ew_font_set g_set = {g_ptr, NFONT};

static void w16(uint8_t *p, unsigned v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void make_font(int k)
{
    const metrics *m = &M[k];
    uint8_t *b = g_blob[k];
    unsigned i;

    memcpy(b, "EWF1", 4);
    w16(b + 4, 1);
    w16(b + 6, m->px);
    w16(b + 8, m->ascent);
    w16(b + 10, m->descent);
    w16(b + 12, NCH);
    for (i = 0; i < NCH; ++i) {
        uint8_t *e = b + 16 + i * 13u;
        w16(e, i < NCH - 1u ? 0x20u + i : 0x2039u);
        e[8] = m->adv;
        e[9] = i == 0 ? 0 : m->w;
        e[10] = i == 0 ? 0 : m->h;
        e[11] = (uint8_t)m->x_off;
        e[12] = (uint8_t)m->y_off;
    }
    memset(b + 16 + NCH * 13, 0xFF, 64);
    if (ew_font_open(&g_font[k], b, sizeof(g_blob[k])) != EW_FONT_OK) {
        fprintf(stderr, "bad font\n");
        exit(2);
    }
    g_ptr[k] = &g_font[k];
}

static const ew_font *font_for_px(void *ctx, int px)
{
    (void)ctx;
    return ew_font_pick(&g_set, px);
}

/* ---- The rest of the system layer */

static int g_charging, g_cell, g_roaming, g_bell;

static void plat_status(void *ctx, ew_status *st)
{
    (void)ctx;
    st->battery = 100;
    st->charging = g_charging;
    st->cellular = g_cell;
    st->cellular_roaming = g_roaming;
}
static uint32_t now_ms(void *ctx) { (void)ctx; return 1000; }
static int clock_now(void *ctx, node_clock *k)
{
    (void)ctx;
    memset(k, 0, sizeof(*k));
    k->h = 23;
    k->mi = 59;
    k->source = "sntp";
    return 0;
}

int ew_net_link(ew_system *s) { (void)s; return g_cell ? EW_LINK_CELLULAR : EW_LINK_WIFI; }
int ew_net_wifi_icon(ew_system *s) { (void)s; return 0; }
void ew_net_note_status(ew_system *s, const ew_status *st) { (void)s; (void)st; }
unsigned ew_notify_unread(ew_system *s) { (void)s; return g_bell ? 99u : 0u; }
int ew_softkeys_usable_h(const ew_system *s) { return ew_screen_h(s); }
int ew_softkeys_active(const ew_system *s) { (void)s; return 0; }
void ew_lock_build(ew_items *c) { (void)c; }
int ew_lock_wants_ambient(const ew_system *s) { (void)s; return 0; }
int ew_apphost_subscribed_data(const ew_system *s, const char *kind, const char *point) { (void)s; (void)kind; (void)point; return 0; }
void ew_apphost_deliver_data(ew_system *s, const ew_cap *c, const char *name, const uint8_t *v, size_t n) { (void)s; (void)c; (void)name; (void)v; (void)n; }
void ew_fg_after_turn(ew_system *s) { (void)s; }
void ew_fg_go_home(ew_system *s, const char *why) { (void)s; (void)why; }
void ew_fg_launch(ew_system *s, const char *id, const char *why) { (void)s; (void)id; (void)why; }
const ew_app_def *ew_app_find(const ew_system *s, const char *id) { (void)s; (void)id; return NULL; }
void ew_present_last(ew_system *s, const char *refresh) { (void)s; (void)refresh; }
size_t ew_result_not_supported(ew_system *s, const char *k, const char *m) { (void)s; (void)k; (void)m; return 0; }
const char *const ew_bytes_fields[1] = {NULL};       /* the generated table of byte fields: the chrome has none */
const unsigned ew_bytes_fields_count = 0;
size_t ew_result_error(ew_system *s, const char *e) { (void)s; (void)e; return 0; }

/* ---- Output */

static void ink_of(const ew_item *it, const uint8_t *bits, int out[4])
{
    int x, y, x0 = it->w, y0 = it->h, x1 = -1, y1 = -1;

    for (y = 0; y < it->h; ++y) {
        for (x = 0; x < it->w; ++x) {
            if (bits[y * ((it->w + 7) / 8) + x / 8] & (0x80u >> (x % 8))) {
                x0 = x < x0 ? x : x0;
                y0 = y < y0 ? y : y0;
                x1 = x > x1 ? x : x1;
                y1 = y > y1 ? y : y1;
            }
        }
    }
    out[0] = it->x + x0;
    out[1] = it->y + y0;
    out[2] = x1 - x0 + 1;
    out[3] = y1 - y0 + 1;
}

/* The items as the scene carries them: read back from the composed args map, so the banner and the order are the real ones */
static int print_scene(const uint8_t *msg, size_t n)
{
    const uint8_t *sc, *el;
    size_t scn, eln;
    ncbor_r r;
    uint64_t count, i, pairs, p;

    if (ew_cbor_map_find(msg, n, "scene", &sc, &scn) != 0 || ew_cbor_map_find(sc, scn, "elements", &el, &eln) != 0) {
        return -1;
    }
    ncbor_r_init(&r, el, eln);
    if (ncbor_r_array(&r, &count) != 0) {
        return -1;
    }
    for (i = 0; i < count; ++i) {
        ew_item it;
        char color[12] = "";
        const uint8_t *bits = NULL;
        memset(&it, 0, sizeof(it));
        if (ncbor_r_map(&r, &pairs) != 0) {
            return -1;
        }
        for (p = 0; p < pairs; ++p) {
            const char *k, *t;
            size_t kl, tl;
            int64_t v = 0;
            int b = 0;
            if (ew_r_str(&r, &k, &kl) != 0) {
                return -1;
            }
            if (kl == 1) {
                if (ncbor_r_int(&r, &v) != 0) {
                    return -1;
                }
                *(k[0] == 'x' ? &it.x : k[0] == 'y' ? &it.y : k[0] == 'w' ? &it.w : &it.h) = (int)v;
            } else if (kl == 5 && memcmp(k, "color", 5) == 0) {
                if (ew_r_str(&r, &t, &tl) != 0) {
                    return -1;
                }
                snprintf(color, sizeof(color), "%.*s", (int)tl, t);
            } else if (kl == 6 && memcmp(k, "filled", 6) == 0) {
                if (ncbor_r_bool(&r, &b) != 0) {
                    return -1;
                }
                it.filled = (uint8_t)b;
            } else if (kl == 4 && memcmp(k, "bits", 4) == 0) {
                it.kind = 1;
                if (ew_r_str(&r, &t, &tl) != 0) {
                    return -1;
                }
                bits = (const uint8_t *)t;
            } else if (ncbor_r_skip(&r) != 0) {
                return -1;
            }
        }
        printf("%s{\"k\":\"%s\",\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"c\":\"%s\",\"f\":%d", i ? "," : "", it.kind ? "mask" : "rect", it.x, it.y, it.w, it.h, color, it.filled);
        if (bits != NULL) {
            int k[4];
            ink_of(&it, bits, k);
            printf(",\"ink\":[%d,%d,%d,%d]", k[0], k[1], k[2], k[3]);
        }
        printf("}");
    }
    return 0;
}

static void print_hit(const char *name, const int16_t *h)
{
    printf("\"%s\":[%d,%d,%d,%d],", name, h[0], h[1], h[2], h[3]);
}

static uint8_t g_out[EW_OUT_MAX], g_msg[EW_MSG_MAX];

int main(int argc, char **argv)
{
    static ew_system sys;
    static node nd;
    static node_board board;
    static ew_shell shell;
    static ew_app_def def;
    ncbor_w w;
    size_t n;
    int i, x, y, ww, h, back = 0;

    if (argc == 2 && strcmp(argv[1], "layout") == 0) {
#define AT(f) printf("\"" #f "\":%zu,", offsetof(ew_shell, f))
        printf("{");
        AT(keys); AT(lock); AT(chrome); AT(power); AT(overlay); AT(blob); AT(mic); AT(speaker); AT(wifi); AT(title_default);
        printf("\"sizeof\":%zu}\n", sizeof(ew_shell));
        return 0;
    }
    if (argc < 4) {
        return 2;
    }
    for (i = 0; i < NFONT; ++i) {
        make_font(i);
    }
    board.scene.width = 480;
    board.scene.height = 800;
    board.scene.max_elements = 128;
    nd.cfg.board = &board;
    nd.plat.clock_now = clock_now;
    shell.chrome.bar_h = (int16_t)atoi(argv[1]);
    shell.chrome.bar_px = (int16_t)atoi(argv[2]);
    sys.p.now_ms = now_ms;
    sys.p.status = plat_status;
    sys.p.font_for_px = font_for_px;
    sys.p.shell = &shell;
    sys.node = &nd;
    sys.outbuf = g_out;
    sys.fg_kind = EW_FG_APP;
    sys.fg_def = &def;
    def.name = "Title";
    def.chrome = strcmp(argv[3], "full") == 0 ? EW_CHROME_FULL : (strcmp(argv[3], "bare") == 0 ? EW_CHROME_BARE : EW_CHROME_FULLSCREEN);
    for (i = 4; i < argc; ++i) {
        g_charging |= strcmp(argv[i], "charging") == 0;
        g_cell |= strcmp(argv[i], "cell") == 0;
        g_roaming |= strcmp(argv[i], "roaming") == 0;
        g_bell |= strcmp(argv[i], "bell") == 0;
        back |= strcmp(argv[i], "back") == 0;
        def.ndecls = strcmp(argv[i], "gear") == 0 ? 1 : def.ndecls;
        if (strcmp(argv[i], "banner") == 0 || strcmp(argv[i], "slim") == 0) {
            snprintf(sys.banner, sizeof(sys.banner), "note");
            sys.banner_slim = strcmp(argv[i], "slim") == 0;
        }
    }
    ew_chrome_reset(&sys, &def);
    sys.chrome_back = (uint8_t)back;
    {
        static uint8_t src[64];                      /* the app's own scene: empty (not in outbuf, which the composer uses as its scratch) */
        ncbor_w_init(&w, src, sizeof(src));
        ncbor_w_map(&w, 1);
        ncbor_w_text(&w, "scene");
        ncbor_w_map(&w, 1);
        ncbor_w_text(&w, "elements");
        ncbor_w_array(&w, 0);
        n = ew_scene_compose(&sys, src, w.len, NULL, g_msg, sizeof(g_msg));
    }
    ew_chrome_rect(&sys, &x, &y, &ww, &h);
    printf("{\"rect\":[%d,%d,%d,%d],", x, y, ww, h);
    print_hit("bell", sys.hit_bell);
    print_hit("gear", sys.hit_gear);
    print_hit("back", sys.hit_back);
    printf("\"items\":[");
    if (n > 0 && print_scene(g_msg, n) != 0) {
        return 3;
    }
    printf("]}\n");
    return 0;
}
