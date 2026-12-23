/* 裝置端 app host：本機能力表、能力解析（本機 → Hub 來源 → 離線）、init 訊息、app 的呼叫與訂閱路由。
 *
 * app 在 Lua 裡呼叫方法時，weave.lua 把一則 call 訊息交給 rt_platform.send；這裡在 send 裡只「排隊」（Lua 這一輪還沒結束，
 * 不能從裡面再呼叫 rt_deliver），這一輪事件處理完（ew_apphost_pump）再一個一個執行、把 reply 送回去；
 * reply 又可能讓 app 發出新的呼叫，pump 迴圈到沒有為止（有上限，免得 app 用呼叫洗版卡住系統）。
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

#define PUMP_MAX 256

static const char *const M_SHOW[] = {"show"};
static const char *const M_STATUS[] = {"status"};
#if EW_CAP_SYS_DEBUG
static const char *const M_DEBUG[] = {"status", "enable", "disable"};
#endif
static const char *const M_RENDER[] = {"render"};
static const char *const M_APPS[] = {"list", "launch", "stop"};
static const char *const M_GET[] = {"get"};
static const char *const M_WIDGET[] = {"publish", "clear", "list", "get", "place", "reset"};
static const char *const M_NOTIFY[] = {"list", "count", "mark_read", "post", "clear"};
static const char *const M_CHROME[] = {"set", "get"};
static const char *const M_APP[] = {"get", "keep_awake", "page", "place"};
static const char *const M_NETSTATUS[] = {"get"};
static const char *const M_NETHTTP[] = {"request", "get"};
static const char *const M_NETWIFI[] = {"scan", "saved", "join", "forget"};
static const char *const M_NETCELL[] = {"set_roaming"};
static const char *const M_HAPTIC[] = {"play"};
static const char *const M_NOW[] = {"now"};
static const char *const M_SOFTKEYS[] = {"set", "clear"};
#if EW_CAP_SYS_OVERLAY
static const char *const M_OVERLAY[] = {"open", "show", "close"};
#endif
#if EW_CAP_AUDIO_MIC
static const char *const M_MIC[] = {"start", "stop", "cancel", "discard"};
#endif
#if EW_CAP_AUDIO_SPEAKER
static const char *const M_SPEAKER[] = {"play", "stop", "set_volume"};
#endif
#if EW_CAP_CAMERA_STILL
static const char *const M_CAMERA[] = {"take", "get", "cancel", "discard"};
#endif
#if EW_CAP_SYS_INSPECT
static const char *const M_INSPECT[] = {"at"};
#endif
#if EW_CAP_SENSE_MOTION
static const char *const M_MOTION[] = {"read"};
#endif
#if EW_CAP_SYS_CAPTURE
static const char *const M_CAPTURE[] = {"screen", "discard"};
#endif
static const char *const M_UPDATE[] = {"state", "cancel", "ack"};
static const char *const M_SETTINGS[] = {"system", "set", "app", "app_set", "app_reset", "app_home", "open", "info", "clear_afterimage", "app_perm", "app_remove", "app_rollback"};
static const uint8_t k_empty_spec[] = {0xa0};

/* ---- 小工具 */

void *ew_alloc(ew_system *s, size_t n)
{
    return s->p.alloc(s->p.ctx, NULL, n);
}

void ew_free(ew_system *s, void *p)
{
    if (p != NULL) {
        (void)s->p.alloc(s->p.ctx, p, 0);
    }
}

void ew_logf(ew_system *s, const char *fmt, ...)
{
    char line[280];   /* the lat line of an interaction is about 200 characters with 10-digit times */
    va_list ap;

    if (s->p.log == NULL) {
        return;
    }
    va_start(ap, fmt);
    (void)vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    s->p.log(s->p.ctx, line);
}

void ew_lock(ew_system *s)
{
    if (s->p.lock != NULL) {
        s->p.lock(s->p.ctx);
    }
}

void ew_unlock(ew_system *s)
{
    if (s->p.unlock != NULL) {
        s->p.unlock(s->p.ctx);
    }
}

static int role_of_id(const char *id)
{
    if (strcmp(id, "prev") == 0) {
        return EW_ROLE_PREV;
    }
    if (strcmp(id, "next") == 0) {
        return EW_ROLE_NEXT;
    }
    if (strcmp(id, "vol_up") == 0) {
        return EW_ROLE_VOL_UP;
    }
    if (strcmp(id, "vol_down") == 0) {
        return EW_ROLE_VOL_DOWN;
    }
    return EW_ROLE_NONE;                  /* home、side（個人助理）、power 等：app 永遠拿不到 */
}

/* ---- 本機能力表 */

static void add_cap(ew_system *s, const char *id, const char *kind, const uint8_t *spec, size_t spec_len, int provider, int role,
                    const char *const *methods, unsigned nmethods)
{
    ew_cap *c;
    if (s->nlcaps >= EW_MAX_LCAPS) {
        ew_logf(s, "capability %s (%s) dropped: the table of local capabilities is full (%u)", id, kind, (unsigned)EW_MAX_LCAPS);
        return;
    }
    c = &s->lcaps[s->nlcaps++];
    memset(c, 0, sizeof(*c));
    c->id = id;
    c->kind = kind;
    c->spec = spec;
    c->spec_len = spec_len;
    c->def = ew_kind_find(kind);
    c->provider = provider;
    c->role = role;
    c->methods = methods;
    c->nmethods = nmethods;
}

void ew_apphost_build_caps(ew_system *s)
{
    const node_board *b = s->node->cfg.board;
    unsigned i;

    s->nlcaps = 0;
    for (i = 0; i < b->ncaps; ++i) {
        const node_cap_desc *d = &b->caps[i];
        if (strcmp(d->kind, "display.scene") == 0) {
            add_cap(s, d->id, d->kind, d->spec, d->spec_len, EW_PROV_NODE, EW_ROLE_NONE, M_SHOW, 1);
        } else if (strcmp(d->kind, "input.touch") == 0 || strcmp(d->kind, "sense.battery") == 0) {
            add_cap(s, d->id, d->kind, d->spec, d->spec_len, EW_PROV_NODE, EW_ROLE_NONE, NULL, 0);
        } else if (strcmp(d->kind, "input.button") == 0) {
            const int role = role_of_id(d->id);
            if (role != EW_ROLE_NONE) {
                add_cap(s, d->id, d->kind, d->spec, d->spec_len, EW_PROV_NODE, role, NULL, 0);
            }
        } else if (strcmp(d->kind, "sys.clock") == 0) {
            add_cap(s, d->id, d->kind, d->spec, d->spec_len, EW_PROV_NODE, EW_ROLE_NONE, M_NOW, 1);   /* 唯讀的時鐘（T4）：系統 app 的狀態列用 */
        } else if (strcmp(d->kind, "sys.firmware") == 0) {
            add_cap(s, d->id, d->kind, d->spec, d->spec_len, EW_PROV_NODE, EW_ROLE_NONE, M_STATUS, 1);   /* 只讀 status：寫入與重開機不給 app */
#if EW_CAP_SYS_DEBUG
        } else if (strcmp(d->kind, "sys.debug") == 0 && s->node->plat.debug_status != NULL) {
            add_cap(s, d->id, d->kind, d->spec, d->spec_len, EW_PROV_NODE, EW_ROLE_NONE, M_DEBUG, 3);     /* the switch on the settings page: this device's own, with or without a Hub */
#endif
        }
    }
    add_cap(s, "text", "raster.text", k_empty_spec, sizeof(k_empty_spec), EW_PROV_RASTER, EW_ROLE_NONE, M_RENDER, 1);
    add_cap(s, "apps", "sys.apps", k_empty_spec, sizeof(k_empty_spec), EW_PROV_APPS, EW_ROLE_NONE, M_APPS, 3);
    add_cap(s, "status", "sys.status", k_empty_spec, sizeof(k_empty_spec), EW_PROV_STATUS, EW_ROLE_NONE, M_GET, 1);
    add_cap(s, "widget", "ui.widget", k_empty_spec, sizeof(k_empty_spec), EW_PROV_WIDGET, EW_ROLE_NONE, M_WIDGET, 6);
    add_cap(s, "notify", "sys.notify", k_empty_spec, sizeof(k_empty_spec), EW_PROV_NOTIFY, EW_ROLE_NONE, M_NOTIFY, 5);
    add_cap(s, "settings", "sys.settings", k_empty_spec, sizeof(k_empty_spec), EW_PROV_SETTINGS, EW_ROLE_NONE, M_SETTINGS, 12);
    add_cap(s, "update", "sys.update", k_empty_spec, sizeof(k_empty_spec), EW_PROV_UPDATE, EW_ROLE_NONE, M_UPDATE, 3);
    add_cap(s, "softkeys", "sys.softkeys", k_empty_spec, sizeof(k_empty_spec), EW_PROV_SOFTKEYS, EW_ROLE_NONE, M_SOFTKEYS, 2);
    add_cap(s, "chrome", "ui.chrome", k_empty_spec, sizeof(k_empty_spec), EW_PROV_CHROME, EW_ROLE_NONE, M_CHROME, 2);
    add_cap(s, "app", "sys.app", k_empty_spec, sizeof(k_empty_spec), EW_PROV_APP, EW_ROLE_NONE, M_APP, 2);
    add_cap(s, "netstatus", "net.status", k_empty_spec, sizeof(k_empty_spec), EW_PROV_NET, EW_ROLE_NONE, M_NETSTATUS, 1);
    if (s->p.http != NULL || s->p.borrow != NULL) {      /* 沒有網路提供者（Wi-Fi 的 http、借網路的 borrow 都沒有）的平台：net.http 不出現（app 要它就是「這台裝置上沒有」） */
        add_cap(s, "http", "net.http", k_empty_spec, sizeof(k_empty_spec), EW_PROV_NET, EW_ROLE_NONE, M_NETHTTP, 2);
    }
    if (s->p.wifi != NULL) {                              /* 沒有 Wi-Fi 可選的平台：net.wifi 不出現（只有系統 app 叫得動，一般 app 叫它回 denied） */
        add_cap(s, "wifi", "net.wifi", k_empty_spec, sizeof(k_empty_spec), EW_PROV_NET, EW_ROLE_NONE, M_NETWIFI, 4);
    }
    if (s->p.cellular != NULL) {                          /* 沒有 4G 的平台：net.cellular 不出現（和 net.wifi 一樣只有系統 app 叫得動） */
        add_cap(s, "cellular", "net.cellular", k_empty_spec, sizeof(k_empty_spec), EW_PROV_NET, EW_ROLE_NONE, M_NETCELL, 1);
    }
#if EW_CAP_SYS_OVERLAY
    add_cap(s, "overlay", "sys.overlay", k_empty_spec, sizeof(k_empty_spec), EW_PROV_OVERLAY, EW_ROLE_NONE, M_OVERLAY, 3);
#endif
#if EW_CAP_SYS_INSPECT
    add_cap(s, "inspect", "sys.inspect", k_empty_spec, sizeof(k_empty_spec), EW_PROV_INSPECT, EW_ROLE_NONE, M_INSPECT, 1);
#endif
#if EW_CAP_SYS_CAPTURE
    add_cap(s, "capture", "sys.capture", k_empty_spec, sizeof(k_empty_spec), EW_PROV_CAPTURE, EW_ROLE_NONE, M_CAPTURE, 2);
#endif
#if EW_CAP_AUDIO_MIC
    if (s->p.mic != NULL) {                               /* the board declares the kind, but its driver may not be there on this boot (the module did not answer): then the capability does not appear, like net.wifi without a radio */
        add_cap(s, "mic", "audio.mic", k_empty_spec, sizeof(k_empty_spec), EW_PROV_MIC, EW_ROLE_NONE, M_MIC, 4);
    }
#endif
#if EW_CAP_AUDIO_SPEAKER
    if (s->p.speaker != NULL) {                           /* same rule as the microphone: declared by the board, present on this boot only when the driver is given */
        add_cap(s, "speaker", "audio.speaker", k_empty_spec, sizeof(k_empty_spec), EW_PROV_SPEAKER, EW_ROLE_NONE, M_SPEAKER, 3);
    }
#endif
#if EW_CAP_CAMERA_STILL
    if (s->p.camera != NULL) {                            /* declared by the board, present on this boot only when the driver is given (a camera was found): a boot without one leaves the capability out */
        add_cap(s, "camera", "camera.still", k_empty_spec, sizeof(k_empty_spec), EW_PROV_CAMERA, EW_ROLE_NONE, M_CAMERA, 4);
    }
#endif
#if EW_CAP_SENSE_MOTION
    if (s->p.motion != NULL) {                            /* the chip did not answer at boot (or the board has none): sense.motion does not appear */
        add_cap(s, "motion", "sense.motion", k_empty_spec, sizeof(k_empty_spec), EW_PROV_MOTION, EW_ROLE_NONE, M_MOTION, 1);
    }
#endif
    if (s->p.haptic != NULL) {                            /* 沒有馬達的板子：haptic.pulse 不出現 */
        add_cap(s, "haptic", "haptic.pulse", k_empty_spec, sizeof(k_empty_spec), EW_PROV_HAPTIC, EW_ROLE_NONE, M_HAPTIC, 1);
    }
}

const ew_cap *ew_apphost_find_cap(const ew_system *s, const char *id)
{
    unsigned i;
    for (i = 0; i < s->nlcaps; ++i) {
        if (strcmp(s->lcaps[i].id, id) == 0) {
            return &s->lcaps[i];
        }
    }
    return NULL;
}

const ew_cap *ew_apphost_role_cap(const ew_system *s, int role)
{
    unsigned i;
    for (i = 0; i < s->nlcaps; ++i) {
        if (s->lcaps[i].role == role && role != EW_ROLE_NONE) {
            return &s->lcaps[i];
        }
    }
    return NULL;
}

/* ---- 綁定
 * 規則只有 Hub 一個主人（hub/binding.py）：連得到 Hub 時，app 的 needs 交給 Hub（remote.c 的 ew_remote_bind），它依「本機的提供者優先」選好每個 need 的能力；
 * 這裡只把答案接成 handle。連不到 Hub 時沒有答案可接：用本機能力表裡符合的（Hub 的規則下，本機的提供者本來就排第一，所以上一次綁定裡屬於本機的部分就是它們），
 * 本機沒有的能力給一個離線的 handle（佔位），app 自己決定顯示什麼；Hub 回來後 ew_remote_hub_changed 重新綁定。 */

void ew_apphost_add_local(ew_system *s, unsigned need, const ew_cap *c)
{
    if (s->nhandles >= EW_MAX_HANDLES) {
        return;
    }
    s->handles[s->nhandles].cap = (ew_cap *)c;
    s->handles[s->nhandles].online = 1;
    s->handles[s->nhandles].remote = 0;
    ++s->nhandles;
    ++s->need_count[need];
}

ew_rcap *ew_apphost_add_remote(ew_system *s, unsigned need, const char *kind)
{
    ew_rcap *rc;
    ew_cap *c;

    if (s->nhandles >= EW_MAX_HANDLES || s->nrinfo >= EW_MAX_HANDLES) {
        return NULL;
    }
    rc = &s->rinfo[s->nrinfo];
    c = &s->rcaps[s->nrinfo];
    memset(rc, 0, sizeof(*rc));
    memset(c, 0, sizeof(*c));
    snprintf(rc->kind, sizeof(rc->kind), "%s", kind);
    memcpy(rc->spec, k_empty_spec, sizeof(k_empty_spec));
    rc->spec_len = sizeof(k_empty_spec);
    c->id = rc->id;
    c->kind = rc->kind;
    c->spec = rc->spec;
    c->spec_len = rc->spec_len;
    c->def = ew_kind_find(kind);
    c->provider = EW_PROV_REMOTE;
    c->role = EW_ROLE_NONE;
    c->rid = (int)s->nrinfo;
    s->handles[s->nhandles].cap = c;
    s->handles[s->nhandles].online = 0;
    s->handles[s->nhandles].remote = 1;
    ++s->nhandles;
    ++s->nrinfo;
    ++s->need_count[need];
    return rc;
}

static int local_matches(ew_system *s, const ew_app_need *nd, const ew_cap **first)
{
    unsigned j;
    int n = 0;

    for (j = 0; j < s->nlcaps; ++j) {
        const ew_cap *c = &s->lcaps[j];
        if (strcmp(c->kind, nd->kind) == 0 && ew_where_match(c->spec, c->spec_len, nd->where, nd->where_len)) {
            if (n == 0 && first != NULL) {
                *first = c;
            }
            ++n;
        }
    }
    return n;
}

/* 這個 need 要不要問 Hub：本機沒有，或要「所有符合的」（別的節點也可能有）。只有裝置系統層才有的種類（契約的 local）本機有就不用問。 */
static int wants_hub(const ew_kind_def *d, const ew_app_need *nd, int nlocal)
{
    return nlocal == 0 || (nd->all && (d == NULL || !d->local));
}

int ew_apphost_bind(ew_system *s, const ew_app_def *def, ew_bind_mode mode, char *why, size_t why_cap)
{
    unsigned i, j;
    int ask = 0;

    s->nhandles = 0;
    s->nrinfo = 0;
    s->rbound = 0;
    if (def->nneeds > EW_MAX_NEEDS) {
        snprintf(why, why_cap, "需要的能力太多");
        return -1;
    }
    for (i = 0; i < def->nneeds; ++i) {
        s->need_local[i] = (uint8_t)local_matches(s, &def->needs[i], NULL);
        ask = ask || wants_hub(ew_kind_find(def->needs[i].kind), &def->needs[i], s->need_local[i]);
    }
    ask = ask && s->hub && s->p.sleep_ms != NULL;
    if (ask && mode == EW_BIND_WAIT) {
        const int rc = ew_remote_bind(s, def, why, why_cap);
        if (rc == 0) {
            return 0;
        }
        if (rc > 0) {
            return -1;                                      /* Hub 說池子裡沒有必要的能力：app 不啟動（why 已填） */
        }
        s->nhandles = 0;                                    /* 問不到 Hub：當作離線，下面用本機的 */
        s->nrinfo = 0;
    }
    for (i = 0; i < def->nneeds; ++i) {
        const ew_app_need *nd = &def->needs[i];
        const ew_kind_def *d = ew_kind_find(nd->kind);

        s->need_first[i] = (uint8_t)s->nhandles;
        s->need_count[i] = 0;
        for (j = 0; j < s->nlcaps && s->nhandles < EW_MAX_HANDLES; ++j) {
            const ew_cap *c = &s->lcaps[j];
            if (strcmp(c->kind, nd->kind) != 0 || !ew_where_match(c->spec, c->spec_len, nd->where, nd->where_len)) {
                continue;
            }
            ew_apphost_add_local(s, i, c);
            if (!nd->all) {
                break;
            }
        }
        if (s->need_count[i] == 0) {
            if (d != NULL && d->local) {                    /* 只有這台的系統層能提供、而它沒有：這台裝置上就是沒有 */
                if (!nd->optional) {
                    snprintf(why, why_cap, "需要「%s」（%s），這台裝置上沒有", nd->name, nd->kind);
                    return -1;
                }
            } else if (ew_apphost_add_remote(s, i, nd->kind) == NULL) {      /* 離線的佔位：app 看得到這個能力，呼叫回 offline，不是 nil */
                snprintf(why, why_cap, "需要的能力太多");
                return -1;
            }
        }
    }
    if (ask && mode == EW_BIND_LATER) {
        ew_remote_bind_later(s, def);
    }
    return 0;
}

/* ---- init 訊息 */

static void put_cap(ncbor_w *w, ew_system *s, unsigned hi)
{
    const ew_cap *c = s->handles[hi].cap;

    /* 向 Hub 借的能力在 Hub 沒連上時一開始就是離線：app 的 main 一跑就看得到，不是等後來的 lost */
    ew_msg_put_cap(w, hi + 1u, s->handles[hi].online, c->provider == EW_PROV_REMOTE ? s->rinfo[c->rid].node : (s->node->cfg.name != NULL ? s->node->cfg.name : ""), c->id, c->kind, c->spec, c->spec_len, c->def);
}

size_t ew_apphost_init_msg(ew_system *s, const ew_app_def *def, const char *notice)
{
    ncbor_w w;
    unsigned i, k;
    size_t slen;
    uint8_t *cur = s->outbuf, *spare = s->argbuf;          /* 兩個緩衝輪流當來源與目的（argbuf 只有 4 KB，設定很小） */
    const uint8_t *sbytes;
    const int deep_link = s->open_arg[0] != '\0' && strcmp(def->id, "settings") == 0;

    slen = ew_settings_effective(s, def, cur, EW_OUT_MAX);   /* 宣告的預設疊上使用者改過的值（預設值＝app.toml 寫的） */
    if (slen == 0) {
        return 0;
    }
    if (notice != NULL && notice[0] != '\0') {
        uint8_t *t;
        if (ew_cbor_map_set_text(cur, slen, "notice", notice, spare, 4096, &slen) != 0) {
            return 0;
        }
        t = cur;
        cur = spare;
        spare = t;
    }
    if (deep_link) {                                        /* 設定 app 直接停在某個 App 的設定頁（只用一次） */
        uint8_t *t;
        if (ew_cbor_map_set_text(cur, slen, "open", s->open_arg, spare, 4096, &slen) != 0) {
            return 0;
        }
        t = cur;
        cur = spare;
        spare = t;
        s->open_arg[0] = '\0';
        if (s->open_op[0] != '\0') {
            if (ew_cbor_map_set_text(cur, slen, "op", s->open_op, spare, 4096, &slen) != 0) {
                return 0;
            }
            t = cur;
            cur = spare;
            spare = t;
            s->open_op[0] = '\0';
        }
    }
    if (strcmp(def->id, "ask") == 0 && s->ask_app[0] != '\0') {      /* 詢問頁：哪個 app、問哪一類權限（只用一次） */
        char arg[96];
        uint8_t *t;
        int cls, first = 1, pos;
        pos = snprintf(arg, sizeof(arg), "%s:", s->ask_app);       /* the classes of this question, comma separated: net,control,... */
        for (cls = 0; cls < EW_PERM_COUNT; ++cls) {
            if ((s->ask_perms >> cls) & 1u) {
                pos += snprintf(arg + pos, sizeof(arg) - (size_t)pos, "%s%s", first ? "" : ",", ew_perm_name(cls));
                first = 0;
            }
        }
        if (ew_cbor_map_set_text(cur, slen, "ask", arg, spare, 4096, &slen) != 0) {
            return 0;
        }
        t = cur;
        cur = spare;
        spare = t;
        s->ask_app[0] = '\0';
    }
    if (s->home_panel != 0 && strcmp(def->id, s->p.home_id != NULL ? s->p.home_id : "home") == 0) {   /* 首頁要停在通知或 App 那一片（只用一次） */
        uint8_t *t;
        if (ew_cbor_map_set_text(cur, slen, "panel", s->home_panel == 2 ? "apps" : "notify", spare, 4096, &slen) != 0) {
            return 0;
        }
        t = cur;
        cur = spare;
        spare = t;
        s->home_panel = 0;
    }
    if (!s->launch_pass && ew_recent_place(s, def->id)[0] != '\0') {      /* where the app said it was when it was put aside (sys.app.place) */
        uint8_t *t;
        if (ew_cbor_map_set_text(cur, slen, "place", ew_recent_place(s, def->id), spare, 4096, &slen) != 0) {
            return 0;
        }
        t = cur;
        cur = spare;
        spare = t;
    }
    sbytes = cur;
    if (s->launch_pass) {                    /* 小工具的快照更新：app 從 weave.settings.pass 看得出來（只發布快照、不畫整頁） */
        size_t plen = 0;
        if (ew_cbor_map_set_text(cur, slen, "pass", "1", spare, 4096, &plen) != 0) {
            return 0;
        }
        sbytes = spare;
        slen = plen;
    }
    ncbor_w_init(&w, s->msgbuf, EW_MSG_MAX);
    ncbor_w_map(&w, 7);
    ncbor_w_text(&w, "op");
    ncbor_w_text(&w, "init");
    ncbor_w_text(&w, "app");
    ncbor_w_text(&w, def->id);
    ncbor_w_text(&w, "needs");
    ncbor_w_map(&w, def->nneeds);
    for (i = 0; i < def->nneeds; ++i) {
        ew_msg_put_need(&w, &def->needs[i], s->need_count[i]);
        for (k = 0; k < s->need_count[i]; ++k) {
            put_cap(&w, s, (unsigned)s->need_first[i] + k);
        }
    }
    ew_msg_put_metrics(&w);
    ncbor_w_text(&w, "settings");
    ncbor_w_raw(&w, sbytes, slen);
    ncbor_w_text(&w, "store");
    (void)ew_store_put_init(s, &w);
    ncbor_w_text(&w, "store_limit");
    ncbor_w_uint(&w, EW_STORE_MAX);
    return w.overflow ? 0 : w.len;
}

/* ---- app → 系統 */

void ew_apphost_drop_pending(ew_system *s)
{
    unsigned i;
    for (i = 0; i < s->npend; ++i) {
        ew_free(s, s->pend[i].args);
        s->pend[i].args = NULL;
    }
    s->npend = 0;
}

void ew_apphost_reset_app(ew_system *s)
{
    ew_remote_unbind(s);                    /* Hub 那邊的綁定與訂閱、在路上的遠端呼叫（要在 handle 與訂閱清掉之前） */
    ew_apphost_drop_pending(s);
    ew_net_drop(s);                         /* 排著的網路請求跟著 app 一起丟掉 */
    s->keep_on = 0;                         /* 保持清醒的要求只在 app 在前景時有效 */
    s->nsubs = 0;
    s->nhandles = 0;
    s->fail[0] = '\0';
    s->lastshow_len = 0;
    s->pic_done = 0;
    s->page[0] = '\0';                       /* the page name and the launch arguments belong to this run of the app */
    s->launch_len = 0;
    ew_softkeys_clear(s);                   /* 軟鍵的標籤跟著 app：換前景就沒了（新 app 自己再設） */
    ew_pivot_init(&s->pivot);
    s->pivot_swallow = 0;
}

static void set_fail(ew_system *s, const char *msg, size_t len)
{
    if (s->fail[0] != '\0') {
        return;                             /* 只留第一個錯 */
    }
    if (len >= sizeof(s->fail)) {
        len = sizeof(s->fail) - 1u;
    }
    memcpy(s->fail, msg, len);
    s->fail[len] = '\0';
    if (s->fail[0] == '\0') {
        snprintf(s->fail, sizeof(s->fail), "未知的錯誤");
    }
}

int ew_apphost_send(void *ctx, const uint8_t *cbor, size_t n)
{
    ew_system *s = (ew_system *)ctx;
    ew_app_msg m;

    if (ew_msg_parse(cbor, n, &m) != 0) {
        return -1;
    }
    if (strcmp(m.op, "log") == 0) {
        ew_logf(s, "app %s: %.*s", s->fg_def != NULL ? s->fg_def->id : "?", (int)(m.msg_len > 120 ? 120 : m.msg_len), m.msg);
    } else if (strcmp(m.op, "error") == 0) {
        set_fail(s, m.msg, m.msg_len);
    } else if (strcmp(m.op, "subscribe") == 0) {
        if (m.handle >= 1 && (uint64_t)m.handle <= s->nhandles && s->nsubs < EW_MAX_SUBS) {
            ew_sub *sb = &s->subs[s->nsubs++];
            sb->handle = (int)m.handle;
            snprintf(sb->name, sizeof(sb->name), "%s", m.name);
            if (strcmp(s->handles[m.handle - 1].cap->kind, "sense.battery") == 0) {
                s->sample_req = 1;
            }
            if (s->handles[m.handle - 1].remote) {
                ew_remote_subscribe(s, (unsigned)m.handle - 1u, m.name);        /* 別的節點或 Hub 的數據點：向 Hub 訂閱 */
            }
        }
    } else if (strcmp(m.op, "call") == 0) {
        if (s->npend >= EW_MAX_PENDING) {
            set_fail(s, "同時等待的呼叫太多", strlen("同時等待的呼叫太多"));
        } else {
            ew_pending *p = &s->pend[s->npend];
            uint8_t *copy = m.args_len > 0 ? (uint8_t *)ew_alloc(s, m.args_len) : NULL;
            if (m.args_len > 0 && copy == NULL) {
                set_fail(s, "記憶體不足", strlen("記憶體不足"));
                return 0;
            }
            if (copy != NULL) {
                memcpy(copy, m.args, m.args_len);
            }
            p->id = m.id;
            p->handle = (int)m.handle;
            snprintf(p->method, sizeof(p->method), "%s", m.method);
            p->args = copy;
            p->args_len = m.args_len;
            ++s->npend;
        }
    } else if (strcmp(m.op, "store_set") == 0) {
        ew_store_set(s, m.key, m.key_len, m.value, m.value_len, m.value == NULL || (m.value_len == 1 && m.value[0] == 0xf6));   /* nil＝刪掉這個鍵 */
    }
    return 0;
}

/* ---- 呼叫的執行與回覆 */

static void send_msg(ew_system *s, size_t len)
{
    if (s->rt != NULL && len > 0) {
        (void)rt_deliver(s->rt, s->msgbuf, len);
    }
}

static void reply_result(ew_system *s, int64_t id, size_t rlen)
{
    size_t n = ew_msg_reply(s->msgbuf, EW_MSG_MAX, id, s->outbuf, rlen, NULL);

    if (s->reply_mark != 0u) {
        size_t with_mark = ew_msg_add_uint(s->msgbuf, n, EW_MSG_MAX, "mark", s->reply_mark);

        if (with_mark != 0u) {
            n = with_mark;
        }   /* 放不下就照常送、不帶 mark（ui 不記這一張）：絕不能因為加一欄而把整筆回覆丟掉 */
        s->reply_mark = 0u;
    }
    send_msg(s, n);
}

static void reply_error(ew_system *s, int64_t id, const char *error)
{
    send_msg(s, ew_msg_reply(s->msgbuf, EW_MSG_MAX, id, NULL, 0, error));
}

void ew_apphost_reply_error(ew_system *s, int64_t id, const char *error)
{
    reply_error(s, id, error);
}

void ew_apphost_reply(ew_system *s, int64_t id, size_t rlen)
{
    if (rlen == 0 || rlen == EW_DEFERRED) {
        reply_error(s, id, "result_too_large");
        return;
    }
    reply_result(s, id, rlen);
}

static int method_allowed(const ew_cap *c, const char *method)
{
    unsigned i;
    for (i = 0; i < c->nmethods; ++i) {
        if (strcmp(c->methods[i], method) == 0) {
            return 1;
        }
    }
    return 0;
}

/* 前景 show 的紀錄：記下最後一次 show 的 args（還沒附加外框的原樣；Lua 的字串已轉成 text）：設定頁「清除殘影」與整分鐘重畫外框都拿它再畫一次 */
static void remember_show(ew_system *s, const uint8_t *args, size_t n)
{
    if (s->lastshow == NULL) {
        s->lastshow = (uint8_t *)ew_alloc(s, EW_ARG_MAX);
    }
    if (s->lastshow != NULL && n <= EW_ARG_MAX) {
        memcpy(s->lastshow, args, n);
        s->lastshow_len = n;
    }
}

static int do_call(ew_system *s, ew_pending *c)
{
    ew_handle *h;
    const ew_cap *cap;
    size_t rlen = 0;
    char err[96];

    if (c->handle < 1 || (unsigned)c->handle > s->nhandles) {
        reply_error(s, c->id, "no_such_handle");
        return 0;
    }
    h = &s->handles[c->handle - 1];
    cap = h->cap;
    if (!h->online) {
        snprintf(err, sizeof(err), "offline: %s 現在不在能力池裡（主機沒有連上）", cap->kind);
        reply_error(s, c->id, err);
        return 0;
    }
    switch (cap->provider) {
    case EW_PROV_NODE: {
        size_t alen = 0;
        static const uint8_t empty_map[] = {0xa0};
        if (!method_allowed(cap, c->method)) {
            rlen = ew_result_not_supported(s, cap->kind, c->method);
            break;
        }
#if EW_CAP_SYS_DEBUG
        if (strcmp(cap->kind, "sys.debug") == 0 && strcmp(c->method, "status") != 0 && !ew_caller_is_system(s)) {
            /* 開關除錯模式是人在裝置上做的事（設定頁）：一個 app 不能替他開，開了 USB 線上的電腦就能控制這台 */
            reply_error(s, c->id, "denied: sys.debug: 只有設定頁可以開關除錯模式");
            return 0;
        }
#endif
        if (c->args_len == 0) {
            memcpy(s->argbuf, empty_map, 1);
            alen = 1;
        } else if (ew_cbor_text_fix(c->args, c->args_len, s->argbuf, EW_ARG_MAX, &alen) != 0) {
            reply_error(s, c->id, "bad_args: cannot encode the arguments");
            return 0;
        }
        if (ew_overlay_is_open(s) && strcmp(cap->kind, "display.scene") == 0 && strcmp(c->method, "show") == 0) {
            reply_error(s, c->id, "not_supported: display.scene.show: an overlay draws with sys.overlay.show");
            return 0;
        }
        if (s->pass_run && strcmp(cap->kind, "display.scene") == 0 && strcmp(c->method, "show") == 0) {
            reply_error(s, c->id, "not_supported: display.scene.show: a widget pass only publishes (weave.settings.pass)");
            return 0;
        }
        {
            const int is_show = strcmp(cap->kind, "display.scene") == 0 && strcmp(c->method, "show") == 0;
            const uint8_t *out_args = s->argbuf;
            size_t out_len = alen;
            if (is_show) {                  /* what the system adds (chrome, the clock block of the lock screen) and the refresh hint: scene_compose.c */
                const size_t clen = ew_scene_compose(s, s->argbuf, alen, NULL, s->msgbuf, EW_MSG_MAX);
                if (clen > 0 && clen <= EW_ARG_MAX) {
                    out_args = s->msgbuf;
                    out_len = clen;
                }
                node_show_mark(s->node, ++s->marks);
            }
            if (is_show && ew_scene_element_count(out_args, out_len) > (int)ew_scene_fg_max(s)) {
                /* the node takes more than the app-visible limit (the room the board keeps for an overlay): the foreground is held to the limit here, in the words the node uses */
                rlen = ew_result_error(s, "element #-1: too_many_elements");
            } else if (node_local_call(s->node, cap->id, c->method, out_args, out_len, s->outbuf, EW_OUT_MAX, &rlen) != 0) {
                reply_error(s, c->id, "local_call_failed");
                return 0;
            }
        }
        if (strcmp(cap->kind, "display.scene") == 0 && strcmp(c->method, "show") == 0) {
            const uint8_t *ok;
            size_t okn;
            if (ew_cbor_map_find(s->outbuf, rlen, "ok", &ok, &okn) == 0 && okn == 1 && ok[0] == 0xf5) {
                remember_show(s, s->argbuf, alen);
                ++s->shown_gen;
                s->pic_no = s->reply_mark = s->marks;
            }
        }
        break;
    }
    case EW_PROV_RASTER:
        rlen = ew_prov_raster(s, c->method, c->args, c->args_len);
        break;
    case EW_PROV_APPS:
        rlen = ew_prov_apps(s, c->method, c->args, c->args_len);
        break;
    case EW_PROV_STATUS:
        rlen = ew_prov_status(s, c->method, c->args, c->args_len);
        break;
    case EW_PROV_WIDGET:
        rlen = ew_prov_widget(s, c->method, c->args, c->args_len);
        break;
    case EW_PROV_NOTIFY:
        rlen = ew_prov_notify(s, c->method, c->args, c->args_len);
        break;
    case EW_PROV_SOFTKEYS:
        rlen = ew_prov_softkeys(s, c->method, c->args, c->args_len);
        break;
    case EW_PROV_CHROME:
        rlen = ew_prov_chrome(s, c->method, c->args, c->args_len);
        break;
    case EW_PROV_APP:
        rlen = ew_prov_app(s, c->method, c->args, c->args_len);
        break;
    case EW_PROV_HAPTIC:
        rlen = ew_prov_haptic(s, c->method, c->args, c->args_len);
        break;
#if EW_CAP_SYS_OVERLAY
    case EW_PROV_OVERLAY:
        rlen = ew_prov_overlay(s, c->method, c->args, c->args_len);
        break;
#endif
#if EW_CAP_SYS_INSPECT
    case EW_PROV_INSPECT:
        rlen = ew_prov_inspect(s, c->method, c->args, c->args_len);
        break;
#endif
#if EW_CAP_SYS_CAPTURE
    case EW_PROV_CAPTURE:
        rlen = ew_prov_capture(s, c->method, c->args, c->args_len);
        break;
#endif
#if EW_CAP_SENSE_MOTION
    case EW_PROV_MOTION:
        rlen = ew_prov_motion(s, c->method, c->args, c->args_len);
        break;
#endif
#if EW_CAP_AUDIO_MIC
    case EW_PROV_MIC:
        rlen = ew_prov_mic(s, c->method, c->args, c->args_len);
        break;
#endif
#if EW_CAP_AUDIO_SPEAKER
    case EW_PROV_SPEAKER:
        rlen = ew_prov_speaker(s, c->method, c->args, c->args_len);
        break;
#endif
#if EW_CAP_CAMERA_STILL
    case EW_PROV_CAMERA:
        rlen = ew_prov_camera(s, c->method, c->args, c->args_len);
        break;
#endif
    case EW_PROV_UPDATE:
        rlen = ew_prov_update(s, c->method, c->args, c->args_len);
        break;
    case EW_PROV_NET:
        rlen = ew_prov_net(s, cap, c->method, c->id, c->args, c->args_len);
        if (c->args != NULL && strcmp(cap->kind, "net.wifi") == 0) {
            memset(c->args, 0, c->args_len);        /* a join's arguments carry the password: this buffer is freed by the pump, after it was wiped */
        }
        if (rlen == EW_DEFERRED) {          /* 排進同步窗口，回覆晚一點才送（ew_net_run） */
            return 0;
        }
        break;
    case EW_PROV_SETTINGS:
        if (!method_allowed(cap, c->method)) {
            rlen = ew_result_not_supported(s, cap->kind, c->method);
        } else {
            rlen = ew_prov_settings(s, c->method, c->args, c->args_len);
        }
        break;
    default:                                /* 遠端（向 Hub 借的）：回覆晚一點才有（ew_remote_drain），和 net.http 一樣 */
        if (ew_remote_call(s, c, cap, err, sizeof(err)) != 0) {
            reply_error(s, c->id, err);
        }
        return 0;
    }
    if (rlen == 0) {
        reply_error(s, c->id, "result_too_large");
        return 0;
    }
    reply_result(s, c->id, rlen);
    return 0;
}

int ew_apphost_pump(ew_system *s)
{
    unsigned guard;
    const int usb = ew_usb_set_calling(s, 0);       /* what waits here was asked by the app: it runs with the rights of the app, also while a call over USB (launch) is what gave the app its turn */

    for (guard = 0; guard < PUMP_MAX; ++guard) {
        ew_pending c;
        unsigned i;
        if (s->npend == 0 || s->fail[0] != '\0' || s->rt == NULL || s->home_posted != s->home_taken) {
            break;
        }
        c = s->pend[0];
        for (i = 1; i < s->npend; ++i) {
            s->pend[i - 1] = s->pend[i];
        }
        --s->npend;
        (void)do_call(s, &c);
        ew_free(s, c.args);
        if (s->pending_launch[0] != '\0') {
            break;                          /* launch／stop 要換前景：剩下的呼叫跟著舊 app 一起丟掉 */
        }
    }
    if (guard >= PUMP_MAX && s->fail[0] == '\0') {
        snprintf(s->fail, sizeof(s->fail), "app 一直發出呼叫，系統停掉它");
    }
    (void)ew_usb_set_calling(s, usb);
    return 0;
}

/* ---- 系統 → app 的資料與連線狀態 */

static void deliver(ew_system *s, const ew_cap *cap, const char *name, const uint8_t *cbor, size_t len, const uint32_t *seen)
{
    unsigned i;

    for (i = 0; i < s->nsubs && s->rt != NULL; ++i) {
        const ew_sub *sb = &s->subs[i];
        if (s->handles[sb->handle - 1].cap != cap || strcmp(sb->name, name) != 0) {
            continue;
        }
        {
            size_t n = ew_msg_data(s->msgbuf, EW_MSG_MAX, sb->handle, name, cbor, len);

            if (seen != NULL) {
                size_t with_seen = ew_msg_add_uint(s->msgbuf, n, EW_MSG_MAX, "seen", *seen);

                if (with_seen != 0u) {
                    n = with_seen;
                }   /* 放不下就照常送、不帶 seen（退回照舊不判斷）：絕不能因為加一欄而把整筆觸控丟掉 */
            }
            send_msg(s, n);
        }
        if (s->fail[0] != '\0') {
            break;
        }
    }
}

void ew_apphost_deliver_data(ew_system *s, const ew_cap *cap, const char *name, const uint8_t *cbor, size_t len)
{
    deliver(s, cap, name, cbor, len, NULL);
}

/* A touch: the message also says which picture the finger saw when it came down (the runtime's own field, the app does not see it: weave.ui uses it) */
void ew_apphost_deliver_touch(ew_system *s, const ew_cap *cap, const char *name, const uint8_t *cbor, size_t len)
{
    deliver(s, cap, name, cbor, len, s->press.known ? &s->press.seen : NULL);
}

/* 啟動時 Hub 不在：向 Hub 借的能力一開始就是離線（weave.lua 預設在線，所以補一個 lost） */
void ew_apphost_announce_offline(ew_system *s)
{
    unsigned i;

    for (i = 0; i < s->nhandles && s->rt != NULL; ++i) {
        ncbor_w w;
        if (!s->handles[i].remote || s->handles[i].online) {
            continue;
        }
        ncbor_w_init(&w, s->msgbuf, EW_MSG_MAX);
        ncbor_w_map(&w, 2);
        ncbor_w_text(&w, "op");
        ncbor_w_text(&w, "lost");
        ncbor_w_text(&w, "handle");
        ncbor_w_uint(&w, i + 1u);
        send_msg(s, w.len);
    }
}

int ew_apphost_subscribed(const ew_system *s, const char *kind)
{
    unsigned i;
    for (i = 0; i < s->nsubs; ++i) {
        if (strcmp(s->handles[s->subs[i].handle - 1].cap->kind, kind) == 0) {
            return 1;
        }
    }
    return 0;
}

int ew_apphost_subscribed_data(const ew_system *s, const char *kind, const char *name)
{
    unsigned i;
    for (i = 0; i < s->nsubs; ++i) {
        if (strcmp(s->handles[s->subs[i].handle - 1].cap->kind, kind) == 0 && strcmp(s->subs[i].name, name) == 0) {
            return 1;
        }
    }
    return 0;
}

/* The last scene of the foreground app (as the app sent it, nothing added) composed again and shown: a new minute (the status bar, the clock block of the lock screen), the unread count or the
 * connection changed (chrome.c), the settings button "clear afterimage" (refresh = "full"). Nothing happens when the foreground is not an app or the app has not drawn yet. */
int ew_present_last_ex(ew_system *s, const char *refresh, char *err, size_t err_cap)
{
    const ew_cap *screen = NULL;
    const uint8_t *src = s->lastshow;
    size_t alen = s->lastshow_len, rlen = 0, clen;
    unsigned i;
    const uint8_t *okv;
    size_t okn;

    if (err != NULL && err_cap > 0) {
        err[0] = '\0';
    }
    if (s->fg_kind != EW_FG_APP || s->lastshow == NULL || s->lastshow_len == 0) {
        return -1;
    }
    for (i = 0; i < s->nlcaps; ++i) {
        if (strcmp(s->lcaps[i].kind, "display.scene") == 0) {
            screen = &s->lcaps[i];
            break;
        }
    }
    if (screen == NULL) {
        return -1;
    }
    clen = ew_scene_compose(s, src, alen, refresh, s->msgbuf, EW_MSG_MAX);
    if (clen > 0 && clen <= EW_ARG_MAX) {
        src = s->msgbuf;
        alen = clen;
    }
#if EW_CAP_SYS_OVERLAY
    node_show_mark(s->node, s->ovl.open ? s->ovl.mark : s->pic_no);
#else
    node_show_mark(s->node, s->pic_no);
#endif
    if (node_local_call(s->node, screen->id, "show", src, alen, s->outbuf, EW_OUT_MAX, &rlen) != 0) {
        return 0;
    }
    if (refresh != NULL && strcmp(refresh, "full") == 0) {
        ++s->full_refreshes;
    }
    if (ew_cbor_map_find(s->outbuf, rlen, "ok", &okv, &okn) == 0 && okn == 1 && okv[0] == 0xf5) {
        return 1;
    }
    if (err != NULL && err_cap > 0) {                  /* the node's reason, as text */
        const uint8_t *ev;
        size_t en;
        ncbor_r r;
        const char *txt;
        size_t tl;

        if (ew_cbor_map_find(s->outbuf, rlen, "error", &ev, &en) == 0) {
            ncbor_r_init(&r, ev, en);
            if (ew_r_str(&r, &txt, &tl) == 0) {
                snprintf(err, err_cap, "%.*s", (int)tl, txt);
            }
        }
    }
    return 0;
}

void ew_present_last(ew_system *s, const char *refresh)
{
    (void)ew_present_last_ex(s, refresh, NULL, 0);
}
