/* App 自訂軟鍵（sys.softkeys）：shell 指定的兩顆實體鍵（軟鍵 2 與 3）預設只有全域的上一頁／下一頁；App 設了標籤之後，系統在螢幕最下方一條窄帶、
 * 正對著那顆實體鍵的位置（shell 的 soft_x）畫標籤，按那顆鍵送 press 事件給 App（不再是上一頁／下一頁）。
 *
 * 為什麼走「能力」而不是 Lua 的共用函式庫：標籤的位置和窄帶的保留是系統的事（App 的內容不能蓋到它，也要對得準實體鍵），而且 SD 卡或遠端來的 App 沒有系統 app 的函式庫；
 * 能力的呼叫、事件投遞、離開時自動清掉，全部走既有的 apphost 路徑（和 net.status 的 changed 一樣用 subscribe／data），沒有新的系統呼叫種類。
 *
 * 這個檔案只管標籤的狀態與 set／clear；窄帶怎麼畫、App 的可用矩形怎麼算，都在 chrome.c（外框只有一個地方畫）。 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

int ew_softkeys_active(const ew_system *s)
{
    return s->sk_label[0][0] != '\0' || s->sk_label[1][0] != '\0';
}

int ew_softkeys_usable_h(const ew_system *s)
{
    return ew_screen_h(s) - (ew_softkeys_active(s) ? EW_SK_STRIP_H : 0);
}

/* 被前景 app 自訂的實體鍵（位元 1 << 鍵的編號）：有標籤、而且 app 訂閱了 press 的鍵；設了標籤卻沒人聽的鍵照舊是全域的上一頁／下一頁（鍵不會憑空消失） */
unsigned ew_softkeys_mask(const ew_system *s)
{
    const ew_keys *keys = &s->p.shell->keys;
    unsigned m = 0;
    int k;

    if (s->fg_kind != EW_FG_APP || !ew_softkeys_active(s) || !ew_apphost_subscribed_data(s, "sys.softkeys", "press")) {
        return 0;
    }
    for (k = 0; k < EW_SK_KEYS; ++k) {
        if (s->sk_label[k][0] != '\0' && keys->soft_pkey[k] >= 0) {
            m |= 1u << keys->soft_pkey[k];
        }
    }
    return m;
}

/* 軟鍵的編號（契約的 press.key）：shell 的第一顆軟鍵是 2、第二顆是 3；不是軟鍵的鍵回 0 */
int ew_softkeys_number(const ew_system *s, int pkey)
{
    int k;

    for (k = 0; k < EW_SK_KEYS; ++k) {
        if (s->p.shell->keys.soft_pkey[k] == pkey) {
            return 2 + k;
        }
    }
    return 0;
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

static size_t usable_result(ew_system *s)
{
    ncbor_w w;
    int x, y, rw, rh;

    ew_chrome_rect(s, &x, &y, &rw, &rh);
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, 3);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "usable_h");
    ncbor_w_int(&w, ew_softkeys_usable_h(s));
    ncbor_w_text(&w, "rect");
    ncbor_w_map(&w, 4);
    ncbor_w_text(&w, "x");
    ncbor_w_int(&w, x);
    ncbor_w_text(&w, "y");
    ncbor_w_int(&w, y);
    ncbor_w_text(&w, "w");
    ncbor_w_int(&w, rw);
    ncbor_w_text(&w, "h");
    ncbor_w_int(&w, rh);
    return w.overflow ? ew_result_error(s, "too_large") : w.len;
}

size_t ew_prov_softkeys(ew_system *s, const char *method, const uint8_t *args, size_t n)
{

    if (strcmp(method, "clear") == 0) {
        ew_softkeys_clear(s);
        return usable_result(s);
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
        return usable_result(s);
    }
    return ew_result_not_supported(s, "sys.softkeys", method);
}
