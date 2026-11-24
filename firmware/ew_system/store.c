/* weave.store 的裝置端持久化：每個 app 一份小文件（CBOR map，最大 EW_STORE_MAX＝16 KB），存在平台的 kv（sys 分區），鍵 store.<app id>。
 *
 * 流程：app 啟動時讀進記憶體、放進 init 訊息的 store 欄位（weave.store.get 讀的是這份複本，不等任何東西）；app 每呼叫一次 weave.store.set，
 * weave.lua 送一則 store_set（key、value），這裡改記憶體裡的 map 並記下「髒了」；這一輪事件處理完（或 app 被停掉之前）才寫進 kv——
 * 同一輪裡改十個鍵只寫一次。app 被移除（ew_system_app_removed）時整份刪掉：資料跟著 app 走。
 * 大小上限由 weave.lua 先擋（超過 weave.store.limit 回 false, "store_full"），這裡再擋一次，兩邊用同一個算法（CBOR 編碼後的大小）。 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

static void kv_name(char *out, size_t cap, const char *app)
{
    snprintf(out, cap, "store.%s", app);
}

static const uint8_t k_empty[] = {0xa0};

void ew_store_load(ew_system *s, const ew_app_def *def)
{
    char key[64];
    size_t n = 0;

    s->store_dirty = 0;
    s->store_len = 0;
    if (s->store == NULL) {
        s->store = (uint8_t *)ew_alloc(s, EW_STORE_MAX);
    }
    if (s->store == NULL) {
        return;
    }
    memcpy(s->store, k_empty, sizeof(k_empty));
    s->store_len = sizeof(k_empty);
    if (s->p.kv_get == NULL) {
        return;
    }
    kv_name(key, sizeof(key), def->id);
    if (s->p.kv_get(s->p.ctx, key, s->store, EW_STORE_MAX, &n) == 0 && n > 0) {
        ncbor_r r;
        uint64_t pairs;
        ncbor_r_init(&r, s->store, n);
        if (ncbor_r_map(&r, &pairs) == 0) {
            ncbor_r_init(&r, s->store, n);
            if (ncbor_r_skip(&r) == 0 && r.pos == n) {
                s->store_len = n;                    /* 讀出來的是一個完整的 map */
                return;
            }
        }
        ew_logf(s, "store of %s is damaged; starting empty", def->id);
        memcpy(s->store, k_empty, sizeof(k_empty));
    }
}

size_t ew_store_put_init(ew_system *s, ncbor_w *w)
{
    if (s->store == NULL || s->store_len == 0) {
        ncbor_w_map(w, 0);
        return 1;
    }
    ncbor_w_raw(w, s->store, s->store_len);
    return s->store_len;
}

/* 這份 map 的第 i 個鍵值對：鍵的內容、值的範圍 */
static int next_pair(ncbor_r *r, const char **k, size_t *kl, size_t *vstart)
{
    if (ew_r_str(r, k, kl) != 0) {
        return -1;
    }
    *vstart = r->pos;
    return ncbor_r_skip(r);
}

void ew_store_set(ew_system *s, const char *key, size_t key_len, const uint8_t *val, size_t val_len, int is_nil)
{
    ncbor_r r;
    ncbor_w w;
    uint64_t pairs, i, keep = 0;
    uint8_t *tmp;
    char kb[65];

    if (s->store == NULL || s->fg_def == NULL || key_len == 0 || key_len > 64) {
        return;
    }
    tmp = (uint8_t *)ew_alloc(s, EW_STORE_MAX);
    if (tmp == NULL) {
        return;
    }
    ncbor_r_init(&r, s->store, s->store_len);
    if (ncbor_r_map(&r, &pairs) != 0) {
        ew_free(s, tmp);
        return;
    }
    for (i = 0; i < pairs; ++i) {                    /* 先數：舊的、不是這個鍵的有幾個 */
        const char *k;
        size_t kl, vs;
        if (next_pair(&r, &k, &kl, &vs) != 0) {
            ew_free(s, tmp);
            return;
        }
        keep += !(kl == key_len && memcmp(k, key, kl) == 0);
    }
    ncbor_w_init(&w, tmp, EW_STORE_MAX);
    ncbor_w_map(&w, keep + (is_nil ? 0u : 1u));
    ncbor_r_init(&r, s->store, s->store_len);
    (void)ncbor_r_map(&r, &pairs);
    for (i = 0; i < pairs; ++i) {
        const char *k = "";
        size_t kl = 0, vs = 0;
        (void)next_pair(&r, &k, &kl, &vs);
        if (kl == key_len && memcmp(k, key, kl) == 0) {
            continue;
        }
        memcpy(kb, k, kl);
        kb[kl] = '\0';
        ncbor_w_text(&w, kb);
        ncbor_w_raw(&w, s->store + vs, r.pos - vs);
    }
    if (!is_nil) {
        memcpy(kb, key, key_len);
        kb[key_len] = '\0';
        ncbor_w_text(&w, kb);
        ncbor_w_raw(&w, val, val_len);
    }
    if (w.overflow || w.len > EW_STORE_MAX) {
        ew_logf(s, "app %s: store is full (%u bytes at most); the change was dropped", s->fg_def->id, (unsigned)EW_STORE_MAX);
        ew_free(s, tmp);
        return;
    }
    memcpy(s->store, tmp, w.len);
    s->store_len = w.len;
    s->store_dirty = 1;
    ew_free(s, tmp);
}

void ew_store_flush(ew_system *s)
{
    char key[64];

    if (!s->store_dirty || s->fg_def == NULL || s->store == NULL) {
        return;
    }
    s->store_dirty = 0;
    if (s->p.kv_put == NULL) {
        return;                                      /* 沒有持久化：只活到重開機 */
    }
    kv_name(key, sizeof(key), s->fg_def->id);
    if (s->p.kv_put(s->p.ctx, key, s->store, s->store_len) != 0) {
        ew_logf(s, "app %s: could not save its store", s->fg_def->id);
    }
    s->res.dirty = 1;                                /* 它佔的空間變了（resources.c 下一次有人要資料時重量；不打斷量到一半的） */
}

void ew_store_drop(ew_system *s, const char *app_id)
{
    char key[64];

    if (s->p.kv_del != NULL) {
        kv_name(key, sizeof(key), app_id);
        (void)s->p.kv_del(s->p.ctx, key);
    }
}
