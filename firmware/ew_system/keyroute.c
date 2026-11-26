/* 按鍵路由：實體鍵 → 語意。純函式與小狀態機，沒有平台相依；對照表是資料（ew_keymap），有哪幾顆鍵、哪顆屬於系統是 shell 的資料（ew_keys）。 */
#include <string.h>

#include "ew_system.h"

/* 屬於系統的鍵：HOME 鍵與助理鍵的語意是固定的，對照表改不了（kv 裡舊的設定直接忽略） */
static void pin_system_keys(const ew_keys *keys, ew_keymap *km)
{
    if (keys->home_pkey >= 0) {
        km->role[keys->home_pkey] = EW_ROLE_HOME;
    }
    if (keys->assistant_pkey >= 0) {
        km->role[keys->assistant_pkey] = EW_ROLE_ASSISTANT;
    }
}

static void from_table(const ew_keys *keys, const int8_t table[EW_KEYS_MAX], ew_keymap *km)
{
    int i;

    for (i = 0; i < EW_KEYS_MAX; ++i) {
        km->role[i] = i < keys->nkeys ? table[i] : (int8_t)EW_ROLE_NONE;
    }
    pin_system_keys(keys, km);
}

void ew_keymap_default(const ew_keys *keys, ew_keymap *km)
{
    from_table(keys, keys->role_default, km);
}

void ew_keymap_vol_own(const ew_keys *keys, ew_keymap *km)
{
    from_table(keys, keys->role_vol_own, km);
}

void ew_keymap_from_settings(const ew_keys *keys, ew_keymap *km, int vol_own)
{
    if (vol_own) {
        ew_keymap_vol_own(keys, km);
    } else {
        ew_keymap_default(keys, km);
    }
}

void ew_keyroute_init(ew_keyroute *kr, const ew_keys *keys, const ew_keymap *km)
{
    memset(kr, 0, sizeof(*kr));
    kr->keys = keys;
    kr->map = *km;
    pin_system_keys(keys, &kr->map);
}

void ew_keyroute_set_map(ew_keyroute *kr, const ew_keymap *km)
{
    kr->map = *km;
    pin_system_keys(kr->keys, &kr->map);
}

static int put(ew_kact out[], int n, int max, int act, int role, int code, int pkey)
{
    if (n < max) {
        out[n].pkey = pkey;
        out[n].act = act;
        out[n].role = role;
        out[n].code = code;
        return n + 1;
    }
    return n;
}

void ew_keyroute_set_soft(ew_keyroute *kr, unsigned mask)
{
    kr->soft = mask;
}

int ew_keyroute_key(ew_keyroute *kr, int pkey, int code, ew_kact out[], int max)
{
    int n = 0, role;

    if (pkey < 0 || pkey >= kr->keys->nkeys || code < EW_KEY_DOWN || code > EW_KEY_LONG) {
        return 0;
    }
    if (code == EW_KEY_DOWN) {
        kr->held[pkey] = 1;
    } else if (code == EW_KEY_UP) {
        kr->held[pkey] = 0;
    }
    if (pkey == kr->keys->home_pkey) {
        if (code == EW_KEY_CLICK) {
            n = put(out, n, max, EW_KACT_HOME, EW_ROLE_HOME, code, pkey);
        } else if (code == EW_KEY_LONG) {
            n = put(out, n, max, EW_KACT_NOTIFY, EW_ROLE_HOME, code, pkey);
        }
        return n;                       /* HOME 鍵的 down／up 只有系統看，app 拿不到 */
    }
    role = kr->map.role[pkey];
    if (role <= EW_ROLE_HOME || role >= EW_ROLE_COUNT) {
        return 0;
    }
    if (role == EW_ROLE_ASSISTANT) {    /* The side key: the system's (an app never gets it as a button). Every event is an action; what it does depends on the app in front (ew_system.c, overlay.c). */
        return put(out, n, max, EW_KACT_ASSISTANT, role, code, pkey);
    }
    if (kr->soft & (1u << pkey)) {      /* app 自訂的軟鍵（sys.softkeys）：click／long 是 app 的 press，down／up 吃掉；全域的上一頁／下一頁不送 */
        return (code == EW_KEY_CLICK || code == EW_KEY_LONG) ? put(out, n, max, EW_KACT_SOFTKEY, role, code, pkey) : 0;
    }
    return put(out, n, max, EW_KACT_APP, role, code, pkey);
}
