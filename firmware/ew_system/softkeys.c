/* App 自訂軟鍵（sys.softkeys）：蓋板中鍵（2）與右鍵（3）預設只有全域的上一頁／下一頁；App 設了標籤之後，系統在螢幕最下方一條窄帶、
 * 正對著那顆實體鍵的位置（中鍵 x≈240、右鍵 x≈400）畫標籤，按那顆鍵送 press 事件給 App（不再是上一頁／下一頁）。
 *
 * 為什麼走「能力」而不是 Lua 的共用函式庫：標籤的位置和窄帶的保留是系統的事（App 的內容不能蓋到它，也要對得準實體鍵），而且 SD 卡或遠端來的 App 沒有 sysui；
 * 能力的呼叫、事件投遞、離開時自動清掉，全部走既有的 apphost 路徑（和 sys.status 的 changed 一樣用 subscribe／data），沒有新的系統呼叫種類。
 *
 * 畫的方式：App 的每一次 show 經過 apphost 時，如果有標籤，系統把窄帶（擦白、一條細線、標籤文字）附加在場景的 elements 最後面（疊在最上面）才交給節點；
 * 沒有標籤就原樣交給節點，什麼都不加。標籤文字用系統的 16 px 字型點陣化。 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

/* 窄帶的位置：最下面 EW_SK_STRIP_H 高；標籤的中心對著實體鍵（蓋板虛擬鍵 x＝240、400，見 boards/metalio-e-ink4.toml 的 [pins.vkeys]） */
static const int k_key_x[EW_SK_KEYS] = {240, 400};

static int screen_h(const ew_system *s)
{
    return s->node->cfg.board->scene.height;
}

static int screen_w(const ew_system *s)
{
    return s->node->cfg.board->scene.width;
}

int ew_softkeys_active(const ew_system *s)
{
    return s->sk_label[0][0] != '\0' || s->sk_label[1][0] != '\0';
}

int ew_softkeys_usable_h(const ew_system *s)
{
    return screen_h(s) - (ew_softkeys_active(s) ? EW_SK_STRIP_H : 0);
}

/* 被前景 app 自訂的實體鍵（位元 1 << EW_PKEY_*）：有標籤、而且 app 訂閱了 press 的鍵；設了標籤卻沒人聽的鍵照舊是全域的上一頁／下一頁（鍵不會憑空消失） */
unsigned ew_softkeys_mask(const ew_system *s)
{
    unsigned m = 0;

    if (s->fg_kind != EW_FG_APP || !ew_softkeys_active(s) || !ew_apphost_subscribed_data(s, "sys.softkeys", "press")) {
        return 0;
    }
    if (s->sk_label[0][0] != '\0') {
        m |= 1u << EW_PKEY_MIDDLE;
    }
    if (s->sk_label[1][0] != '\0') {
        m |= 1u << EW_PKEY_RIGHT;
    }
    return m;
}

/* 軟鍵的編號（契約的 press.key）：中鍵 2、右鍵 3 */
int ew_softkeys_number(int pkey)
{
    return pkey == EW_PKEY_MIDDLE ? 2 : 3;
}

void ew_softkeys_clear(ew_system *s)
{
    memset(s->sk_label, 0, sizeof(s->sk_label));
}

/* 標籤最多 EW_SK_LABEL_CHARS 個字（以字元算，不切斷 UTF-8） */
static void set_label(char *dst, const char *src, size_t n)
{
    size_t i = 0, chars = 0;

    while (i < n && src[i] != '\0' && chars < EW_SK_LABEL_CHARS) {
        size_t step = 1;
        const unsigned char c = (unsigned char)src[i];
        if (c >= 0xF0u) {
            step = 4;
        } else if (c >= 0xE0u) {
            step = 3;
        } else if (c >= 0xC0u) {
            step = 2;
        }
        if (i + step > n || i + step >= EW_SK_LABEL_MAX) {
            break;
        }
        i += step;
        ++chars;
    }
    memcpy(dst, src, i);
    dst[i] = '\0';
}

static size_t usable_result(ew_system *s, int with_ok)
{
    ncbor_w w;

    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, with_ok ? 2 : 1);
    if (with_ok) {
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
    }
    ncbor_w_text(&w, "usable_h");
    ncbor_w_int(&w, ew_softkeys_usable_h(s));
    return w.overflow ? ew_result_error(s, "too_large") : w.len;
}

size_t ew_prov_softkeys(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    char err[64];

    if (strcmp(method, "clear") == 0) {
        ew_softkeys_clear(s);
        return usable_result(s, 1);
    }
    if (strcmp(method, "set") == 0) {
        ncbor_r r;
        uint64_t pairs, i;
        char labels[EW_SK_KEYS][EW_SK_LABEL_MAX];

        memset(labels, 0, sizeof(labels));
        ncbor_r_init(&r, args, n);
        if (n > 0 && ncbor_r_map(&r, &pairs) != 0) {
            return ew_result_error(s, "bad_args: need a map");
        }
        for (i = 0; n > 0 && i < pairs; ++i) {
            const char *k;
            size_t kl;
            if (ew_r_str(&r, &k, &kl) != 0) {
                return ew_result_error(s, "bad_args");
            }
            if (kl == 6 && memcmp(k, "labels", 6) == 0) {
                uint64_t lp, j;
                if (ncbor_r_map(&r, &lp) != 0) {
                    if (ncbor_r_skip(&r) != 0) {              /* 不是 map（例如 nil）：當作沒有標籤 */
                        return ew_result_error(s, "bad_args: labels");
                    }
                    continue;
                }
                for (j = 0; j < lp; ++j) {
                    const char *lk, *lv;
                    size_t lkl, lvl;
                    if (ew_r_str(&r, &lk, &lkl) != 0) {
                        return ew_result_error(s, "bad_args: labels");
                    }
                    if (lkl == 2 && lk[0] == 'k' && (lk[1] == '2' || lk[1] == '3')) {
                        if (ew_r_str(&r, &lv, &lvl) != 0) {
                            return ew_result_error(s, "bad_args: label must be text");
                        }
                        set_label(labels[lk[1] - '2'], lv, lvl);
                    } else if (ncbor_r_skip(&r) != 0) {
                        return ew_result_error(s, "bad_args: labels");
                    }
                }
            } else if (ncbor_r_skip(&r) != 0) {
                return ew_result_error(s, "bad_args");
            }
        }
        memcpy(s->sk_label, labels, sizeof(labels));
        return usable_result(s, 1);
    }
    snprintf(err, sizeof(err), "not_supported: sys.softkeys.%.32s", method);
    return ew_result_error(s, err);
}

/* ---- 窄帶附加到 App 的場景 */

static void put_rect(ncbor_w *w, int x, int y, int rw, int rh, const char *color)
{
    ncbor_w_map(w, 7);
    ncbor_w_text(w, "kind");
    ncbor_w_text(w, "rect");
    ncbor_w_text(w, "x");
    ncbor_w_int(w, x);
    ncbor_w_text(w, "y");
    ncbor_w_int(w, y);
    ncbor_w_text(w, "w");
    ncbor_w_int(w, rw);
    ncbor_w_text(w, "h");
    ncbor_w_int(w, rh);
    ncbor_w_text(w, "color");
    ncbor_w_text(w, color);
    ncbor_w_text(w, "filled");
    ncbor_w_bool(w, 1);
}

static void put_label_mask(ncbor_w *w, int x, int y, int mw, int mh, const uint8_t *bits, size_t nbits)
{
    ncbor_w_map(w, 7);
    ncbor_w_text(w, "kind");
    ncbor_w_text(w, "mask");
    ncbor_w_text(w, "x");
    ncbor_w_int(w, x);
    ncbor_w_text(w, "y");
    ncbor_w_int(w, y);
    ncbor_w_text(w, "w");
    ncbor_w_int(w, mw);
    ncbor_w_text(w, "h");
    ncbor_w_int(w, mh);
    ncbor_w_text(w, "color");
    ncbor_w_text(w, "black");
    ncbor_w_text(w, "bits");
    ncbor_w_bytes(w, bits, nbits);
}

/* 在 show 的 args（{scene:{background, elements:[...]}, ...}）的 elements 後面附加窄帶，結果寫進 dst。回新的長度；不需要加（沒有標籤）或加不了（格式不認得、放不下）回 0。
 * 做法：只找到 elements 陣列的標頭與結尾，標頭的個數改大，其餘原樣複製；不重編整份場景。 */
size_t ew_softkeys_compose(ew_system *s, const uint8_t *src, size_t n, uint8_t *dst, size_t cap)
{
    const ew_font *f16;
    ncbor_r r;
    uint64_t pairs, i, count = 0, scene_pairs, j;
    size_t hdr_start = 0, hdr_end = 0, arr_end = 0;
    int found = 0, k, extra = 0;
    ncbor_w w;
    const int W = screen_w(s), H = screen_h(s), y0 = H - EW_SK_STRIP_H;
    struct { int cx; int mw, mh; size_t bits; int on; } lab[EW_SK_KEYS];
    uint8_t *scratch = s->outbuf;                    /* 點陣的暫存：outbuf 在 show 回覆之前沒人用 */
    size_t used = 0;

    if (!ew_softkeys_active(s) || s->p.font_for_px == NULL) {
        return 0;
    }
    f16 = s->p.font_for_px(s->p.ctx, 16);
    if (f16 == NULL) {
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
    /* 標籤點陣化（先量好，才知道要加幾個元素） */
    memset(lab, 0, sizeof(lab));
    for (k = 0; k < EW_SK_KEYS; ++k) {
        int mw = 0, mh = 0, miss = 0;
        const char *text = s->sk_label[k];
        if (text[0] == '\0') {
            continue;
        }
        if (ew_text_render(f16, text, strlen(text), 150, scratch + used, EW_OUT_MAX - used - 64u, &mw, &mh, &miss) != EW_FONT_OK || mw <= 0 || mh <= 0) {
            continue;
        }
        lab[k].on = 1;
        lab[k].cx = k_key_x[k];
        lab[k].mw = mw;
        lab[k].mh = mh;
        lab[k].bits = used;
        used += (size_t)((mw + 7) / 8) * (size_t)mh;
    }
    extra = 2;                                       /* 擦白、細線 */
    for (k = 0; k < EW_SK_KEYS; ++k) {
        extra += lab[k].on;
    }
    if (extra == 2) {
        return 0;
    }
    ncbor_w_init(&w, dst, cap);
    ncbor_w_raw(&w, src, hdr_start);
    ncbor_w_array(&w, count + (uint64_t)extra);
    ncbor_w_raw(&w, src + hdr_end, arr_end - hdr_end);
    put_rect(&w, 0, y0, W, EW_SK_STRIP_H, "white");  /* 先擦白：App 不小心畫進窄帶的東西看不到 */
    put_rect(&w, 0, y0, W, 1, "black");              /* 細線：窄帶和內容的分界 */
    for (k = 0; k < EW_SK_KEYS; ++k) {
        int x;
        if (!lab[k].on) {
            continue;
        }
        x = lab[k].cx - lab[k].mw / 2;
        if (x + lab[k].mw > W - 2) {
            x = W - 2 - lab[k].mw;
        }
        if (x < 2) {
            x = 2;
        }
        put_label_mask(&w, x, y0 + (EW_SK_STRIP_H - lab[k].mh) / 2 + 1, lab[k].mw, lab[k].mh, scratch + lab[k].bits,
                       (size_t)((lab[k].mw + 7) / 8) * (size_t)lab[k].mh);
    }
    ncbor_w_raw(&w, src + arr_end, n - arr_end);
    return w.overflow ? 0 : w.len;
}
