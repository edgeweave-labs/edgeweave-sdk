/* net.status（連線種類、上線與否、最後同步）與 net.http（app 的網路請求）。
 *
 * 規則：app 不控制無線電。它只用 net.http 提出請求；請求先排進系統的佇列，等「同步窗口」才一起送（電源設計文件的 T1：
 * 無線電一次開起來、把排著的東西都送完、再關）。窗口怎麼開是系統的政策（window_open）：使用中（沒鎖）的裝置，無線電是開著的，前景 app 有排著的請求就開；
 * 鎖著的裝置沒有前景 app 會發請求，它的同步窗口是電源迴圈的事（同步頻率設定，power_policy.c 的 ew_power_sync_due 是「何時該同步」唯一算的地方），這裡不重算。請求在 ui task 裡阻塞地送（plat.http），一次一個；
 * HOME 鍵會讓進行中的請求盡快放棄。每個窗口結束發 net.status 的 synced 資料點。
 *
 * 呼叫是非同步的：net.http.request 在 Lua 裡讓出（協程），請求送完才有回覆；這段時間 app 的其他回呼（按鍵、計時器）照常跑。換前景時排著的請求丟掉。
 * 權限：要有「連網路」權限（perm.c）；先問我時第一次呼叫回 ask 並排好詢問頁。
 *
 * net.wifi（在裝置上選 Wi-Fi）也在這裡：只有系統 app 能用。已知網路清單與無線電是平台的（plat.wifi），這裡只做三件事：檢查參數、把慢的事（掃描、加入）排成一件、
 * 把結果整理成契約的樣子（掃描：同名合併、標出已知與目前連著的；加入：結果代碼）。密碼只在 join 的 args 裡：進來就複製一份、原件馬上歸零，用完複本歸零再釋放；
 * 不寫 log，不放進任何回覆。 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"
#include "net_route.h"

#define URL_MAX 512u

/* 現在從哪條網路出去（net.status 的 link）：哪一條「現在是起來的」；順序在 ew_net_pick（net_route.c，唯一的一處）。 */
int ew_net_link(ew_system *s)
{
    return ew_net_pick(s->wifi != 0, s->cell_up != 0, s->borrow_up != 0);
}

/* 下一個 net.http 請求走哪一條：哪一條「送得了」。順序同一個函式；借網路在這一刻還沒起來也算送得了（連到主機的線是 borrow 的 open 帶起來的），只要這台能借。 */
static int net_route(const ew_system *s)
{
    return ew_net_pick(s->wifi != 0, s->cell_up != 0, s->p.borrow != NULL);
}

static int net_has_provider(const ew_system *s)
{
    return s->p.http != NULL || s->p.borrow != NULL;
}

/* 狀態列的 Wi-Fi 圖示：事實（有沒有 IP、訊號強度、電源政策是不是刻意關著）都是平台的，這裡只留系統層讀到的那一份（和 4G、借網路同一個快取），規則在 wifi_level.c。
 * 訊號等級要留上一次的答案（遲滯）：強度在門檻附近抖動時等級不變、狀態列不重畫；Wi-Fi 沒有 IP 時清掉，下一次連線用單純的門檻重新開始。 */
void ew_net_note_status(ew_system *s, const ew_status *st)
{
    s->wifi_asleep = st->wifi_asleep != 0;
    s->wifi_level = s->wifi ? (uint8_t)ew_wifi_level_next(s->p.shell != NULL ? &s->p.shell->wifi : NULL, s->wifi_level, st->wifi_rssi) : (uint8_t)EW_WIFI_LEVEL_NONE;
}

int ew_net_wifi_icon(ew_system *s)
{
    return ew_wifi_icon(s->wifi != 0, s->borrow_up, s->wifi_asleep, s->wifi_level);
}

static const char *link_name(int l)
{
    return l == EW_LINK_WIFI ? "wifi" : (l == EW_LINK_CELLULAR ? "cellular" : (l == EW_LINK_BORROW ? "borrow" : "none"));
}

static const char *const k_cell_names[] = {"absent", "idle", "no_sim", "searching", "denied", "roaming_off", "up"};     /* CellState (the contract), the order of EW_CELLST_* */

static const char *cell_name(const ew_system *s)
{
    return k_cell_names[s->cell_state < sizeof(k_cell_names) / sizeof(k_cell_names[0]) ? s->cell_state : 0];
}

size_t ew_net_state_put(ew_system *s, ncbor_w *w)
{
    const int link = ew_net_link(s);

    ncbor_w_map(w, s->p.cellular != NULL ? 4 : 3);
    ncbor_w_text(w, "link");
    ncbor_w_text(w, link_name(link));
    ncbor_w_text(w, "online");
    ncbor_w_bool(w, link != EW_LINK_NONE);
    ncbor_w_text(w, "hub");
    ncbor_w_bool(w, s->hub != 0);
    if (s->p.cellular != NULL) {                     /* the 4G module's state is part of what the `changed` event carries: a refusal is a change the settings page shows */
        ncbor_w_text(w, "cell");
        ncbor_w_text(w, cell_name(s));
    }
    return w->len;
}

void ew_net_post_changed(ew_system *s)
{
    ew_ev e;

    memset(&e, 0, sizeof(e));
    e.type = EW_EV_NET;
    e.t = s->p.now_ms(s->p.ctx);
    ew_push_event(s, &e);
}

static void wifiop_clear(ew_system *s)
{
    if (s->wifiop.args != NULL) {
        memset(s->wifiop.args, 0, s->wifiop.args_len);      /* the arguments of a join carry the password */
        ew_free(s, s->wifiop.args);
    }
    memset(&s->wifiop, 0, sizeof(s->wifiop));
}

void ew_net_drop(ew_system *s)
{
    unsigned i;
    for (i = 0; i < s->nhttpq; ++i) {
        ew_free(s, s->httpq[i].args);
        s->httpq[i].args = NULL;
    }
    s->nhttpq = 0;
    wifiop_clear(s);                                         /* a scan or a join nobody is waiting for any more */
}

/* ---- 請求的解析與檢查 */

typedef struct {
    const char *method;
    size_t method_len;
    const char *url;
    size_t url_len;
    const char *headers;
    size_t headers_len;
    const uint8_t *body;
    size_t body_len;
    int64_t timeout_s;
    int64_t max_bytes;
} hreq;

static int read_opt_int(ncbor_r *r, int64_t *out)
{
    if (ncbor_r_int(r, out) != 0) {
        r->err = 0;
        return ncbor_r_skip(r);                      /* nil 或別的型別：當沒給 */
    }
    return 0;
}

/* 回 NULL＝解析好了；否則是 bad_args 的說明 */
static const char *parse_req(const uint8_t *args, size_t n, int is_get, hreq *q)
{
    ncbor_r r;
    uint64_t pairs, i;

    memset(q, 0, sizeof(*q));
    q->timeout_s = EW_HTTP_TIMEOUT_DEFAULT_S;
    q->max_bytes = EW_HTTP_RESP_DEFAULT;
    if (is_get) {
        q->method = "GET";
        q->method_len = 3;
    }
    ncbor_r_init(&r, args, n);
    if (n == 0 || ncbor_r_map(&r, &pairs) != 0) {
        return "bad_args: need a map";
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ew_r_str(&r, &k, &kl) != 0) {
            return "bad_args";
        }
        if (kl == 6 && memcmp(k, "method", 6) == 0 && !is_get) {
            if (ew_r_str(&r, &q->method, &q->method_len) != 0) {
                return "bad_args: method must be text";
            }
        } else if (kl == 3 && memcmp(k, "url", 3) == 0) {
            if (ew_r_str(&r, &q->url, &q->url_len) != 0) {
                return "bad_args: url must be text";
            }
        } else if (kl == 7 && memcmp(k, "headers", 7) == 0) {
            if (ew_r_str(&r, &q->headers, &q->headers_len) != 0) {
                r.err = 0;
                if (ncbor_r_skip(&r) != 0) {
                    return "bad_args: headers";
                }
            }
        } else if (kl == 4 && memcmp(k, "body", 4) == 0) {
            if (ew_r_str(&r, (const char **)&q->body, &q->body_len) != 0) {
                r.err = 0;
                if (ncbor_r_skip(&r) != 0) {
                    return "bad_args: body";
                }
            }
        } else if (kl == 9 && memcmp(k, "timeout_s", 9) == 0) {
            if (read_opt_int(&r, &q->timeout_s) != 0) {
                return "bad_args: timeout_s";
            }
        } else if (kl == 9 && memcmp(k, "max_bytes", 9) == 0) {
            if (read_opt_int(&r, &q->max_bytes) != 0) {
                return "bad_args: max_bytes";
            }
        } else if (ncbor_r_skip(&r) != 0) {
            return "bad_args";
        }
    }
    return NULL;
}

static int is_method(const hreq *q)
{
    static const char *const ok[] = {"GET", "POST", "PUT", "PATCH", "DELETE", "HEAD"};
    unsigned i;
    for (i = 0; i < sizeof(ok) / sizeof(ok[0]); ++i) {
        if (strlen(ok[i]) == q->method_len && memcmp(ok[i], q->method, q->method_len) == 0) {
            return 1;
        }
    }
    return 0;
}

static const char *check_req(const hreq *q)
{
    if (q->method == NULL || !is_method(q)) {
        return "bad_args: method must be GET, POST, PUT, PATCH, DELETE or HEAD";
    }
    if (q->url == NULL || q->url_len == 0 || q->url_len > URL_MAX) {
        return "bad_args: url is missing or longer than 512 bytes";
    }
    if (!((q->url_len > 7 && memcmp(q->url, "http://", 7) == 0) || (q->url_len > 8 && memcmp(q->url, "https://", 8) == 0))) {
        return "bad_args: url must start with http:// or https://";
    }
    if (memchr(q->url, '\0', q->url_len) != NULL || memchr(q->url, '\n', q->url_len) != NULL || memchr(q->url, ' ', q->url_len) != NULL) {
        return "bad_args: url has a space or a control character";
    }
    if (q->headers_len > EW_HTTP_HEADERS_MAX) {
        return "too_large: headers are longer than 1024 bytes";
    }
    if (q->body_len > EW_HTTP_BODY_MAX) {
        return "too_large: body is longer than 8192 bytes";
    }
    if (q->timeout_s < 1 || q->timeout_s > (int64_t)EW_HTTP_TIMEOUT_MAX_S) {
        return "bad_args: timeout_s must be 1 to 30";
    }
    if (q->max_bytes < 1 || q->max_bytes > (int64_t)EW_HTTP_RESP_MAX) {
        return "bad_args: max_bytes must be 1 to 32768";
    }
    return NULL;
}

/* ---- 能力 */

static size_t status_get(ew_system *s)
{
    ncbor_w w;
    const int link = ew_net_link(s);

    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, (s->p.borrow != NULL ? 5 : 4) + (s->p.cellular != NULL ? 2 : 0) + (link == EW_LINK_CELLULAR ? 2 : 0));
    ncbor_w_text(&w, "link");
    ncbor_w_text(&w, link_name(link));
    ncbor_w_text(&w, "online");
    ncbor_w_bool(&w, link != EW_LINK_NONE);
    ncbor_w_text(&w, "hub");
    ncbor_w_bool(&w, s->hub != 0);
    ncbor_w_text(&w, "last_sync");
    ncbor_w_int(&w, s->last_sync);
    if (s->p.cellular != NULL) {                     /* only a device with a 4G module: the module's state and the owner's setting (the settings page keeps neither: it reads them here) */
        ncbor_w_text(&w, "cell");
        ncbor_w_text(&w, cell_name(s));
        ncbor_w_text(&w, "roaming_on");
        ncbor_w_bool(&w, s->p.cellular->roaming_get(s->p.cellular->ctx) != 0);
    }
    if (link == EW_LINK_CELLULAR) {                  /* only while 4G is the way out: whether it is a roaming network (it may cost money) and the operator's name (empty when the module did not say) */
        ncbor_w_text(&w, "roaming");
        ncbor_w_bool(&w, s->cell_roaming != 0);
        ncbor_w_text(&w, "carrier");
        ncbor_w_text(&w, s->cell_carrier);
    }
    if (s->p.borrow != NULL) {                       /* 只有能借主機網路的裝置才有這個欄位；狀態從系統層已有的兩個事實來：借網路的線起來了、有沒有配過對（平台的 bond） */
        ncbor_w_text(&w, "borrow");
        ncbor_w_text(&w, link == EW_LINK_BORROW ? "using" : (s->borrow_fault ? "unavailable" : (s->borrow_paired ? "ready" : "unpaired")));
    }
    return w.len;
}

/* ---- net.wifi */

typedef struct {
    const char *ssid;
    size_t ssid_len;
    const char *password;
    size_t password_len;
    int hidden;
    int has_password;
} wjoin;

/* NULL＝解析好了；否則是 bad_args 的說明（說明裡不放密碼） */
static const char *parse_join(const uint8_t *args, size_t n, wjoin *j)
{
    ncbor_r r;
    uint64_t pairs, i;

    memset(j, 0, sizeof(*j));
    ncbor_r_init(&r, args, n);
    if (n == 0 || ncbor_r_map(&r, &pairs) != 0) {
        return "bad_args: need a map";
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ew_r_str(&r, &k, &kl) != 0) {
            return "bad_args";
        }
        if (kl == 4 && memcmp(k, "ssid", 4) == 0) {
            if (ew_r_str(&r, &j->ssid, &j->ssid_len) != 0) {
                return "bad_args: ssid must be text";
            }
        } else if (kl == 8 && memcmp(k, "password", 8) == 0) {
            if (ew_r_str(&r, &j->password, &j->password_len) != 0) {
                r.err = 0;
                if (ncbor_r_skip(&r) != 0) {              /* nil: no password given */
                    return "bad_args: password";
                }
            } else {
                j->has_password = 1;
            }
        } else if (kl == 6 && memcmp(k, "hidden", 6) == 0) {
            if (ncbor_r_bool(&r, &j->hidden) != 0) {
                r.err = 0;
                if (ncbor_r_skip(&r) != 0) {
                    return "bad_args: hidden";
                }
            }
        } else if (ncbor_r_skip(&r) != 0) {
            return "bad_args";
        }
    }
    if (j->ssid == NULL || j->ssid_len == 0 || j->ssid_len > EW_WIFI_SSID_MAX) {
        return "bad_args: ssid must be 1 to 32 bytes";
    }
    if (memchr(j->ssid, '\0', j->ssid_len) != NULL) {
        return "bad_args: ssid has a control character";
    }
    if (j->password_len > EW_WIFI_PASSWORD_MAX || (j->password != NULL && memchr(j->password, '\0', j->password_len) != NULL)) {
        return "bad_args: password must be 0 to 63 characters";
    }
    return NULL;
}

static void put_ap_list_head(ncbor_w *w, int n)
{
    ncbor_w_map(w, 2);
    ncbor_w_text(w, "ok");
    ncbor_w_bool(w, 1);
    ncbor_w_text(w, "aps");
    ncbor_w_array(w, (uint64_t)n);
}

static int is_known(const ew_wifi_known *k, int nk, const char *ssid)
{
    int i;
    for (i = 0; i < nk; ++i) {
        if (strncmp(k[i].ssid, ssid, EW_WIFI_SSID_MAX) == 0) {
            return 1;
        }
    }
    return 0;
}

/* The network we are on: the name and the strength, only from the status the platform gives. */
static void current_net(ew_system *s, char out[EW_WIFI_SSID_MAX + 1], int *rssi)
{
    ew_status st;

    out[0] = '\0';
    *rssi = 0;
    if (s->p.status != NULL) {
        memset(&st, 0, sizeof(st));
        s->p.status(s->p.ctx, &st);
        if (st.wifi) {
            memcpy(out, st.wifi_ssid, EW_WIFI_SSID_MAX);
            out[EW_WIFI_SSID_MAX] = '\0';
            *rssi = st.wifi_rssi;
        }
    }
}

/* The three words of the signal; the thresholds are the shell's (the same ones the status bar uses). Without a strength (0) the answer is "good", like the status bar. */
static const char *level_name(const ew_system *s, int rssi)
{
    const int lv = ew_wifi_level_next(s->p.shell != NULL ? &s->p.shell->wifi : NULL, EW_WIFI_LEVEL_NONE, rssi);
    return lv == EW_WIFI_LEVEL_WEAK ? "weak" : (lv == EW_WIFI_LEVEL_FAIR ? "fair" : "good");
}

static size_t wifi_saved(ew_system *s)
{
    ew_wifi_known k[EW_WIFI_KNOWN_MAX];
    char cur[EW_WIFI_SSID_MAX + 1];
    ncbor_w w;
    int n, i, cur_rssi;

    memset(k, 0, sizeof(k));
    n = s->p.wifi->saved(s->p.wifi->ctx, k, EW_WIFI_KNOWN_MAX);
    if (n < 0 || n > EW_WIFI_KNOWN_MAX) {
        n = 0;
    }
    current_net(s, cur, &cur_rssi);
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "networks");
    ncbor_w_array(&w, (uint64_t)n);
    for (i = 0; i < n; ++i) {
        const int on = cur[0] != '\0' && strncmp(cur, k[i].ssid, EW_WIFI_SSID_MAX) == 0;
        ncbor_w_map(&w, on ? (cur_rssi != 0 ? 5 : 3) : 3);
        ncbor_w_text(&w, "ssid");
        ncbor_w_text(&w, k[i].ssid);
        ncbor_w_text(&w, "last_ok");
        ncbor_w_int(&w, k[i].last_ok);
        ncbor_w_text(&w, "connected");
        ncbor_w_bool(&w, on);
        if (on && cur_rssi != 0) {
            ncbor_w_text(&w, "rssi");
            ncbor_w_int(&w, cur_rssi);
            ncbor_w_text(&w, "level");
            ncbor_w_text(&w, level_name(s, cur_rssi));
        }
    }
    return w.overflow ? 0 : w.len;
}

static size_t wifi_forget(ew_system *s, const uint8_t *args, size_t n)
{
    ncbor_r r;
    uint64_t pairs, i;
    const char *ssid = NULL;
    size_t ssid_len = 0;
    char name[EW_WIFI_SSID_MAX + 1];
    ncbor_w w;

    ncbor_r_init(&r, args, n);
    if (n == 0 || ncbor_r_map(&r, &pairs) != 0) {
        return ew_result_error(s, "bad_args: need a map");
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ew_r_str(&r, &k, &kl) != 0) {
            return ew_result_error(s, "bad_args");
        }
        if (kl == 4 && memcmp(k, "ssid", 4) == 0) {
            if (ew_r_str(&r, &ssid, &ssid_len) != 0) {
                return ew_result_error(s, "bad_args: ssid must be text");
            }
        } else if (ncbor_r_skip(&r) != 0) {
            return ew_result_error(s, "bad_args");
        }
    }
    if (ssid == NULL || ssid_len == 0 || ssid_len > EW_WIFI_SSID_MAX) {
        return ew_result_error(s, "bad_args: ssid must be 1 to 32 bytes");
    }
    memcpy(name, ssid, ssid_len);
    name[ssid_len] = '\0';
    if (s->p.wifi->forget(s->p.wifi->ctx, name) != 0) {
        return ew_result_error(s, "not_found: this network is not in the list");
    }
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    return w.len;
}

static size_t wifi_call(ew_system *s, const char *method, int64_t call_id, const uint8_t *args, size_t n)
{
    if (!ew_caller_is_system(s)) {
        return ew_result_error(s, "denied: only the system apps may use net.wifi");
    }
    if (s->p.wifi == NULL) {
        return ew_result_error(s, "not_supported: this device has no Wi-Fi to choose");
    }
    if (strcmp(method, "saved") == 0) {
        return wifi_saved(s);
    }
    if (strcmp(method, "forget") == 0) {
        return wifi_forget(s, args, n);
    }
    if (strcmp(method, "scan") == 0 || strcmp(method, "join") == 0) {
        const int is_join = method[0] == 'j';
        uint8_t *copy = NULL;

        if (s->wifiop.op != EW_WOP_NONE) {
            return ew_result_error(s, "busy: a scan or a join is already running");
        }
        if (is_join) {
            wjoin j;
            const char *bad = parse_join(args, n, &j);
            if (bad != NULL) {
                return ew_result_error(s, bad);
            }
            copy = (uint8_t *)ew_alloc(s, n);
            if (copy == NULL) {
                return ew_result_error(s, "busy: out of memory");
            }
            memcpy(copy, args, n);
        }
        s->wifiop.op = is_join ? EW_WOP_JOIN : EW_WOP_SCAN;
        s->wifiop.id = call_id;
        s->wifiop.args = copy;
        s->wifiop.args_len = copy != NULL ? n : 0;
        return EW_DEFERRED;
    }
    return ew_result_not_supported(s, "net.wifi", method);
}

static size_t wifi_scan_result(ew_system *s)
{
    ew_wifi_ap raw[EW_WIFI_SCAN_MAX], merged[EW_WIFI_SCAN_MAX];
    ew_wifi_known k[EW_WIFI_KNOWN_MAX];
    char cur[EW_WIFI_SSID_MAX + 1];
    ncbor_w w;
    int n, nk, m, i, cur_rssi;

    memset(raw, 0, sizeof(raw));
    n = s->p.wifi->scan(s->p.wifi->ctx, raw, EW_WIFI_SCAN_MAX);
    if (n < 0) {
        return ew_result_error(s, "busy: the radio cannot scan now");
    }
    m = ew_wifi_scan_merge(raw, n > EW_WIFI_SCAN_MAX ? EW_WIFI_SCAN_MAX : n, merged, EW_WIFI_SCAN_MAX);
    memset(k, 0, sizeof(k));
    nk = s->p.wifi->saved(s->p.wifi->ctx, k, EW_WIFI_KNOWN_MAX);
    if (nk < 0 || nk > EW_WIFI_KNOWN_MAX) {
        nk = 0;
    }
    current_net(s, cur, &cur_rssi);
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    put_ap_list_head(&w, m);
    for (i = 0; i < m; ++i) {
        ncbor_w_map(&w, 6);
        ncbor_w_text(&w, "ssid");
        ncbor_w_text(&w, merged[i].ssid);
        ncbor_w_text(&w, "rssi");
        ncbor_w_int(&w, merged[i].rssi);
        ncbor_w_text(&w, "level");
        ncbor_w_text(&w, level_name(s, merged[i].rssi));
        ncbor_w_text(&w, "secure");
        ncbor_w_bool(&w, merged[i].secure != 0);
        ncbor_w_text(&w, "known");
        ncbor_w_bool(&w, is_known(k, nk, merged[i].ssid));
        ncbor_w_text(&w, "connected");
        ncbor_w_bool(&w, cur[0] != '\0' && strncmp(cur, merged[i].ssid, EW_WIFI_SSID_MAX) == 0);
    }
    return w.overflow ? 0 : w.len;
}

static size_t wifi_join_result(ew_system *s)
{
    static const char *const names[] = WEAVE_WIFIRESULT_NAMES;
    wjoin j;
    char ssid[EW_WIFI_SSID_MAX + 1];
    char pw[EW_WIFI_PASSWORD_MAX + 1];
    int rc;
    ncbor_w w;

    if (parse_join(s->wifiop.args, s->wifiop.args_len, &j) != NULL) {
        return ew_result_error(s, "bad_args");
    }
    memcpy(ssid, j.ssid, j.ssid_len);
    ssid[j.ssid_len] = '\0';
    memcpy(pw, j.password != NULL ? j.password : "", j.password_len);
    pw[j.password_len] = '\0';
    s->net_cancel = 0;
    rc = s->p.wifi->join(s->p.wifi->ctx, ssid, j.has_password && j.password_len > 0 ? pw : NULL, j.hidden, &s->net_cancel);
    memset(pw, 0, sizeof(pw));                              /* the platform has what it needs; this copy goes away */
    if (rc < 0 || rc >= (int)(sizeof(names) / sizeof(names[0]))) {
        rc = EW_WIFI_FAILED;
    }
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, rc == EW_WIFI_JOINED);
    ncbor_w_text(&w, "result");
    ncbor_w_text(&w, names[rc]);
    return w.len;
}

void ew_wifi_run(ew_system *s)
{
    size_t rlen;
    const int64_t id = s->wifiop.id;
    const int op = s->wifiop.op;

    if (op == EW_WOP_NONE) {
        return;
    }
    if (s->fg_kind != EW_FG_APP || s->rt == NULL || s->p.wifi == NULL || s->home_posted != s->home_taken) {
        wifiop_clear(s);                                      /* HOME was pressed or the app is gone: nobody waits for the answer */
        return;
    }
    rlen = op == EW_WOP_JOIN ? wifi_join_result(s) : wifi_scan_result(s);
    wifiop_clear(s);
    ew_apphost_reply(s, id, rlen);
    ew_fg_after_turn(s);                                     /* the reply is in the app: its next step (a new call, a picture) is handled now */
}

/* net.cellular: the one setting of the 4G module, changed by a system app (the settings page). The module and the setting are the board's (ew_cell_ops); nothing is kept here. */
static size_t cellular_call(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    ncbor_r r;
    uint64_t pairs, i;
    int on = -1;
    ncbor_w w;

    if (!ew_caller_is_system(s)) {
        return ew_result_error(s, "denied: only the system apps may use net.cellular");
    }
    if (s->p.cellular == NULL) {
        return ew_result_error(s, "not_supported: this device has no 4G");
    }
    if (strcmp(method, "set_roaming") != 0) {
        return ew_result_not_supported(s, "net.cellular", method);
    }
    ncbor_r_init(&r, args, n);
    if (n == 0 || ncbor_r_map(&r, &pairs) != 0) {
        return ew_result_error(s, "bad_args: need a map");
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ew_r_str(&r, &k, &kl) != 0) {
            return ew_result_error(s, "bad_args");
        }
        if (kl == 2 && memcmp(k, "on", 2) == 0) {
            int b = 0;
            if (ncbor_r_bool(&r, &b) != 0) {
                return ew_result_error(s, "bad_args: on must be true or false");
            }
            on = b != 0;
        } else if (ncbor_r_skip(&r) != 0) {
            return ew_result_error(s, "bad_args");
        }
    }
    if (on < 0) {
        return ew_result_error(s, "bad_args: on is needed");
    }
    if (s->p.cellular->roaming_set(s->p.cellular->ctx, on) != 0) {
        return ew_result_error(s, "failed: the setting was not saved");
    }
    ew_net_post_changed(s);                      /* the module's owner looks at the rule again; the page reads net.status again */
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "roaming_on");
    ncbor_w_bool(&w, on);
    return w.len;
}

size_t ew_prov_net(ew_system *s, const ew_cap *cap, const char *method, int64_t call_id, const uint8_t *args, size_t n)
{
    if (strcmp(cap->kind, "net.cellular") == 0) {
        return cellular_call(s, method, args, n);
    }

    if (strcmp(cap->kind, "net.wifi") == 0) {
        return wifi_call(s, method, call_id, args, n);
    }
    if (strcmp(cap->kind, "net.status") == 0) {
        if (strcmp(method, "get") == 0) {
            return status_get(s);
        }
        return ew_result_not_supported(s, "net.status", method);
    }
    if (strcmp(method, "request") == 0 || strcmp(method, "get") == 0) {
        hreq q;
        const char *bad;
        const char *gate;
        uint8_t *copy;

        bad = parse_req(args, n, method[0] == 'g', &q);
        if (bad == NULL) {
            bad = check_req(&q);
        }
        if (bad != NULL) {
            return ew_result_error(s, bad);
        }
        gate = ew_perm_gate(s, EW_PERM_NET);
        if (gate != NULL) {
            return ew_result_error(s, gate);
        }
        if (s->nhttpq >= EW_HTTPQ) {
            return ew_result_error(s, "busy: too many requests are waiting");
        }
        copy = (uint8_t *)ew_alloc(s, n);
        if (copy == NULL) {
            return ew_result_error(s, "busy: out of memory");
        }
        memcpy(copy, args, n);
        s->httpq[s->nhttpq].id = call_id;
        s->httpq[s->nhttpq].args = copy;
        s->httpq[s->nhttpq].args_len = n;
        s->httpq[s->nhttpq].is_get = method[0] == 'g';
        ++s->nhttpq;
        return EW_DEFERRED;
    }
    return ew_result_not_supported(s, "net.http", method);
}

/* 同步窗口開著嗎？使用中（沒鎖）的裝置無線電開著：前景 app 有排著的請求就開，app 的寫法和同步頻率無關。鎖著的裝置不送 app 的請求（請求在換前景時就丟了，鎖定畫面不發請求）：
 * 它什麼時候連線、同步，由電源政策算（ew_power_sync_due），這裡沒有第二份。窗口沒開的時候請求留在佇列裡（net.status 的 last_sync 告訴 app 資料多舊），窗口開了才送。 */
static int window_open(const ew_system *s)
{
    return s->nhttpq > 0 && !s->standby;
}

static void run_one(ew_system *s, const ew_httpq_item *it, int *failed)
{
    hreq q;
    ew_http_req rq;
    ew_http_resp rs;
    char *url = NULL, *headers = NULL, method[8];
    uint8_t *body_buf = NULL;
    ncbor_w w;
    int rc;

    if (parse_req(it->args, it->args_len, it->is_get, &q) != NULL || check_req(&q) != NULL) {
        ew_apphost_reply(s, it->id, ew_result_error(s, "bad_args"));
        ++*failed;
        return;
    }
    url = (char *)ew_alloc(s, q.url_len + 1u);
    headers = (char *)ew_alloc(s, q.headers_len + 1u);
    body_buf = (uint8_t *)ew_alloc(s, (size_t)q.max_bytes);
    if (url == NULL || headers == NULL || body_buf == NULL) {
        ew_free(s, url);
        ew_free(s, headers);
        ew_free(s, body_buf);
        ew_apphost_reply(s, it->id, ew_result_error(s, "busy: out of memory"));
        ++*failed;
        return;
    }
    memcpy(url, q.url, q.url_len);
    url[q.url_len] = '\0';
    if (q.headers_len > 0) {
        memcpy(headers, q.headers, q.headers_len);
    }
    headers[q.headers_len] = '\0';
    memcpy(method, q.method, q.method_len);
    method[q.method_len] = '\0';
    memset(&rq, 0, sizeof(rq));
    rq.method = method;
    rq.url = url;
    rq.headers = headers;
    rq.body = q.body;
    rq.body_len = q.body_len;
    rq.timeout_ms = (uint32_t)q.timeout_s * 1000u;
    rq.max_bytes = (size_t)q.max_bytes;
    rq.cancel = &s->net_cancel;
    rq.app = s->fg_def != NULL ? s->fg_def->id : "";
    memset(&rs, 0, sizeof(rs));
    s->net_cancel = 0;
    if (net_route(s) == EW_LINK_BORROW) {                                    /* 沒有 Wi-Fi、沒有 4G：借主機的網路（borrow_net.c） */
        const ew_borrow_env env = {s->p.ctx, s->p.now_ms, s->p.alloc};
        rc = ew_borrow_http(s->p.borrow, &s->borrow_state, &env, &rq, body_buf, &rs);
    } else if (s->p.http != NULL) {                                          /* Wi-Fi（4G 也會經這個：netif 是平台的）；都沒有時平台自己回 offline */
        rc = s->p.http(s->p.ctx, &rq, body_buf, &rs);
    } else {
        snprintf(rs.err, sizeof(rs.err), "offline: no network");
        rc = -1;
    }
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    if (rc == 0) {
        ncbor_w_map(&w, rs.truncated ? 5 : 4);
        ncbor_w_text(&w, "status");
        ncbor_w_int(&w, rs.status);
        ncbor_w_text(&w, "headers");
        ncbor_w_text(&w, rs.headers);
        ncbor_w_text(&w, "body");
        ncbor_w_bytes(&w, body_buf, rs.body_len > (size_t)q.max_bytes ? (size_t)q.max_bytes : rs.body_len);
        if (rs.truncated) {
            ncbor_w_text(&w, "truncated");
            ncbor_w_bool(&w, 1);
        }
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        if (w.overflow) {
            ew_apphost_reply(s, it->id, ew_result_error(s, "too_large: the answer does not fit in one reply"));
            ++*failed;
        } else {
            ew_apphost_reply(s, it->id, w.len);
        }
    } else {
        char e[64];
        snprintf(e, sizeof(e), "%s", rs.err[0] != '\0' ? rs.err : "offline: no network");
        ew_apphost_reply(s, it->id, ew_result_error(s, e));
        ++*failed;
    }
    ew_free(s, url);
    ew_free(s, headers);
    ew_free(s, body_buf);
}

void ew_net_run(ew_system *s)
{
    unsigned done = 0, failed = 0, guard;

    for (guard = 0; guard < 16 && s->fg_kind == EW_FG_APP && s->rt != NULL && window_open(s) && net_has_provider(s); ++guard) {
        ew_httpq_item it = s->httpq[0];
        unsigned i;
        if (s->home_posted != s->home_taken) {
            break;                                   /* HOME 按了：app 馬上要被換掉，請求丟掉 */
        }
        for (i = 1; i < s->nhttpq; ++i) {
            s->httpq[i - 1] = s->httpq[i];
        }
        --s->nhttpq;
        {
            int f = 0;
            run_one(s, &it, &f);
            failed += (unsigned)f;
        }
        ++done;
        ew_free(s, it.args);
        ew_fg_after_turn(s);                         /* 回覆已經送進 app：它的下一步（新的呼叫、畫面）接著處理 */
    }
    if (done > 0) {
        ew_system_sync_done(s, (int)done, (int)failed);
    }
}

void ew_net_mark_synced(ew_system *s)
{
    int64_t epoch = 0;

    if (s->p.epoch != NULL && s->p.epoch(s->p.ctx, &epoch) == 0 && epoch > 0) {
        ew_lock(s);
        s->last_sync = epoch;
        ew_unlock(s);
    }
}

void ew_system_sync_done(ew_system *s, int requests, int failed)
{
    ew_ev e;

    ew_net_mark_synced(s);
    memset(&e, 0, sizeof(e));
    e.type = EW_EV_SYNC;
    e.x = (int16_t)requests;
    e.y = (int16_t)failed;
    e.t = s->p.now_ms(s->p.ctx);
    ew_push_event(s, &e);
}
