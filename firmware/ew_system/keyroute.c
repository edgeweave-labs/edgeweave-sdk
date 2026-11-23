/* 按鍵路由：實體鍵 → 語意（SPEC-METALIO §11-4）。純函式與小狀態機，沒有平台相依；對照表是資料（ew_keymap）。 */
#include <string.h>

#include "ew_system.h"

static const char *const k_role_label[EW_ROLE_COUNT] = {"HOME", "PREV", "NEXT", "VOL+", "VOL-", "SIDE"};

const char *ew_role_label(int role)
{
    return (role >= 0 && role < EW_ROLE_COUNT) ? k_role_label[role] : "";
}

void ew_keymap_default(ew_keymap *km)
{
    km->side_notify = 0;
    km->role[EW_PKEY_LEFT] = EW_ROLE_HOME;
    km->role[EW_PKEY_MIDDLE] = EW_ROLE_PREV;
    km->role[EW_PKEY_RIGHT] = EW_ROLE_NEXT;
    km->role[EW_PKEY_VOL_UP] = EW_ROLE_NEXT;
    km->role[EW_PKEY_VOL_DOWN] = EW_ROLE_PREV;
    km->role[EW_PKEY_SIDE] = EW_ROLE_SIDE;
}

void ew_keymap_vol_own(ew_keymap *km)
{
    ew_keymap_default(km);
    km->role[EW_PKEY_VOL_UP] = EW_ROLE_VOL_UP;
    km->role[EW_PKEY_VOL_DOWN] = EW_ROLE_VOL_DOWN;
}

void ew_keymap_from_settings(ew_keymap *km, int vol_own, int side_notify)
{
    if (vol_own) {
        ew_keymap_vol_own(km);
    } else {
        ew_keymap_default(km);
    }
    km->side_notify = side_notify ? 1u : 0u;
}

void ew_keyroute_init(ew_keyroute *kr, const ew_keymap *km)
{
    memset(kr, 0, sizeof(*kr));
    kr->map = *km;
    kr->map.role[EW_PKEY_LEFT] = EW_ROLE_HOME;   /* 左鍵永遠屬於系統，對照表改不了 */
    kr->repeat_key = -1;
}

void ew_keyroute_set_map(ew_keyroute *kr, const ew_keymap *km)
{
    kr->map = *km;
    kr->map.role[EW_PKEY_LEFT] = EW_ROLE_HOME;
}

static int put(ew_kact out[], int n, int max, int act, int role, int code)
{
    if (n < max) {
        out[n].act = act;
        out[n].role = role;
        out[n].code = code;
        return n + 1;
    }
    return n;
}

int ew_keyroute_key(ew_keyroute *kr, int pkey, int code, uint32_t now_ms, ew_kact out[], int max)
{
    int n = 0, role;

    if (pkey < 0 || pkey >= EW_PKEY_COUNT || code < EW_KEY_DOWN || code > EW_KEY_LONG) {
        return 0;
    }
    if (code == EW_KEY_DOWN) {
        kr->held[pkey] = 1;
    } else if (code == EW_KEY_UP) {
        kr->held[pkey] = 0;
    }
    if (pkey == EW_PKEY_LEFT) {
        if (code == EW_KEY_CLICK) {
            n = put(out, n, max, EW_KACT_HOME, EW_ROLE_HOME, code);
        } else if (code == EW_KEY_LONG) {
            n = put(out, n, max, EW_KACT_NOTIFY, EW_ROLE_HOME, code);
        }
        return n;                       /* 左鍵的 down／up 只有系統看，app 拿不到 */
    }
    role = kr->map.role[pkey];
    if (role <= EW_ROLE_HOME || role >= EW_ROLE_COUNT) {
        return 0;
    }
    if (pkey == EW_PKEY_RIGHT) {        /* 右鍵長按：先是 long，之後每秒一個 click，直到放開（連續翻頁） */
        if (code == EW_KEY_LONG) {
            kr->repeating = 1;
            kr->repeat_key = pkey;
            kr->repeat_at = now_ms + EW_REPEAT_MS;
        } else if (code == EW_KEY_UP) {
            kr->repeating = 0;
            kr->repeat_key = -1;
        }
    }
    if (role == EW_ROLE_SIDE && kr->map.side_notify) {      /* 設定：側上鍵打開通知（系統自己用，app 看不到這顆鍵） */
        return code == EW_KEY_CLICK ? put(out, n, max, EW_KACT_NOTIFY, role, code) : 0;
    }
    if (role == EW_ROLE_SIDE && code == EW_KEY_CLICK) {
        n = put(out, n, max, EW_KACT_REFRESH, role, code);   /* 側鍵：系統先整頁刷新一次，再把 click 送給 app 同步 */
    }
    return put(out, n, max, EW_KACT_APP, role, code);
}

int ew_keyroute_tick(ew_keyroute *kr, uint32_t now_ms, ew_kact out[], int max)
{
    int n = 0;

    if (!kr->repeating) {
        return 0;
    }
    if (!kr->held[kr->repeat_key]) {    /* 保險：放開的事件漏了也不會一直翻下去 */
        kr->repeating = 0;
        return 0;
    }
    if ((int32_t)(now_ms - kr->repeat_at) >= 0) {
        n = put(out, n, max, EW_KACT_APP, kr->map.role[kr->repeat_key], EW_KEY_CLICK);
        kr->repeat_at += EW_REPEAT_MS;
        if ((int32_t)(now_ms - kr->repeat_at) >= 0) {
            kr->repeat_at = now_ms + EW_REPEAT_MS;   /* 落後太多（app 忙）：不補發，只算一個 */
        }
    }
    return n;
}

int ew_keyroute_wait_ms(const ew_keyroute *kr, uint32_t now_ms)
{
    int32_t d;

    if (!kr->repeating) {
        return -1;
    }
    d = (int32_t)(kr->repeat_at - now_ms);
    return d < 0 ? 0 : (int)d;
}
