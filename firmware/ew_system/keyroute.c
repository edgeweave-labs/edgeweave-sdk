/* 按鍵路由：實體鍵 → 語意（SPEC-METALIO §11-4）。純函式與小狀態機，沒有平台相依；對照表是資料（ew_keymap）。 */
#include <string.h>

#include "ew_system.h"

static const char *const k_role_label[EW_ROLE_COUNT] = {"HOME", "PREV", "NEXT", "VOL+", "VOL-", "ASSIST"};

const char *ew_role_label(int role)
{
    return (role >= 0 && role < EW_ROLE_COUNT) ? k_role_label[role] : "";
}

void ew_keymap_default(ew_keymap *km)
{
    km->role[EW_PKEY_LEFT] = EW_ROLE_HOME;
    km->role[EW_PKEY_MIDDLE] = EW_ROLE_PREV;
    km->role[EW_PKEY_RIGHT] = EW_ROLE_NEXT;
    km->role[EW_PKEY_VOL_UP] = EW_ROLE_NEXT;
    km->role[EW_PKEY_VOL_DOWN] = EW_ROLE_PREV;
    km->role[EW_PKEY_SIDE] = EW_ROLE_ASSISTANT;      /* 側上鍵固定是個人助理（kv 裡舊的 side 設定直接忽略） */
}

void ew_keymap_vol_own(ew_keymap *km)
{
    ew_keymap_default(km);
    km->role[EW_PKEY_VOL_UP] = EW_ROLE_VOL_UP;
    km->role[EW_PKEY_VOL_DOWN] = EW_ROLE_VOL_DOWN;
}

void ew_keymap_from_settings(ew_keymap *km, int vol_own)
{
    if (vol_own) {
        ew_keymap_vol_own(km);
    } else {
        ew_keymap_default(km);
    }
}

void ew_keyroute_init(ew_keyroute *kr, const ew_keymap *km)
{
    memset(kr, 0, sizeof(*kr));
    kr->map = *km;
    kr->map.role[EW_PKEY_LEFT] = EW_ROLE_HOME;   /* 左鍵永遠屬於系統，對照表改不了 */
    kr->map.role[EW_PKEY_SIDE] = EW_ROLE_ASSISTANT;   /* 側上鍵固定是個人助理 */
}

void ew_keyroute_set_map(ew_keyroute *kr, const ew_keymap *km)
{
    kr->map = *km;
    kr->map.role[EW_PKEY_LEFT] = EW_ROLE_HOME;
    kr->map.role[EW_PKEY_SIDE] = EW_ROLE_ASSISTANT;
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
            n = put(out, n, max, EW_KACT_HOME, EW_ROLE_HOME, code, pkey);
        } else if (code == EW_KEY_LONG) {
            n = put(out, n, max, EW_KACT_NOTIFY, EW_ROLE_HOME, code, pkey);
        }
        return n;                       /* 左鍵的 down／up 只有系統看，app 拿不到 */
    }
    role = kr->map.role[pkey];
    if (role <= EW_ROLE_HOME || role >= EW_ROLE_COUNT) {
        return 0;
    }
    if (role == EW_ROLE_ASSISTANT) {    /* 側上鍵：系統自己用（打開個人助理），app 看不到這顆鍵；不刷新畫面 */
        return code == EW_KEY_CLICK ? put(out, n, max, EW_KACT_ASSISTANT, role, code, pkey) : 0;
    }
    if (kr->soft & (1u << pkey)) {      /* app 自訂的軟鍵（sys.softkeys）：click／long 是 app 的 press，down／up 吃掉；全域的上一頁／下一頁不送 */
        return (code == EW_KEY_CLICK || code == EW_KEY_LONG) ? put(out, n, max, EW_KACT_SOFTKEY, role, code, pkey) : 0;
    }
    return put(out, n, max, EW_KACT_APP, role, code, pkey);
}
