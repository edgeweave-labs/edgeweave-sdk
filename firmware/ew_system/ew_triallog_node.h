/* ew_triallog（試開機的 log）接上 node_core 的兩個地方，板子層與 Linux 的 host_node 共用同一份，不各抄一份：
 *   - node_platform 的 trial_read／trial_ack：把 ew_tl_read／ew_tl_ack 的結果轉成 node_trial（ctx 是 ew_tl）；
 *   - ew_tl_source：把 node_platform 的 log_tail（遠端 log 的讀取，node_core 的 sys.log.tail 用的同一個函式）轉成 ew_tl 要的「整行串在一起」的文字。
 * 只有 static inline，沒有狀態；include 它的檔案要先 include node_core.h 與 ew_triallog.h。 */
#ifndef EW_TRIALLOG_NODE_H
#define EW_TRIALLOG_NODE_H

#include <string.h>

#include "ew_triallog.h"
#include "node_core.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __cplusplus
static_assert(NODE_TRIAL_VERSION == EW_TL_VERSION && NODE_TRIAL_APP == EW_TL_APP && NODE_TRIAL_RESET == EW_TL_RESET, "node_trial must match ew_tl_page");
#else
_Static_assert(NODE_TRIAL_VERSION == EW_TL_VERSION && NODE_TRIAL_APP == EW_TL_APP && NODE_TRIAL_RESET == EW_TL_RESET, "node_trial must match ew_tl_page");
#endif

/* node_platform.trial_read（ctx 是 ew_tl）。 */
static inline int ew_tl_node_read(void *ctx, uint32_t offset, char *text, size_t cap, node_trial *out)
{
    ew_tl_page pg;
    const int rc = ew_tl_read((ew_tl *)ctx, offset, text, cap, &pg);

    if (rc != 1) {
        return rc;
    }
    out->id = pg.id;
    memcpy(out->version, pg.version, sizeof(out->version));
    memcpy(out->app, pg.app, sizeof(out->app));
    memcpy(out->reset, pg.reset, sizeof(out->reset));
    out->size = pg.size;
    out->omitted = pg.omitted;
    out->len = pg.len;
    out->next = pg.next;
    out->more = pg.more;
    return 1;
}

/* node_platform.trial_ack（ctx 是 ew_tl）。 */
static inline int ew_tl_node_ack(void *ctx, uint32_t id)
{
    return ew_tl_ack((ew_tl *)ctx, id);
}

/* ew_tl_source 的 ctx：node_platform 的 log_tail 與它的 ctx。 */
typedef struct {
    int (*log_tail)(void *ctx, int has_after, uint32_t after, uint32_t epoch, uint32_t max_lines, char *text, size_t text_cap, node_logline *lines, uint32_t lines_cap, node_logread *res);
    void *ctx;
} ew_tl_node_source;

static inline int ew_tl_node_source_read(void *sctx, int has_after, uint32_t after, uint32_t epoch, char *text, size_t cap, ew_tl_chunk *out)
{
    const ew_tl_node_source *s = (const ew_tl_node_source *)sctx;
    node_logline lines[NODE_LOG_TAIL_MAX];
    node_logread res;
    uint32_t i, pos = 0u;

    memset(&res, 0, sizeof(res));
    if (s == NULL || s->log_tail == NULL || cap < 2u) {
        return -1;
    }
    if (s->log_tail(s->ctx, has_after, after, epoch, NODE_LOG_TAIL_MAX, text, cap - 1u, lines, NODE_LOG_TAIL_MAX, &res) != 0) {
        return -1;
    }
    for (i = 0u; i < res.count && i < NODE_LOG_TAIL_MAX; ++i) {                  /* 每行本來以 NUL 隔開：就地縮成「行＋\n」（位置只會往前，不會蓋到還沒搬的行） */
        memmove(text + pos, text + lines[i].off, lines[i].len);
        pos += lines[i].len;
        text[pos++] = '\n';
    }
    out->len = pos;
    out->next = res.next;
    out->epoch = res.epoch;
    out->dropped = res.dropped;
    out->more = res.more;
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif
