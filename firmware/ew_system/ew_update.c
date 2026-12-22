/* 系統更新（韌體 OTA）給畫面看的那一面：能力 sys.update、系統設定「更新方式」的行為、重開機之後的「已更新／沒更新成功」。
 *
 * 誰擁有什麼（一個狀態一個主人）：
 *   - 進度與失敗：node_core（它寫 flash，最清楚收到哪、驗過沒）；這裡只讀 node_ota_view_get，不留第二份。
 *   - 有沒有新版、要不要現在裝、取消過沒：只有 Hub 記一份（hub.firmware）；這裡不存任何一項。
 *   - 更新方式（自動、先問我）：系統設定 update（prov_settings.c）；Hub 不讀它，裝置在 begin 時用它決定收不收（ota_ask），Hub 只聽到「ask」。
 *   - 電量夠不夠開始：電源政策的 ew_power_ota_allowed（OTA 閘門用的同一個純函式）；這裡只是替按鈕的樣子問同一條規則。
 *   - 這一份小紀錄（kv，不在 OTA 會寫的槽裡）：seen（上次看到跑的版本）、at（那個版本第一次被看到的時間＝「裝好的時間」）、target（一次推送要去的版本，下載開始時寫下）。
 *     重開機之後 seen 不等於現在的版本而 target 等於它＝更新成功（done），但要等新映像被標成有效（node_ota_view.pending_verify 清掉：第一次連上 Hub 並宣告成功）；在那之前是 confirming（確認中），重開機會退回舊版；target 不等於現在的版本、而且這次開機沒有看過那次推送＝新版開不起來被退回（failed）。
 *     使用者看過（ack）就清掉，所以「已更新」只出現一次。seen 變了卻不是我們推的（USB 燒的）：靜靜記下來，不出畫面。
 * 畫面（設定的更新頁、更新中與完成的整頁）是板子那一側的系統 app；這裡只給它們資料。 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

#define NS_SYS "sys"
#define KEY_FW "fw"
#define ETA_MIN_ELAPSED_MS 2000u      /* 收了至少這麼久才估剩多少時間（一開始的速度不準） */

static const char *fw_version(const ew_system *s)
{
    return s->node->cfg.fw_version != NULL ? s->node->cfg.fw_version : "unknown";
}

/* ---------------------------------------------------------------- 小紀錄 */

static int rec_load(ew_system *s)
{
    uint8_t buf[EW_KV_MAX];
    size_t len = 0;
    char full[32];
    const uint8_t *v;
    size_t vn;

    snprintf(full, sizeof(full), "set.%s.%s", NS_SYS, KEY_FW);
    s->upd.seen[0] = s->upd.target[0] = s->upd.back[0] = '\0';
    s->upd.at = s->upd.back_id = 0;
    if (s->p.kv_get == NULL || s->p.kv_get(s->p.ctx, full, buf, sizeof(buf), &len) != 0 || len == 0 || len > sizeof(buf)) {
        return -1;
    }
    if (ew_cbor_map_find(buf, len, "seen", &v, &vn) == 0) {
        ncbor_r r;
        const char *t;
        size_t tn;
        ncbor_r_init(&r, v, vn);
        if (ncbor_r_text(&r, &t, &tn) == 0 && tn < sizeof(s->upd.seen)) {
            snprintf(s->upd.seen, sizeof(s->upd.seen), "%.*s", (int)tn, t);
        }
    }
    if (ew_cbor_map_find(buf, len, "target", &v, &vn) == 0) {
        ncbor_r r;
        const char *t;
        size_t tn;
        ncbor_r_init(&r, v, vn);
        if (ncbor_r_text(&r, &t, &tn) == 0 && tn < sizeof(s->upd.target)) {
            snprintf(s->upd.target, sizeof(s->upd.target), "%.*s", (int)tn, t);
        }
    }
    if (ew_cbor_map_find(buf, len, "at", &v, &vn) == 0) {
        ncbor_r r;
        int64_t x;
        ncbor_r_init(&r, v, vn);
        if (ncbor_r_int(&r, &x) == 0 && x > 0) {
            s->upd.at = x;
        }
    }
    if (ew_cbor_map_find(buf, len, "back", &v, &vn) == 0) {
        ncbor_r r;
        const char *t;
        size_t tn;
        ncbor_r_init(&r, v, vn);
        if (ncbor_r_text(&r, &t, &tn) == 0 && tn < sizeof(s->upd.back)) {
            snprintf(s->upd.back, sizeof(s->upd.back), "%.*s", (int)tn, t);
        }
    }
    if (ew_cbor_map_find(buf, len, "back_id", &v, &vn) == 0) {
        ncbor_r r;
        int64_t x;
        ncbor_r_init(&r, v, vn);
        if (ncbor_r_int(&r, &x) == 0 && x > 0 && x <= 0xffffffffll) {
            s->upd.back_id = (uint32_t)x;
        }
    }
    return 0;
}

static void rec_save(ew_system *s)
{
    uint8_t buf[200];
    char full[32];
    ncbor_w w;

    if (s->p.kv_put == NULL) {
        return;
    }
    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_map(&w, 5);
    ncbor_w_text(&w, "seen");
    ncbor_w_text(&w, s->upd.seen);
    ncbor_w_text(&w, "target");
    ncbor_w_text(&w, s->upd.target);
    ncbor_w_text(&w, "at");
    ncbor_w_int(&w, s->upd.at);
    ncbor_w_text(&w, "back");
    ncbor_w_text(&w, s->upd.back);
    ncbor_w_text(&w, "back_id");
    ncbor_w_int(&w, (int64_t)s->upd.back_id);
    if (w.overflow) {
        return;
    }
    snprintf(full, sizeof(full), "set.%s.%s", NS_SYS, KEY_FW);
    (void)s->p.kv_put(s->p.ctx, full, buf, w.len);
}

static int64_t epoch_now(ew_system *s)
{
    int64_t e = 0;
    return (s->p.epoch != NULL && s->p.epoch(s->p.ctx, &e) == 0 && e > 0) ? e : 0;
}

void ew_update_load(ew_system *s)
{
    memset(&s->upd, 0, sizeof(s->upd));
    s->upd.loaded = rec_load(s) == 0;
}

/* ---------------------------------------------------------------- 結果（從紀錄看）：EW_UPD_* */

enum { RES_NONE = 0, RES_DONE, RES_FAILED };

static int record_result(const ew_system *s)
{
    const char *cur = fw_version(s);

    if (s->upd.target[0] == '\0') {
        return RES_NONE;
    }
    if (strcmp(s->upd.target, cur) == 0) {
        return strcmp(s->upd.seen, cur) != 0 ? RES_DONE : RES_NONE;   /* 已經確認過就沒有事 */
    }
    return s->upd.saw_push ? RES_NONE : RES_FAILED;                   /* 這次開機看過那次推送（取消了）就不是失敗；沒看過＝新版開不起來被退回 */
}

int ew_update_result_pending(const ew_system *s)
{
    return record_result(s) != RES_NONE;
}

/* ui task：每一輪。看進度寫下 target、處理取消、第一次看到新版本時記下來、結果還沒給人看就把畫面帶出來。 */
void ew_update_step(ew_system *s)
{
    node_ota_view v;
    const char *cur = fw_version(s);
    int dirty = 0;

    node_ota_view_get(s->node, &v);              /* 先拿，不在 ew_lock 裡：net task 是先持 node 的鎖、再進 ew_lock（hook），不能反過來 */
    if (!s->upd.back_read) {                     /* 開機後第一輪：退回來的話，新映像臨走前寫的原因（試開機 log 的最後一行）收進紀錄，等第一次解鎖時給人看一次；同一份 log（id）只收一次 */
        char why[sizeof(s->upd.back)];
        uint32_t id = 0u;

        s->upd.back_read = 1;
        if (node_trial_back(s->node, why, sizeof(why), &id) == 1 && id != s->upd.back_id) {
            snprintf(s->upd.back, sizeof(s->upd.back), "%s", why);
            s->upd.back_id = id;
            dirty = 1;
        }
    }
    if (v.state != NODE_OTA_IDLE && v.to[0] != '\0') {
        s->upd.saw_push = 1;
        if (strcmp(s->upd.target, v.to) != 0) {
            snprintf(s->upd.target, sizeof(s->upd.target), "%s", v.to);
            dirty = 1;
        }
    } else if (s->upd.saw_push && s->upd.target[0] != '\0' && strcmp(s->upd.target, cur) != 0) {
        s->upd.target[0] = '\0';                 /* 看過那次推送、現在什麼都沒有也不是失敗：使用者取消了 */
        s->upd.saw_push = 0;
        dirty = 1;
    }
    if (s->upd.seen[0] == '\0' || (strcmp(s->upd.seen, cur) != 0 && strcmp(s->upd.target, cur) != 0)) {
        snprintf(s->upd.seen, sizeof(s->upd.seen), "%s", cur);        /* 第一次、或不是我們推的（USB 燒的）：記下來就好 */
        s->upd.at = epoch_now(s);
        s->upd.target[0] = '\0';
        dirty = 1;
    } else if (s->upd.at == 0 && strcmp(s->upd.seen, cur) == 0 && epoch_now(s) > 0) {
        s->upd.at = epoch_now(s);                 /* 那時時鐘還沒校準：現在知道時間了，補上（比真正裝好的晚一點，總比沒有好） */
        dirty = 1;
    }
    if (s->upd.done_at == 0 && record_result(s) == RES_DONE) {
        s->upd.done_at = epoch_now(s);               /* 新版第一次跑起來的時間（不是使用者按好的時間） */
    }
    if (dirty) {
        rec_save(s);
    }
    if (s->upd.back[0] != '\0' && s->fg_kind == EW_FG_APP && s->fg_def != NULL && !s->standby && !s->lock_req && !ew_overlay_is_open(s) &&
        strcmp(s->fg_def->id, s->p.home_id != NULL ? s->p.home_id : "home") == 0) {
        /* The first time the home page is up after the old image came back: one line at its top, "已退回上一版 · <why>", that the next draw does not have (the same one-time band as an overlay's notice, slimmer). Said once: the
         * word is taken out of the record at the same time (the log's id stays, so the same log is not taken again at the next boot). */
        snprintf(s->banner, sizeof(s->banner), "已退回上一版 · %s", strcmp(s->upd.back, NODE_TRIAL_WHY_AP_WORD) == 0 ? "連不上基地台" : "連不上主機");
        s->banner_slim = 1;
        s->upd.back[0] = '\0';
        rec_save(s);
        (void)ew_present_last_ex(s, NULL, NULL, 0);
    }
    if (!s->upd.raised && ew_update_result_pending(s) && s->fg_kind == EW_FG_APP && s->fg_def != NULL && !s->standby && !s->lock_req &&
        strcmp(s->fg_def->id, s->p.home_id != NULL ? s->p.home_id : "home") == 0 && ew_app_find(s, "update") != NULL) {
        s->upd.raised = 1;                       /* 開機時鎖著、解鎖後才輪到：這一次開機只帶出來一次 */
        ew_fg_launch(s, "update", NULL);
    }
}

/* 開機時第一個前景：有結果還沒給人看就是更新頁（沒鎖的時候；鎖著的開機由 ew_update_step 在解鎖之後帶出來），否則照舊。 */
const char *ew_update_boot_app(ew_system *s, const char *home)
{
    if (ew_update_result_pending(s) && ew_app_find(s, "update") != NULL) {
        s->upd.raised = 1;
        return "update";
    }
    return home;
}

/* ---------------------------------------------------------------- 先問我（node_core 的 ota_ask） */

int ew_system_ota_ask(ew_system *s, const char *version, uint32_t size, int confirmed)
{
    int fresh;
    char title[80];

    (void)size;
    if (confirmed || ew_system_setting(s, EW_SYSSET_UPDATE) != EW_UPDATE_ASK) {
        return 0;
    }
    ew_lock(s);
    fresh = strcmp(s->upd.notified, version) != 0;           /* 同一個版本這一次開機只通知一次（Hub 每次同步都會再問） */
    if (fresh) {
        snprintf(s->upd.notified, sizeof(s->upd.notified), "%s", version);
    }
    ew_unlock(s);
    if (fresh) {
        snprintf(title, sizeof(title), "系統有新版 %s", version);
        ew_system_notify_post(s, "update", title, "到設定更新");
    }
    return 1;
}

/* ---------------------------------------------------------------- sys.update */

static const char *mode_name(const ew_system *s)
{
    return ew_system_setting(s, EW_SYSSET_UPDATE) == EW_UPDATE_ASK ? "先問我" : "自動";
}

static int can_start(ew_system *s)
{
    node_power_record pw;

    if (s->p.power == NULL || s->p.power(s->p.ctx, &pw) != 0) {
        return 0;
    }
    return ew_power_ota_allowed(&s->p.shell->power, pw.pct, pw.vbus > 0);
}

size_t ew_prov_update(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    ncbor_w w;
    node_ota_view v;
    const char *cur = fw_version(s);
    const char *state = "idle", *to = NULL, *prev = NULL;
    int res, can_cancel = 0, nfields;
    int64_t eta = -1;

    (void)args;
    (void)n;
    if (strcmp(method, "cancel") == 0) {
        int rc;
        if (s->fg_def == NULL || !s->fg_def->system) {
            return ew_result_error(s, "denied: 只有系統 app 可以取消更新");
        }
        rc = node_ota_cancel(s->node);
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, rc == 0 ? 1u : 2u);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, rc == 0);
        if (rc != 0) {
            ncbor_w_text(&w, "error");
            ncbor_w_text(&w, rc == -1 ? "too_late: the image is complete and being checked" : "not_active: no update is downloading");
        }
        return w.len;
    }
    if (strcmp(method, "accept") == 0 || strcmp(method, "revert") == 0) {
        const int accept = method[0] == 'a';
        int ok = 0, rc = -1;

        if (s->fg_def == NULL || !s->fg_def->system) {
            return ew_result_error(s, "denied: 只有系統 app 可以決定新映像的去留");
        }
        node_ota_view_get(s->node, &v);
        if (v.state == NODE_OTA_IDLE && v.pending_verify && record_result(s) == RES_DONE) {      /* confirming: the new image runs and has not been to the Hub */
            rc = accept ? node_trial_accept(s->node) : node_trial_revert(s->node);
            ok = rc == 0;       /* revert does not return on a device */
        }
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, ok ? 1u : 2u);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, ok);
        if (!ok) {
            ncbor_w_text(&w, "error");
            ncbor_w_text(&w, rc == -2 ? "not_kept: the bootloader could not be told to keep the new image, it is still on trial" : "not_confirming: the new image is not waiting for the owner's answer");
        }
        return w.len;
    }
    if (strcmp(method, "ack") == 0) {
        if (s->fg_def == NULL || !s->fg_def->system) {
            return ew_result_error(s, "denied: 只有系統 app 可以確認更新的結果");
        }
        node_ota_view_get(s->node, &v);
        if (v.state == NODE_OTA_FAILED) {
            node_ota_ack(s->node);
        }
        if ((v.state == NODE_OTA_IDLE || v.state == NODE_OTA_FAILED) && !(v.pending_verify && record_result(s) == RES_DONE)) {   /* still confirming: it is not "updated" yet, so nothing is seen and the record stays */
            if (strcmp(s->upd.seen, cur) != 0) {
                snprintf(s->upd.seen, sizeof(s->upd.seen), "%s", cur);       /* 已更新：這個版本現在是「看過的」，裝好的時間從它第一次跑起來算 */
                s->upd.at = s->upd.done_at > 0 ? s->upd.done_at : epoch_now(s);
            }
            s->upd.target[0] = '\0';
            s->upd.saw_push = 0;
            rec_save(s);
        }
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, 1);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        return w.len;
    }
    if (strcmp(method, "state") != 0) {
        return ew_result_not_supported(s, "sys.update", method);
    }
    node_ota_view_get(s->node, &v);
    res = record_result(s);
    switch (v.state) {
    case NODE_OTA_DOWNLOADING:
        state = "downloading";
        to = v.to;
        can_cancel = 1;
        if (v.received > 0u && v.elapsed_ms >= ETA_MIN_ELAPSED_MS) {
            eta = (int64_t)(((uint64_t)(v.size - v.received) * v.elapsed_ms / v.received + 999u) / 1000u);
        }
        break;
    case NODE_OTA_CHECKING:
        state = "checking";
        to = v.to;
        break;
    case NODE_OTA_REBOOTING:
        state = "rebooting";
        to = v.to;
        break;
    case NODE_OTA_FAILED:
        state = "failed";
        to = v.to;
        break;
    default:
        if (res == RES_DONE) {
            state = v.pending_verify ? "confirming" : "done";   /* the new image runs, but the bootloader has not been told it is good (the first Hub session after the restart does that): a restart now goes back to the old one, so it is not "updated" yet */
            to = cur;
        } else if (res == RES_FAILED) {
            state = "failed";
            to = s->upd.target;
        }
        break;
    }
    prev = (v.state == NODE_OTA_IDLE && res == RES_DONE && v.pending_verify && s->upd.seen[0] != '\0' && strcmp(s->upd.seen, cur) != 0) ? s->upd.seen : NULL;   /* confirming: the version before the update, where "go back" goes */
    nfields = 8 + (to != NULL ? 1 : 0) + (eta >= 0 ? 1 : 0) + ((s->upd.at > 0 && strcmp(s->upd.seen, cur) == 0) ? 1 : 0) + (prev != NULL ? 1 : 0);
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, (uint64_t)nfields);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "state");
    ncbor_w_text(&w, state);
    ncbor_w_text(&w, "from");
    ncbor_w_text(&w, cur);
    if (to != NULL) {
        ncbor_w_text(&w, "to");
        ncbor_w_text(&w, to);
    }
    ncbor_w_text(&w, "received");
    ncbor_w_uint(&w, v.received);
    ncbor_w_text(&w, "size");
    ncbor_w_uint(&w, v.size);
    if (eta >= 0) {
        ncbor_w_text(&w, "eta_s");
        ncbor_w_int(&w, eta);
    }
    ncbor_w_text(&w, "can_cancel");
    ncbor_w_bool(&w, can_cancel);
    ncbor_w_text(&w, "can_start");
    ncbor_w_bool(&w, can_start(s));
    ncbor_w_text(&w, "mode");
    ncbor_w_text(&w, mode_name(s));
    if (s->upd.at > 0 && strcmp(s->upd.seen, cur) == 0) {
        ncbor_w_text(&w, "installed_at");
        ncbor_w_int(&w, s->upd.at);
    }
    if (prev != NULL) {
        ncbor_w_text(&w, "prev");
        ncbor_w_text(&w, prev);
    }
    return w.overflow ? ew_result_error(s, "too_large: result does not fit") : w.len;
}
