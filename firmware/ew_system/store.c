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

int ew_kv_get(ew_system *s, const char *key, uint8_t *buf, size_t cap, size_t *len)
{
    size_t n = 0;
    int rc;

    *len = 0;
    if (s->p.kv_get == NULL) {
        return -1;
    }
    rc = s->p.kv_get(s->p.ctx, key, buf, cap, &n);
    if (rc == 0 && n > 0 && n <= cap) {
        *len = n;
        return 0;
    }
    if (rc == EW_KV_UNREADABLE || n > cap) {
        ew_logf(s, "kv: %s is there and cannot be read (broken, or more than %u bytes): going on without it", key, (unsigned)cap);
    }
    return -1;
}

static const uint8_t k_empty[] = {0xa0};

static int whole_map(const uint8_t *b, size_t n)
{
    ncbor_r r;

    ncbor_r_init(&r, b, n);
    return n > 0 && b[0] >> 5 == 5 && ncbor_r_skip(&r) == 0 && r.pos == n;
}

void ew_store_load(ew_system *s, const ew_app_def *def)
{
    char key[64];
    size_t n = 0;

    s->store_dirty = 0;
    s->store_retry_at = 0u;
    s->store_len = 0;
    if (s->store == NULL) {
        s->store = (uint8_t *)ew_alloc(s, EW_STORE_MAX);
    }
    if (s->store == NULL) {
        return;
    }
    kv_name(key, sizeof(key), def->id);
    if (ew_kv_get(s, key, s->store, EW_STORE_MAX, &n) == 0) {
        if (whole_map(s->store, n)) {
            s->store_len = n;
            return;
        }
        ew_logf(s, "kv: %s is damaged; the app starts with an empty store", key);
    }
    memcpy(s->store, k_empty, sizeof(k_empty));      /* after the read, whatever came of it: the read wrote into this buffer */
    s->store_len = sizeof(k_empty);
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

void ew_store_set(ew_system *s, const char *key, size_t key_len, const uint8_t *val, size_t val_len, int is_nil)
{
    uint8_t *tmp;
    size_t len = 0;

    if (s->store == NULL || s->fg_def == NULL || key_len == 0 || key_len > 64) {
        return;
    }
    tmp = (uint8_t *)ew_alloc(s, EW_STORE_MAX);
    if (tmp == NULL) {
        return;
    }
    if (ew_cbor_map_set(s->store, s->store_len, key, key_len, is_nil ? NULL : val, val_len, tmp, EW_STORE_MAX, &len) != 0) {
        ew_logf(s, "app %s: store is full (%u bytes at most); the change was dropped", s->fg_def->id, (unsigned)EW_STORE_MAX);
        ew_free(s, tmp);
        return;
    }
    memcpy(s->store, tmp, len);
    s->store_len = len;
    s->store_dirty = 1;
    ew_free(s, tmp);
}

/* 存不成的時候：改過的記號留著，隔一陣子再試（每一輪都寫，壞掉或滿了的儲存會被一直敲）；app 要走了就是最後一次 */
#define STORE_RETRY_MS 10000u

int ew_store_wait_ms(const ew_system *s, uint32_t now)
{
    int32_t d;

    if (!s->store_dirty || s->store_retry_at == 0u || s->fg_def == NULL) {
        return -1;
    }
    d = (int32_t)(s->store_retry_at - now);
    return d < 0 ? 0 : (int)d;
}

void ew_store_flush(ew_system *s, int last)
{
    char key[64];
    uint32_t now;

    if (!s->store_dirty || s->fg_def == NULL || s->store == NULL) {
        return;
    }
    if (s->p.kv_put == NULL) {
        s->store_dirty = 0;
        return;                                      /* 沒有持久化：只活到重開機 */
    }
    now = s->p.now_ms(s->p.ctx);
    if (!last && s->store_retry_at != 0u && (int32_t)(now - s->store_retry_at) < 0) {
        return;
    }
    kv_name(key, sizeof(key), s->fg_def->id);
    if (s->p.kv_put(s->p.ctx, key, s->store, s->store_len) != 0) {
        s->store_retry_at = now + STORE_RETRY_MS;
        s->store_retry_at += s->store_retry_at == 0u;
        ew_logf(s, last ? "app %s: could not save its store; what it changed is lost" : "app %s: could not save its store, trying again later", s->fg_def->id);
        return;
    }
    s->store_dirty = 0;                              /* 寫好了才算存過 */
    s->store_retry_at = 0u;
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
