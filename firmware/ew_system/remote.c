/* 裝置上的 app 用別的節點與 Hub 的能力（見裝置的 remote 設計文件）。
 *
 * 誰管什麼：
 *   - 綁定規則與以 app 為單位的權限只在 Hub（hub/binding.py、hub/devbind.py）。這裡只把 app 的 needs 與身分交給它（hub.bind），把答案接成 handle。
 *   - 線上的東西只在 node_core 與 BorrowLink：這裡把請求排好（remote_next），node_core 編成 RpcRequest 與 SUBSCRIBE 送出，回覆與數據點經 remote_done、remote_data 回來。
 *   - app 看到的和本機能力一樣：呼叫回 result map（同樣的形狀）、數據點照常到、斷線時能力 offline（不當機）、回來時 found（同一個 handle 繼續用）。
 *
 * 執行緒：app 與 handle 只有 ui task 動；net task（node_core 的主迴圈）只經 ew_lock 保護的佇列與表格交接：
 *   ui task：ew_remote_call 把呼叫排進 rcalls（QUEUED）→ net task：remote_next 取走（SENT）→ node_core 送出 → 回覆時 remote_done 填結果（DONE）並投遞 EW_EV_REMOTE
 *   → ui task：ew_remote_drain 把結果回給 app，或把首頁綁定的答案接上（首頁不等）。
 * 使用者打開的 app，它的綁定（啟動時、Hub 回來時）是 ui task 站著等（最多 EW_BIND_WAIT_MS，不走事件）。等的時候整台沒反應，首頁每分鐘重開一次，不能這樣等。
 * app 的呼叫不能讓 ui task 等：Hub 推送安裝到這台時，換上新 app 是 ui task 的事，ui task 在等就死結了。 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

static const uint8_t k_empty_map[] = {0xa0};

/* ---- 小工具 */

static void put_text(char *dst, size_t cap, const char *s, size_t n)
{
    const size_t k = n < cap - 1u ? n : cap - 1u;
    memcpy(dst, s, k);
    dst[k] = '\0';
}

static const char *perm_mode(int state)
{
    return state == EW_PERM_AUTO ? "auto" : (state == EW_PERM_ASK ? "ask" : "deny");
}

static void rcall_release(ew_system *s, ew_rcall *c)
{
    ew_free(s, c->args);
    ew_free(s, c->res);
    memset(c, 0, sizeof(*c));
}

/* ---- 呼叫的佇列（ui task 排、net task 取、net task 回覆） */

/* 排一個呼叫。app 是 NULL＝系統自己的（綁定）。hold：先不送（它的引數帶著還在送去 Hub 的 blob，blob.c 放行）。回 NULL＝滿了或記憶體不足。 */
static ew_rcall *queue_call(ew_system *s, uint64_t node, const char *cap, const char *method, const uint8_t *args, size_t args_len, const ew_app_def *app, int64_t lua_id, int perm, int sync, int hold)
{
    uint8_t *copy = (uint8_t *)ew_alloc(s, args_len > 0 ? args_len : 1u);
    ew_rcall *c = NULL;
    unsigned i;

    if (copy == NULL) {
        return NULL;
    }
    memcpy(copy, args, args_len);
    ew_lock(s);
    for (i = 0; i < EW_RCALLS && c == NULL; ++i) {
        if (s->rcalls[i].state == RC_FREE) {
            c = &s->rcalls[i];
        }
    }
    if (c == NULL) {
        ew_unlock(s);
        ew_free(s, copy);
        return NULL;
    }
    memset(c, 0, sizeof(*c));
    c->state = RC_QUEUED;
    c->sync = (uint8_t)sync;
    c->hold = (uint8_t)hold;
    c->token = ++s->rtoken;
    c->gen = s->fg_gen;
    c->lua_id = lua_id;
    c->perm = perm;
    c->node = node;
    put_text(c->cap, sizeof(c->cap), cap, strlen(cap));
    put_text(c->method, sizeof(c->method), method, strlen(method));
    if (app != NULL) {
        put_text(c->app_id, sizeof(c->app_id), app->id, strlen(app->id));
        put_text(c->app_ver, sizeof(c->app_ver), app->version != NULL ? app->version : "", app->version != NULL ? strlen(app->version) : 0u);
    }
    c->args = copy;
    c->args_len = args_len;
    ew_unlock(s);
    if (s->p.wake != NULL) {
        s->p.wake(s->p.ctx);
    }
    return c;
}

int ew_system_remote_next(void *sv, node_remote_req *out)
{
    ew_system *s = (ew_system *)sv;
    ew_rcall *pick = NULL;
    unsigned i;

    ew_lock(s);
    if (s->rop_head != s->rop_tail) {                          /* 訂閱與取消訂閱先送：app 啟動時的訂閱在它的第一個呼叫之前到 Hub */
        const ew_rop *op = &s->rops[s->rop_head];
        out->op = op->op;
        out->node = op->node;
        out->topic = op->topic;
        out->latest = op->latest;
        s->rop_head = (s->rop_head + 1u) % EW_ROPS;
        ew_unlock(s);
        return 1;
    }
    if (ew_bup_next(s, out)) {                                 /* a blob of a call that is held is on its way to the Hub: the next chunk first (blob.c) */
        ew_unlock(s);
        return 1;
    }
    for (i = 0; i < EW_RCALLS; ++i) {
        ew_rcall *c = &s->rcalls[i];
        if (c->state == RC_QUEUED && !c->hold && (pick == NULL || (int32_t)(c->token - pick->token) < 0)) {
            pick = c;
        }
    }
    if (pick == NULL) {
        ew_unlock(s);
        return 0;
    }
    pick->state = RC_SENT;
    out->op = NODE_REMOTE_CALL;
    out->token = pick->token;
    out->node = pick->node;
    out->cap = pick->cap;
    out->method = pick->method;
    out->args = pick->args;
    out->args_len = pick->args_len;
    out->app_id = pick->app_id;
    out->app_version = pick->app_ver;
    out->app_contract = WEAVE_CONTRACT_VERSION;
    ew_unlock(s);
    return 1;
}

void ew_system_remote_done(void *sv, uint32_t token, int ok, const uint8_t *result, size_t len, const char *error)
{
    ew_system *s = (ew_system *)sv;
    uint8_t *copy = NULL;
    ew_rcall *c = NULL;
    unsigned i;
    int post;

    if (ok && len > 0 && len <= EW_OUT_MAX) {
        copy = (uint8_t *)ew_alloc(s, len);
        if (copy != NULL) {
            memcpy(copy, result, len);
        }
    }
    ew_lock(s);
    for (i = 0; i < EW_RCALLS && c == NULL; ++i) {
        if (s->rcalls[i].state == RC_SENT && s->rcalls[i].token == token) {
            c = &s->rcalls[i];
        }
    }
    if (c == NULL || c->orphan) {                              /* 不認得，或沒人要了（app 停了、等逾時）：丟掉 */
        if (c != NULL) {
            rcall_release(s, c);
        }
        ew_unlock(s);
        ew_free(s, copy);
        return;
    }
    if (c->bx) {                                               /* one step of a blob upload: blob.c moves on (or fails the held call) */
        post = ew_bup_reply(s, c, ok, error);
        ew_unlock(s);
        ew_free(s, copy);
        if (post) {
            ew_ev e;
            memset(&e, 0, sizeof(e));
            e.type = EW_EV_REMOTE;
            ew_push_event(s, &e);
        }
        return;
    }
    if (ok && (len > EW_OUT_MAX || (len > 0 && copy == NULL))) {
        ok = 0;
        error = len > EW_OUT_MAX ? "too_large: the answer does not fit in one reply" : "busy: out of memory";
    }
    c->ok = ok;
    c->res = copy;
    c->res_len = ok ? len : 0u;
    if (!ok) {
        put_text(c->err, sizeof(c->err), error != NULL ? error : "unknown_error", error != NULL ? strlen(error) : 13u);
    }
    c->state = RC_DONE;
    post = !c->sync;
    ew_unlock(s);
    if (post) {
        ew_ev e;
        memset(&e, 0, sizeof(e));
        e.type = EW_EV_REMOTE;
        ew_push_event(s, &e);
    }
}

void ew_system_remote_data(void *sv, uint64_t source, uint16_t topic, const uint8_t *cbor, size_t len)
{
    ew_system *s = (ew_system *)sv;
    uint8_t *copy;
    unsigned next;
    int queued = 0;
    ew_ev e;

    if (len == 0 || len > EW_OUT_MAX) {
        return;
    }
    copy = (uint8_t *)ew_alloc(s, len);
    if (copy == NULL) {
        return;
    }
    memcpy(copy, cbor, len);
    ew_lock(s);
    next = (s->rd_tail + 1u) % EW_RDATAQ;
    if (next != s->rd_head) {                                  /* 滿了丟新的：數據點是盡力而為（LATEST 的訂閱下一筆會再來） */
        s->rdq[s->rd_tail].node = source;
        s->rdq[s->rd_tail].topic = topic;
        s->rdq[s->rd_tail].data = copy;
        s->rdq[s->rd_tail].len = len;
        s->rd_tail = next;
        queued = 1;
    }
    ew_unlock(s);
    if (!queued) {
        ew_free(s, copy);
        return;
    }
    memset(&e, 0, sizeof(e));
    e.type = EW_EV_REMOTE;
    ew_push_event(s, &e);
}

static void queue_op(ew_system *s, int op, uint64_t node, uint16_t topic, int latest)
{
    unsigned next;

    ew_lock(s);
    next = (s->rop_tail + 1u) % EW_ROPS;
    if (next != s->rop_head) {
        s->rops[s->rop_tail].op = (uint8_t)op;
        s->rops[s->rop_tail].node = node;
        s->rops[s->rop_tail].topic = topic;
        s->rops[s->rop_tail].latest = (uint8_t)latest;
        s->rop_tail = next;
    }
    ew_unlock(s);
    if (s->p.wake != NULL) {
        s->p.wake(s->p.ctx);
    }
}

/* ---- app 的呼叫 */

int ew_remote_call(ew_system *s, const ew_pending *p, const ew_cap *cap, char *err, size_t err_cap)
{
    const ew_rcap *rc = cap->rid >= 0 && (unsigned)cap->rid < s->nrinfo ? &s->rinfo[cap->rid] : NULL;
    size_t alen = 0;

    if (rc == NULL || !rc->bound || !s->hub) {                   /* 佔位（Hub 還沒回答過）或 Hub 沒連上：這個能力現在不在 */
        snprintf(err, err_cap, "offline: %s 現在不在能力池裡（主機沒有連上）", cap->kind);
        return -1;
    }
    if (p->args_len == 0 || ew_cbor_text_fix(p->args, p->args_len, s->argbuf, EW_ARG_MAX, &alen) != 0) {
        memcpy(s->argbuf, k_empty_map, sizeof(k_empty_map));
        alen = sizeof(k_empty_map);
    }
    if (alen > EW_RARGS_MAX) {
        snprintf(err, err_cap, "too_large: the arguments do not fit in one request (%u bytes at most)", (unsigned)EW_RARGS_MAX);
        return -1;
    }
    {
        uint32_t ids[EW_BLOB_REFS];
        unsigned nref = 0;
        const char *why;
        ew_rcall *c;
        const int scan = ew_bup_scan(s->argbuf, alen, ids, EW_BLOB_REFS, &nref);

        if (scan == -2) {
            snprintf(err, err_cap, "too_many_blobs: a call carries at most %u blob handles", (unsigned)EW_BLOB_REFS);
            return -1;
        }
        why = nref > 0 && scan == 0 ? ew_bup_check(s, ids, nref) : NULL;
        if (why != NULL) {
            snprintf(err, err_cap, "%s", why);
            return -1;
        }
        c = queue_call(s, rc->node_id, cap->id, p->method, s->argbuf, alen, s->fg_def, p->id, ew_perm_of_kind(cap->kind), 0, nref > 0);
        if (c == NULL) {
            snprintf(err, err_cap, "busy: too many requests to the Hub are waiting");
            return -1;
        }
        if (nref > 0) {
            ew_bup_begin(s, c->token, ids, nref);                      /* the call waits until the Hub has the blobs */
        }
    }
    return 0;
}

static void bind_answered(ew_system *s, const uint8_t *res, size_t res_len);

void ew_remote_drain(ew_system *s)
{
    for (;;) {
        ew_rcall done;
        ew_rdata d;
        int have_call = 0, have_data = 0;
        unsigned i;

        memset(&done, 0, sizeof(done));
        memset(&d, 0, sizeof(d));
        ew_lock(s);
        for (i = 0; i < EW_RCALLS && !have_call; ++i) {
            ew_rcall *c = &s->rcalls[i];
            if (c->state == RC_DONE && !c->sync) {
                done = *c;
                memset(c, 0, sizeof(*c));
                have_call = 1;
            }
        }
        if (!have_call && s->rd_head != s->rd_tail) {
            d = s->rdq[s->rd_head];
            s->rd_head = (s->rd_head + 1u) % EW_RDATAQ;
            have_data = 1;
        }
        ew_unlock(s);
        if (have_call && done.bind) {
            if (done.gen == s->fg_gen && s->rt != NULL && s->fg_kind == EW_FG_APP) {
                if (done.ok) {
                    bind_answered(s, done.res, done.res_len);
                } else {
                    s->rbound = 0;
                    ew_logf(s, "remote: the Hub answered bind with %s", done.err);
                }
            }
            ew_free(s, done.args);
            ew_free(s, done.res);
            continue;
        }
        if (have_call) {
            if (done.gen == s->fg_gen && s->rt != NULL && s->fg_kind == EW_FG_APP) {
                if (done.ok) {
                    memcpy(s->outbuf, done.res, done.res_len);
                    ew_apphost_reply(s, done.lua_id, done.res_len);
                } else {
                    if (strncmp(done.err, "ask:", 4) == 0) {         /* Hub 說這個 app 的這一類權限是「先問我」：問裝置的主人（答案寫回之後 app 重啟、重新綁定、帶著新答案） */
                        ew_perm_ask(s, done.perm);
                    }
                    ew_apphost_reply_error(s, done.lua_id, done.err);
                }
                ew_fg_after_turn(s);
            }
            ew_free(s, done.args);
            ew_free(s, done.res);
            continue;
        }
        if (have_data) {
            unsigned hi, k;
            for (hi = 0; hi < s->nhandles && s->fg_kind == EW_FG_APP && s->rt != NULL; ++hi) {
                const ew_cap *cap = s->handles[hi].cap;
                const ew_rcap *rc;
                if (!s->handles[hi].remote || !s->handles[hi].online || cap->def == NULL) {
                    continue;
                }
                rc = &s->rinfo[cap->rid];
                if (!rc->bound || rc->node_id != d.node) {
                    continue;
                }
                for (k = 0; k < cap->def->ndata && k < EW_RDATA_MAX; ++k) {
                    if (rc->topic[k] == d.topic) {
                        ew_apphost_deliver_data(s, cap, cap->def->data[k], d.data, d.len);
                        ew_fg_after_turn(s);
                    }
                }
            }
            ew_free(s, d.data);
            continue;
        }
        return;
    }
}

/* ---- 訂閱 */

static int data_index(const ew_cap *cap, const char *name)
{
    unsigned k;
    for (k = 0; cap->def != NULL && k < cap->def->ndata && k < EW_RDATA_MAX; ++k) {
        if (strcmp(cap->def->data[k], name) == 0) {
            return (int)k;
        }
    }
    return -1;
}

static void subscribe_one(ew_system *s, const ew_cap *cap, const char *name, int on)
{
    const ew_rcap *rc = &s->rinfo[cap->rid];
    const int k = data_index(cap, name);

    if (!rc->bound || k < 0 || rc->topic[k] == 0u || !s->hub) {
        return;
    }
    queue_op(s, on ? NODE_REMOTE_SUBSCRIBE : NODE_REMOTE_UNSUBSCRIBE, rc->node_id, rc->topic[k], strncmp(cap->kind, "input.", 6) != 0);   /* 輸入事件不補舊的（和 Hub 上的 app 同一個理由） */
}

void ew_remote_subscribe(ew_system *s, unsigned hi, const char *name)
{
    if (hi < s->nhandles && s->handles[hi].remote) {
        subscribe_one(s, s->handles[hi].cap, name, 1);
    }
}

/* ---- 綁定的答案 */

typedef struct {
    int ok;
    const uint8_t *bindings;       /* bindings 陣列（CBOR，含陣列標頭） */
    size_t bindings_len;
    char message[160];
    char first_reason[80];
} bind_answer;

static int parse_answer(const uint8_t *res, size_t len, bind_answer *a)
{
    ncbor_r r;
    uint64_t pairs, i;

    memset(a, 0, sizeof(*a));
    ncbor_r_init(&r, res, len);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl;
        if (ew_r_str(&r, &k, &kl) != 0) {
            return -1;
        }
        if (kl == 2 && memcmp(k, "ok", 2) == 0) {
            if (ncbor_r_bool(&r, &a->ok) != 0) {
                return -1;
            }
        } else if (kl == 7 && memcmp(k, "message", 7) == 0) {
            const char *v;
            size_t vl;
            if (ew_r_str(&r, &v, &vl) != 0) {
                return -1;
            }
            put_text(a->message, sizeof(a->message), v, vl);
        } else if (kl == 7 && memcmp(k, "reasons", 7) == 0) {
            uint64_t cnt, j;
            if (ncbor_r_array(&r, &cnt) != 0) {
                return -1;
            }
            for (j = 0; j < cnt; ++j) {
                const char *v;
                size_t vl;
                if (ew_r_str(&r, &v, &vl) != 0) {
                    return -1;
                }
                if (j == 0) {
                    put_text(a->first_reason, sizeof(a->first_reason), v, vl);
                }
            }
        } else if (kl == 8 && memcmp(k, "bindings", 8) == 0) {
            const size_t st = r.pos;
            if (ncbor_r_skip(&r) != 0) {
                return -1;
            }
            a->bindings = res + st;
            a->bindings_len = r.pos - st;
        } else if (ncbor_r_skip(&r) != 0) {
            return -1;
        }
    }
    return 0;
}

/* 一個綁到的能力（Hub 的 BoundCap）：只取這裡要的欄位 */
typedef struct {
    char node[24], id[28], kind[32];
    uint64_t node_id;
    int own;
    const uint8_t *spec;
    size_t spec_len;
    const uint8_t *data;           /* data 的 map（CBOR，含標頭）：數據點名 → topic */
    size_t data_len;
} bound_cap;

static int parse_cap(ncbor_r *r, bound_cap *bc)
{
    uint64_t pairs, i;

    memset(bc, 0, sizeof(*bc));
    if (ncbor_r_map(r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *k;
        size_t kl, st;
        if (ew_r_str(r, &k, &kl) != 0) {
            return -1;
        }
        if ((kl == 4 && memcmp(k, "node", 4) == 0) || (kl == 2 && memcmp(k, "id", 2) == 0) || (kl == 4 && memcmp(k, "kind", 4) == 0)) {
            const char *v;
            size_t vl;
            if (ew_r_str(r, &v, &vl) != 0) {
                return -1;
            }
            if (k[0] == 'n') {
                put_text(bc->node, sizeof(bc->node), v, vl);
            } else if (k[0] == 'i') {
                put_text(bc->id, sizeof(bc->id), v, vl);
            } else {
                put_text(bc->kind, sizeof(bc->kind), v, vl);
            }
        } else if (kl == 7 && memcmp(k, "node_id", 7) == 0) {
            if (ncbor_r_uint(r, &bc->node_id) != 0) {
                return -1;
            }
        } else if (kl == 3 && memcmp(k, "own", 3) == 0) {
            if (ncbor_r_bool(r, &bc->own) != 0) {
                return -1;
            }
        } else if (kl == 4 && memcmp(k, "spec", 4) == 0) {
            st = r->pos;
            if (ncbor_r_skip(r) != 0) {
                return -1;
            }
            bc->spec = r->p + st;
            bc->spec_len = r->pos - st;
        } else if (kl == 4 && memcmp(k, "data", 4) == 0) {
            st = r->pos;
            if (ncbor_r_skip(r) != 0) {
                return -1;
            }
            bc->data = r->p + st;
            bc->data_len = r->pos - st;
        } else if (ncbor_r_skip(r) != 0) {
            return -1;
        }
    }
    return 0;
}

/* 把一個綁到的能力填進 rinfo（節點、spec、每個數據點的 topic），並讓 ew_cap 的指標與長度跟上 */
static void fill_rcap(ew_system *s, unsigned rid, const bound_cap *bc)
{
    ew_rcap *rc = &s->rinfo[rid];
    ew_cap *cap = &s->rcaps[rid];
    ncbor_r r;
    uint64_t pairs, i;

    put_text(rc->node, sizeof(rc->node), bc->node, strlen(bc->node));
    put_text(rc->id, sizeof(rc->id), bc->id, strlen(bc->id));
    put_text(rc->kind, sizeof(rc->kind), bc->kind, strlen(bc->kind));
    rc->node_id = bc->node_id;
    if (bc->spec != NULL && bc->spec_len <= EW_RSPEC_MAX) {
        memcpy(rc->spec, bc->spec, bc->spec_len);
        rc->spec_len = bc->spec_len;
    } else {                                                   /* 太大放不下：app 看到空的 spec（記一行 log） */
        memcpy(rc->spec, k_empty_map, sizeof(k_empty_map));
        rc->spec_len = sizeof(k_empty_map);
        if (bc->spec != NULL) {
            ew_logf(s, "remote %s/%s: its spec does not fit (%u bytes), the app sees an empty one", rc->node, rc->id, (unsigned)bc->spec_len);
        }
    }
    memset(rc->topic, 0, sizeof(rc->topic));
    ncbor_r_init(&r, bc->data != NULL ? bc->data : k_empty_map, bc->data != NULL ? bc->data_len : sizeof(k_empty_map));
    if (ncbor_r_map(&r, &pairs) == 0) {
        for (i = 0; i < pairs; ++i) {
            const char *name;
            size_t nl;
            uint64_t topic;
            unsigned j;
            if (ew_r_str(&r, &name, &nl) != 0 || ncbor_r_uint(&r, &topic) != 0) {
                break;
            }
            for (j = 0; cap->def != NULL && j < cap->def->ndata && j < EW_RDATA_MAX; ++j) {
                if (strlen(cap->def->data[j]) == nl && memcmp(cap->def->data[j], name, nl) == 0 && topic <= 0xFFFFu) {
                    rc->topic[j] = (uint16_t)topic;
                }
            }
        }
    }
    rc->bound = 1;
    cap->id = rc->id;
    cap->kind = rc->kind;
    cap->spec = rc->spec;
    cap->spec_len = rc->spec_len;
}

/* 走過答案裡每個 need 的每個能力：init＝建 handle；否則（重新綁定）＝接到這個 need 已有的向 Hub 借的 handle 上，第 n 個換成答案裡的第 n 個 */
static int apply_answer(ew_system *s, const ew_app_def *def, const bind_answer *a, int init)
{
    ncbor_r r;
    uint64_t nb, i;
    unsigned seen[EW_MAX_NEEDS];

    memset(seen, 0, sizeof(seen));
    ncbor_r_init(&r, a->bindings, a->bindings_len);
    if (ncbor_r_array(&r, &nb) != 0 || nb != def->nneeds || nb > EW_MAX_NEEDS) {
        return -1;
    }
    for (i = 0; i < nb; ++i) {
        uint64_t pairs, j;

        if (init) {
            s->need_first[i] = (uint8_t)s->nhandles;
            s->need_count[i] = 0;
        }
        if (ncbor_r_map(&r, &pairs) != 0) {
            return -1;
        }
        for (j = 0; j < pairs; ++j) {
            const char *k;
            size_t kl;
            if (ew_r_str(&r, &k, &kl) != 0) {
                return -1;
            }
            if (kl == 4 && memcmp(k, "caps", 4) == 0) {
                uint64_t nc, q;
                if (ncbor_r_array(&r, &nc) != 0) {
                    return -1;
                }
                for (q = 0; q < nc; ++q) {
                    bound_cap bc;
                    if (parse_cap(&r, &bc) != 0) {
                        return -1;
                    }
                    if (bc.own) {                                          /* 裝置自己的提供者：用本機能力表，不經網路 */
                        const ew_cap *lc = ew_apphost_find_cap(s, bc.id);
                        if (init && lc != NULL) {
                            ew_apphost_add_local(s, (unsigned)i, lc);
                        }
                    } else if (init) {
                        ew_rcap *rc = ew_apphost_add_remote(s, (unsigned)i, bc.kind);
                        if (rc == NULL) {
                            return -1;
                        }
                        fill_rcap(s, (unsigned)(rc - s->rinfo), &bc);
                    } else {
                        unsigned hi, n = 0;
                        for (hi = s->need_first[i]; hi < (unsigned)s->need_first[i] + s->need_count[i]; ++hi) {
                            if (s->handles[hi].remote && n++ == seen[i]) {
                                fill_rcap(s, (unsigned)s->handles[hi].cap->rid, &bc);
                                break;
                            }
                        }
                        ++seen[i];
                    }
                }
            } else if (ncbor_r_skip(&r) != 0) {
                return -1;
            }
        }
    }
    return 0;
}

/* ---- hub.bind 的請求 */

static void put_identity(ncbor_w *w, const ew_app_def *def)
{
    ncbor_w_map(w, 3);
    ncbor_w_text(w, "id");
    ncbor_w_text(w, def->id);
    ncbor_w_text(w, "version");
    ncbor_w_text(w, def->version != NULL ? def->version : "");
    ncbor_w_text(w, "contract_version");
    ncbor_w_uint(w, WEAVE_CONTRACT_VERSION);
}

/* bind 的 args：app 的身分、主人答的權限、needs、本機自己的提供者。放不下回 0。 */
static size_t build_bind_args(ew_system *s, const ew_app_def *def, uint8_t *out, size_t cap)
{
    static const int perms[EW_PERM_COUNT] = {EW_PERM_NET, EW_PERM_NOTIFY, EW_PERM_CONTROL, EW_PERM_OVERLAY, EW_PERM_MIC, EW_PERM_SPEAKER, EW_PERM_CAMERA};
    ncbor_w w;
    unsigned i;

    ncbor_w_init(&w, out, cap);
    ncbor_w_map(&w, 4);
    ncbor_w_text(&w, "app");
    put_identity(&w, def);
    ncbor_w_text(&w, "perms");
    ncbor_w_map(&w, EW_PERM_COUNT);
    for (i = 0; i < EW_PERM_COUNT; ++i) {
        ncbor_w_text(&w, ew_perm_name(perms[i]));
        ncbor_w_text(&w, perm_mode(ew_perm_state(s, def, perms[i])));
    }
    ncbor_w_text(&w, "needs");
    ncbor_w_array(&w, def->nneeds);
    for (i = 0; i < def->nneeds; ++i) {
        const ew_app_need *nd = &def->needs[i];
        ncbor_w_map(&w, 5);
        ncbor_w_text(&w, "name");
        ncbor_w_text(&w, nd->name);
        ncbor_w_text(&w, "kind");
        ncbor_w_text(&w, nd->kind);
        ncbor_w_text(&w, "count");
        ncbor_w_text(&w, nd->all ? "all" : "one");
        ncbor_w_text(&w, "optional");
        ncbor_w_bool(&w, nd->optional);
        ncbor_w_text(&w, "where");
        if (nd->where != NULL && nd->where_len > 0) {
            ncbor_w_raw(&w, nd->where, nd->where_len);
        } else {
            ncbor_w_raw(&w, k_empty_map, sizeof(k_empty_map));
        }
    }
    ncbor_w_text(&w, "own");
    ncbor_w_array(&w, s->nlcaps);
    for (i = 0; i < s->nlcaps; ++i) {
        ncbor_w_map(&w, 2);
        ncbor_w_text(&w, "id");
        ncbor_w_text(&w, s->lcaps[i].id);
        ncbor_w_text(&w, "kind");
        ncbor_w_text(&w, s->lcaps[i].kind);
    }
    return w.overflow ? 0u : w.len;
}

/* 排一個對 Hub 的 bind 能力的請求（bind 或 release）。sync＝呼叫的人站著等。回 NULL＝沒問（沒連上、放不下、正在更新韌體）。 */
static ew_rcall *queue_bind(ew_system *s, const char *method, const ew_app_def *def, int sync)
{
    const int release = strcmp(method, "release") == 0;
    ew_rcall *c;
    size_t alen;

    if (s->node->hub_id == 0u) {
        return NULL;
    }
    if (!release) {
        node_ota_view v;
        node_ota_view_get(s->node, &v);            /* not under ew_lock: the net task takes the node's lock first, then ours (the hooks) */
        if (v.state == NODE_OTA_DOWNLOADING || v.state == NODE_OTA_CHECKING || v.state == NODE_OTA_REBOOTING) {
            ew_logf(s, "remote: no bind while a firmware update comes in (node_core sends no calls to the Hub then); the app starts with the Hub's capabilities offline");
            return NULL;                           /* the answer would only come when the update is over: the app would stand still for EW_BIND_WAIT_MS */
        }
    }
    if (release) {
        ncbor_w w;
        ncbor_w_init(&w, s->argbuf, EW_ARG_MAX);
        ncbor_w_map(&w, 1);
        ncbor_w_text(&w, "app");
        put_identity(&w, def);
        alen = w.overflow ? 0u : w.len;
    } else {
        alen = build_bind_args(s, def, s->argbuf, EW_ARG_MAX);
    }
    if (alen == 0u || alen > EW_RARGS_MAX) {
        ew_logf(s, "remote: the %s request of %s does not fit (%u bytes)", method, def->id, (unsigned)alen);
        return NULL;
    }
    c = queue_call(s, s->node->hub_id, "bind", method, s->argbuf, alen, NULL, 0, -1, sync, 1);      /* held until the flags below are set: the net task takes a call as soon as it may */
    if (c != NULL) {
        ew_lock(s);
        c->bind = !release;
        c->orphan = (uint8_t)release;              /* 發出去就好：回覆來了丟掉 */
        c->hold = 0;
        ew_unlock(s);
        if (s->p.wake != NULL) {
            s->p.wake(s->p.ctx);
        }
    }
    return c;
}

/* 問 Hub 並站著等（最多 EW_BIND_WAIT_MS；按了 HOME 就不等了）。回 0＝有回答（放在 *res，呼叫的人 ew_free）；-1＝沒問到（沒連上、放不下、等逾時、Hub 回錯）。 */
static int ask_hub(ew_system *s, const ew_app_def *def, uint8_t **res, size_t *res_len)
{
    ew_rcall *c = queue_bind(s, "bind", def, 1);
    int waited, done = 0, left = 0, ok = 0;

    if (c == NULL) {
        return -1;
    }
    for (waited = 0; waited < EW_BIND_WAIT_MS && s->hub; waited += 5) {
        ew_lock(s);
        done = c->state == RC_DONE;
        ew_unlock(s);
        left = s->home_posted != s->home_taken;                /* HOME was pressed: the app is about to be left, nobody needs the answer */
        if (done || left) {
            break;
        }
        s->p.sleep_ms(s->p.ctx, 5);
    }
    ew_lock(s);
    if (c->state == RC_DONE) {
        char why[sizeof(c->err)];
        why[0] = '\0';
        if (c->ok) {
            *res = c->res;
            *res_len = c->res_len;
            c->res = NULL;
            ok = 1;
        } else {
            snprintf(why, sizeof(why), "%s", c->err);
        }
        rcall_release(s, c);
        ew_unlock(s);
        if (!ok) {
            ew_logf(s, "remote: the Hub answered bind with %s", why);        /* 不在鎖裡寫 log */
        }
        return ok ? 0 : -1;
    }
    if (c->state == RC_QUEUED) {                               /* node_core 還沒取走（連線還沒起來）：撤回 */
        rcall_release(s, c);
    } else {
        c->orphan = 1;                                         /* 已經送出去了：回來就丟掉 */
    }
    ew_unlock(s);
    ew_logf(s, left ? "remote: left before the Hub answered bind" : "remote: the Hub did not answer bind in time");
    return -1;
}

int ew_remote_bind(ew_system *s, const ew_app_def *def, char *why, size_t why_cap)
{
    uint8_t *res = NULL;
    size_t res_len = 0;
    bind_answer a;
    unsigned h;

    if (ask_hub(s, def, &res, &res_len) != 0) {
        return -1;
    }
    if (parse_answer(res, res_len, &a) != 0 || (a.ok && a.bindings == NULL)) {
        ew_free(s, res);
        ew_logf(s, "remote: the Hub's answer to bind could not be read");
        return -1;
    }
    if (!a.ok) {
        snprintf(why, why_cap, "需要的能力沒有：%s", a.first_reason[0] != '\0' ? a.first_reason : a.message);
        ew_free(s, res);
        return 1;
    }
    if (apply_answer(s, def, &a, 1) != 0) {
        ew_free(s, res);
        ew_logf(s, "remote: the Hub's binding of %s did not fit the handle table", def->id);
        return -1;
    }
    ew_free(s, res);
    for (h = 0; h < s->nhandles; ++h) {                          /* Hub 答了：向 Hub 借來的能力現在是在線的 */
        if (s->handles[h].remote) {
            s->handles[h].online = 1;
        }
    }
    s->rbound = 1;
    return 0;
}

/* ---- 不等的綁定（首頁） */

void ew_remote_bind_later(ew_system *s, const ew_app_def *def)
{
    if (queue_bind(s, "bind", def, 0) != NULL) {
        s->rbound = 1;                                           /* app 在答案到之前就停了的話，release 排在它後面 */
    }
}

static void send_lost_found(ew_system *s, unsigned hi, int found);

/* 首頁的答案到了，或 Hub 回來後重新綁好了（ui task；app 還是發出請求的那一個）：接到 app 已有的 handle 上（同一個 handle），app 收到 found，訂閱重新訂（離線時訂的還沒送出去、連線結束的已經失效） */
static void bind_answered(ew_system *s, const uint8_t *res, size_t res_len)
{
    bind_answer a;
    unsigned i;

    if (parse_answer(res, res_len, &a) != 0 || !a.ok || a.bindings == NULL || apply_answer(s, s->fg_def, &a, 0) != 0) {
        s->rbound = 0;
        ew_logf(s, "remote: the Hub could not bind %s", s->fg_def->id);
        return;
    }
    for (i = 0; i < s->nhandles; ++i) {
        if (s->handles[i].remote && s->rinfo[s->handles[i].cap->rid].bound && !s->handles[i].online) {
            s->handles[i].online = 1;
            send_lost_found(s, i, 1);
        }
    }
    for (i = 0; i < s->nsubs; ++i) {
        const ew_handle *h = &s->handles[s->subs[i].handle - 1];
        if (h->remote && h->online) {
            subscribe_one(s, h->cap, s->subs[i].name, 1);
        }
    }
    ew_fg_after_turn(s);
}

/* ---- app 停了 */

/* 正在跑的 app 停了：它在 Hub 上的綁定、訂閱與在路上的呼叫。只收它自己的（gen）：它後面可能還有收在一旁、活著的前景 app（session.c）在等 Hub 的回覆。 */
void ew_remote_unbind(ew_system *s)
{
    unsigned i;
    const uint32_t gen = s->fg_gen++;                            /* 在路上的回覆不再交給後來的 app */

    if (s->hub) {
        for (i = 0; i < s->nsubs; ++i) {
            const ew_handle *h = &s->handles[s->subs[i].handle - 1];
            if (h->remote) {
                subscribe_one(s, h->cap, s->subs[i].name, 0);
            }
        }
        if (s->rbound && s->fg_def != NULL && s->p.sleep_ms != NULL) {
            (void)queue_bind(s, "release", s->fg_def, 0);
        }
    }
    s->rbound = 0;
    ew_lock(s);
    for (i = 0; i < EW_RCALLS; ++i) {
        ew_rcall *c = &s->rcalls[i];
        if (c->state == RC_FREE || c->orphan || c->gen != gen) {
            continue;
        }
        if (c->hold) {
            ew_bup_cancel(s);                                    /* the upload this call waits for goes with it (one at a time) */
        }
        if (c->state == RC_SENT) {
            c->orphan = 1;                                       /* node_core 手上有它：回覆來了再釋放 */
        } else {
            rcall_release(s, c);                                 /* 還沒送出或已經有結果：沒人要了 */
        }
    }
    while (!s->pass_run && s->rd_head != s->rd_tail) {           /* a widget pass is never bound to the Hub: what waits here is the home screen's */
        ew_free(s, s->rdq[s->rd_head].data);
        s->rd_head = (s->rd_head + 1u) % EW_RDATAQ;
    }
    ew_unlock(s);
    s->nrinfo = 0;
}

void ew_remote_free(ew_system *s)
{
    unsigned i;

    for (i = 0; i < EW_RCALLS; ++i) {
        if (s->rcalls[i].state != RC_FREE) {
            rcall_release(s, &s->rcalls[i]);
        }
    }
    while (s->rd_head != s->rd_tail) {
        ew_free(s, s->rdq[s->rd_head].data);
        s->rd_head = (s->rd_head + 1u) % EW_RDATAQ;
    }
}

/* ---- Hub 連線翻轉（ui task） */

static void send_lost_found(ew_system *s, unsigned hi, int found)
{
    ncbor_w w;
    const ew_cap *cap = s->handles[hi].cap;

    ncbor_w_init(&w, s->msgbuf, EW_MSG_MAX);
    ncbor_w_map(&w, found ? 5 : 2);
    ncbor_w_text(&w, "op");
    ncbor_w_text(&w, found ? "found" : "lost");
    ncbor_w_text(&w, "handle");
    ncbor_w_uint(&w, hi + 1u);
    if (found) {                                                 /* 回來的能力可能是另一個節點的（Hub 重新綁定）：app 手上的 node、id、spec 跟著更新 */
        ncbor_w_text(&w, "node");
        ncbor_w_text(&w, s->rinfo[cap->rid].node);
        ncbor_w_text(&w, "id");
        ncbor_w_text(&w, cap->id);
        ncbor_w_text(&w, "spec");
        ncbor_w_raw(&w, cap->spec, cap->spec_len);
    }
    if (!w.overflow && s->rt != NULL) {
        (void)rt_deliver(s->rt, s->msgbuf, w.len);
    }
}

void ew_remote_hub_changed(ew_system *s, int connected)
{
    unsigned i;

    if (!connected) {
        ew_lock(s);                                              /* 還沒被 node_core 取走的請求：不會有人送了，現在就以 offline 結束 */
        ew_bup_cancel(s);                                        /* a blob on its way to the Hub stops (the blob stays with the app until it stops) */
        for (i = 0; i < EW_RCALLS; ++i) {
            ew_rcall *c = &s->rcalls[i];
            if (c->state != RC_QUEUED) {
                continue;
            }
            c->hold = 0;
            if (c->orphan || c->sync) {
                rcall_release(s, c);
            } else {
                c->ok = 0;
                put_text(c->err, sizeof(c->err), "offline: the link to the Hub is gone", 36);
                c->state = RC_DONE;
            }
        }
        s->rop_head = s->rop_tail = 0;
        ew_unlock(s);
        s->rbound = 0;
        if (s->fg_kind == EW_FG_APP && s->rt != NULL) {
            for (i = 0; i < s->nhandles; ++i) {
                if (s->handles[i].remote && s->handles[i].online) {
                    s->handles[i].online = 0;
                    send_lost_found(s, i, 0);
                }
            }
            ew_remote_drain(s);                                  /* 做完（失敗）的呼叫的回覆馬上交給 app */
            ew_fg_after_turn(s);
        }
        return;
    }
    if (s->fg_kind == EW_FG_APP && s->fg_def != NULL && s->rt != NULL && s->p.sleep_ms != NULL) {
        uint8_t *res = NULL;
        size_t res_len = 0;
        int any = 0;

        for (i = 0; i < s->nhandles; ++i) {
            any = any || s->handles[i].remote;
        }
        if (!any) {
            return;
        }
        if (ew_fg_is_home(s, s->fg_def->id)) {                   /* 和啟動時同一條規則：首頁不等，答案到了再接上 */
            ew_remote_bind_later(s, s->fg_def);
        } else if (ask_hub(s, s->fg_def, &res, &res_len) == 0) { /* 使用者打開的 app：能力回來了才算連上，它收到的下一個輸入就能用 */
            s->rbound = 1;
            bind_answered(s, res, res_len);
            ew_free(s, res);
        }
    }
}
