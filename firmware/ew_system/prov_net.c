/* net.status（連線種類、上線與否、最後同步）與 net.http（app 的網路請求）。
 *
 * 規則：app 不控制無線電。它只用 net.http 提出請求；請求先排進系統的佇列，等「同步窗口」才一起送（電源設計文件的 T1：
 * 無線電一次開起來、把排著的東西都送完、再關）。窗口怎麼開是系統的政策（window_open）：使用中（沒鎖）的裝置，無線電是開著的，前景 app 有排著的請求就開；
 * 鎖著的裝置沒有前景 app 會發請求，它的同步窗口是電源迴圈的事（同步頻率設定，power_policy.c 的 ew_power_sync_due 是「何時該同步」唯一算的地方），這裡不重算。請求在 ui task 裡阻塞地送（plat.http），一次一個；
 * HOME 鍵會讓進行中的請求盡快放棄。每個窗口結束發 net.status 的 synced 資料點。
 *
 * 呼叫是非同步的：net.http.request 在 Lua 裡讓出（協程），請求送完才有回覆；這段時間 app 的其他回呼（按鍵、計時器）照常跑。換前景時排著的請求丟掉。
 * 權限：要有「連網路」權限（perm.c）；先問我時第一次呼叫回 ask 並排好詢問頁。 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

#define URL_MAX 512u

int ew_net_link(ew_system *s)
{
    if (s->wifi) {
        return EW_LINK_WIFI;
    }
    if (s->cell_up) {
        return EW_LINK_CELLULAR;
    }
    return s->borrow_up ? EW_LINK_BORROW : EW_LINK_NONE;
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
    return ew_wifi_icon(s->wifi != 0, s->cell_up || s->borrow_up, s->wifi_asleep, s->wifi_level);
}

static const char *link_name(int l)
{
    return l == EW_LINK_WIFI ? "wifi" : (l == EW_LINK_CELLULAR ? "cellular" : (l == EW_LINK_BORROW ? "borrow" : "none"));
}

size_t ew_net_state_put(ew_system *s, ncbor_w *w)
{
    const int link = ew_net_link(s);

    ncbor_w_map(w, 3);
    ncbor_w_text(w, "link");
    ncbor_w_text(w, link_name(link));
    ncbor_w_text(w, "online");
    ncbor_w_bool(w, link != EW_LINK_NONE);
    ncbor_w_text(w, "hub");
    ncbor_w_bool(w, s->hub != 0);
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

void ew_net_drop(ew_system *s)
{
    unsigned i;
    for (i = 0; i < s->nhttpq; ++i) {
        ew_free(s, s->httpq[i].args);
        s->httpq[i].args = NULL;
    }
    s->nhttpq = 0;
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
    ncbor_w_map(&w, 4);
    ncbor_w_text(&w, "link");
    ncbor_w_text(&w, link_name(link));
    ncbor_w_text(&w, "online");
    ncbor_w_bool(&w, link != EW_LINK_NONE);
    ncbor_w_text(&w, "hub");
    ncbor_w_bool(&w, s->hub != 0);
    ncbor_w_text(&w, "last_sync");
    ncbor_w_int(&w, s->last_sync);
    return w.len;
}

size_t ew_prov_net(ew_system *s, const ew_cap *cap, const char *method, int64_t call_id, const uint8_t *args, size_t n)
{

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
    memset(&rs, 0, sizeof(rs));
    s->net_cancel = 0;
    rc = s->p.http(s->p.ctx, &rq, body_buf, &rs);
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

    for (guard = 0; guard < 16 && s->fg_kind == EW_FG_APP && s->rt != NULL && window_open(s) && s->p.http != NULL; ++guard) {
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
