/* 見 ew_triallog.h。 */
#include "ew_triallog.h"

#include <string.h>

#define MAGIC_CTL 0x43545745u         /* "EWTC" */
#define MAGIC_SEC 0x53545745u         /* "EWTS" */
#define MAGIC_VALID 0x44565745u       /* "EWVD" */
#define MAGIC_END 0x44455745u         /* "EWED" */
#define MAGIC_ACK 0x4b415745u         /* "EWAK" */
#define FORMAT 1u
#define OFF_HEADER 0u                 /* 控制 sector 的四個章，各占一個 page */
#define OFF_VALID EW_TL_PAGE
#define OFF_END (2u * EW_TL_PAGE)
#define OFF_ACK (3u * EW_TL_PAGE)
#define HEADER_LEN 64u
#define NOTE_ROOM 96u                 /* 「有幾行在存之前被蓋掉」那一行的預留空間 */
#define IDLE_MS 5000u                 /* log 安靜這麼久，就把還沒湊滿一個 page 的尾巴也寫出去（仍受額度限制）：卡住的映像最後幾行才不會留在 RAM 裡 */
#define MAX_ITER 64u

/* ---- 小工具 */

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t fnv(const void *data, size_t len, uint32_t h)
{
    const uint8_t *p = (const uint8_t *)data;
    size_t i;

    for (i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

static void copy_text(char *dst, size_t cap, const char *src)
{
    size_t i = 0;

    if (src != NULL) {
        for (; i + 1u < cap && src[i] != '\0'; ++i) {
            const unsigned char c = (unsigned char)src[i];
            dst[i] = (c < 0x20u || c >= 0x7fu) ? '?' : (char)c;
        }
    }
    memset(dst + i, 0, cap - i);
}

static uint32_t umin(uint32_t a, uint32_t b) { return a < b ? a : b; }

size_t ew_tl_sizeof(void) { return sizeof(ew_tl); }

/* ---- 控制 sector：標頭與三個章 */

typedef struct {
    int valid;
    uint32_t id, counter;
    char version[EW_TL_VERSION], app[EW_TL_APP];
    int validated, acked, ended;
    char reset[EW_TL_RESET];
} ctl;

static int ctl_read(ew_tl *t, ctl *c)
{
    uint8_t p[HEADER_LEN], m[8 + EW_TL_RESET + 4];

    memset(c, 0, sizeof(*c));
    if (t->fl.size == 0u) { return -1; }
    if (t->fl.read(t->fl.ctx, OFF_HEADER, p, sizeof(p)) != 0) { return -1; }
    if (get32(p) != MAGIC_CTL || get32(p + 4) != FORMAT || get32(p + HEADER_LEN - 4) != fnv(p, HEADER_LEN - 4u, 2166136261u)) { return 0; }
    c->valid = 1;
    c->id = get32(p + 8);
    c->counter = get32(p + 12);
    memcpy(c->version, p + 16, EW_TL_VERSION);
    memcpy(c->app, p + 16 + EW_TL_VERSION, EW_TL_APP);
    c->version[EW_TL_VERSION - 1] = '\0';
    c->app[EW_TL_APP - 1] = '\0';
    if (c->id == 0u) { c->valid = 0; return 0; }
    if (t->fl.read(t->fl.ctx, OFF_VALID, m, 12) != 0) { return -1; }
    c->validated = get32(m) == MAGIC_VALID && get32(m + 4) == c->id && get32(m + 8) == fnv(m, 8, 2166136261u);
    if (t->fl.read(t->fl.ctx, OFF_ACK, m, 12) != 0) { return -1; }
    c->acked = get32(m) == MAGIC_ACK && get32(m + 4) == c->id && get32(m + 8) == fnv(m, 8, 2166136261u);
    if (t->fl.read(t->fl.ctx, OFF_END, m, sizeof(m)) != 0) { return -1; }
    c->ended = get32(m) == MAGIC_END && get32(m + 4) == c->id && get32(m + 8 + EW_TL_RESET) == fnv(m, 8u + EW_TL_RESET, 2166136261u);
    if (c->ended) {
        memcpy(c->reset, m + 8, EW_TL_RESET);
        c->reset[EW_TL_RESET - 1] = '\0';
    }
    return 1;
}

static int write_mark(ew_tl *t, uint32_t off, uint32_t magic, uint32_t id, const char *reset)
{
    uint8_t m[8 + EW_TL_RESET + 4];
    size_t n = 8;

    put32(m, magic);
    put32(m + 4, id);
    if (magic == MAGIC_END) {
        char r[EW_TL_RESET];
        copy_text(r, sizeof(r), reset);
        memcpy(m + 8, r, EW_TL_RESET);
        n = 8u + EW_TL_RESET;
    }
    put32(m + n, fnv(m, n, 2166136261u));
    return t->fl.write(t->fl.ctx, off, m, n + 4u);
}

/* ---- 設定 */

int ew_tl_init(ew_tl *t, const ew_tl_flash *fl)
{
    memset(t, 0, sizeof(*t));
    if (fl == NULL || fl->read == NULL || fl->write == NULL || fl->erase == NULL || fl->size % EW_TL_SECTOR != 0u ||
        fl->size < EW_TL_MIN_SECTORS * EW_TL_SECTOR || fl->size > EW_TL_MAX_SECTORS * EW_TL_SECTOR) {
        return -1;
    }
    t->fl = *fl;
    t->ring_n = fl->size / EW_TL_SECTOR - 2u;
    return 0;
}

int ew_tl_running_valid(ew_tl *t, const char *app)
{
    char a[EW_TL_APP];
    ctl c;

    copy_text(a, sizeof(a), app);
    if (a[0] == '\0' || t->active || ctl_read(t, &c) <= 0 || c.validated || c.acked || c.ended || strcmp(a, c.app) != 0) { return 0; }
    return write_mark(t, OFF_VALID, MAGIC_VALID, c.id, NULL) == 0 ? 1 : 0;
}

int ew_tl_end_previous(ew_tl *t, const char *reset)
{
    ctl c;

    if (ctl_read(t, &c) <= 0 || c.validated || c.acked) { return 0; }
    if (!c.ended && !t->active) {
        (void)write_mark(t, OFF_END, MAGIC_END, c.id, reset);        /* 結束章寫不進去：證據還是在，只是不知道怎麼結束的 */
    }
    return 1;
}

int ew_tl_begin(ew_tl *t, const char *version, const char *app, uint32_t now_ms)
{
    ctl old;
    uint8_t p[HEADER_LEN];
    uint32_t counter, id;
    uint8_t cb[4];

    if (t->fl.size == 0u || t->io_error) { return -1; }
    counter = ctl_read(t, &old) > 0 ? old.counter + 1u : 1u;
    memset(p, 0, sizeof(p));
    put32(p, MAGIC_CTL);
    put32(p + 4, FORMAT);
    copy_text((char *)p + 16, EW_TL_VERSION, version);
    copy_text((char *)p + 16 + EW_TL_VERSION, EW_TL_APP, app);
    put32(cb, counter);
    id = fnv(p + 16, EW_TL_VERSION + EW_TL_APP, fnv(cb, sizeof(cb), 2166136261u));
    if (id == 0u) { id = 1u; }
    put32(p + 8, id);
    put32(p + 12, counter);
    put32(p + HEADER_LEN - 4, fnv(p, HEADER_LEN - 4u, 2166136261u));
    if (t->fl.erase(t->fl.ctx, 0) != 0 || t->fl.write(t->fl.ctx, OFF_HEADER, p, sizeof(p)) != 0) {
        t->io_error = 1;
        return -1;
    }
    t->id = id;
    t->active = 1;
    t->wsec = 1u;
    t->seq = 1u;
    t->wp = 0u;
    t->need_erase = 1;
    t->buf_len = 0u;
    t->tokens = EW_TL_BURST;
    t->acc = 0u;
    t->last_ms = t->last_data_ms = now_ms;
    t->have_ms = 1;
    t->phase = 0u;
    t->trim = t->mc_set = 0;
    t->after = t->epoch = t->mc_after = t->mc_epoch = 0u;
    return 0;
}

/* ---- 寫 */

static void refill(ew_tl *t, uint32_t now_ms)
{
    if (t->have_ms) {
        const uint32_t dt = now_ms - t->last_ms;                      /* 無號相減：計時器繞回去也對 */
        uint64_t acc = (uint64_t)t->acc + (uint64_t)dt * EW_TL_RATE_BPS;
        const uint64_t add = acc / 1000u;

        t->acc = (uint32_t)(acc % 1000u);
        t->tokens = (uint32_t)(add >= EW_TL_BURST ? EW_TL_BURST : umin(EW_TL_BURST, t->tokens + (uint32_t)add));
    }
    t->last_ms = now_ms;
    t->have_ms = 1;
}

static void next_sector(ew_tl *t)
{
    t->seq++;
    t->wsec = 2u + (t->seq - 2u) % t->ring_n;
    t->wp = 0u;
    t->need_erase = 1;
}

/* 把暫存的文字寫進 flash，一次一個 page、每個 page 只寫一次。need_tokens：湊滿的 page 要有額度才寫；partial：還沒湊滿的尾巴也寫（那個 page 剩下的部分留空）。 */
static uint32_t flush(ew_tl *t, int need_tokens, int partial)
{
    uint32_t wrote = 0u;
    uint8_t tmp[EW_TL_PAGE];

    while (t->buf_len > 0u && !t->io_error) {
        const uint32_t hdr = t->wp == 0u ? EW_TL_HDR : 0u;
        const uint32_t room = EW_TL_PAGE - t->wp % EW_TL_PAGE - hdr;
        const uint32_t take = umin(t->buf_len, room);
        const uint32_t base = t->wsec * EW_TL_SECTOR;

        if (take < room && !partial) { break; }                          /* 還沒湊滿一個 page */
        if (need_tokens && t->tokens < EW_TL_PAGE) { break; }
        if (t->need_erase) {
            if (t->fl.erase_gate != NULL && t->fl.erase_gate(t->fl.ctx) == 0) { break; }   /* 閘關著：這一頁先不寫，資料留在暫存／遠端 log，下一輪再來（不是錯誤） */
            if (t->fl.erase(t->fl.ctx, base) != 0) { t->io_error = 1; break; }
            t->need_erase = 0;
        }
        if (hdr != 0u) {
            put32(tmp, MAGIC_SEC);
            put32(tmp + 4, t->id);
            put32(tmp + 8, t->seq);
            put32(tmp + 12, fnv(tmp, 12, 2166136261u));
        }
        memcpy(tmp + hdr, t->buf, take);
        if (t->fl.write(t->fl.ctx, base + t->wp, tmp, hdr + take) != 0) { t->io_error = 1; break; }
        wrote += EW_TL_PAGE;
        t->tokens = t->tokens > EW_TL_PAGE ? t->tokens - EW_TL_PAGE : 0u;
        t->buf_len -= take;
        memmove(t->buf, t->buf + take, t->buf_len);
        t->wp += hdr + take;
        if (t->wp % EW_TL_PAGE != 0u) { t->wp += EW_TL_PAGE - t->wp % EW_TL_PAGE; }     /* 寫了一半的 page 不再補寫 */
        if (t->wp >= EW_TL_SECTOR) { next_sector(t); }
    }
    return wrote;
}

static void sanitize(char *p, size_t n)
{
    size_t i;

    for (i = 0; i < n; ++i) {
        const unsigned char c = (unsigned char)p[i];
        if (c == '\n') { continue; }
        if (c < 0x20u || c == 0x7fu || c == 0xffu) { p[i] = c == '\t' ? ' ' : '?'; }
    }
}

/* 在 text（len 位元組）裡找最後一個以開機分隔行開頭的行；回它的位置，沒有回 len。 */
static uint32_t last_marker(const char *text, uint32_t len)
{
    const uint32_t mlen = (uint32_t)strlen(EW_TL_MARKER);
    uint32_t i, at = len;

    for (i = 0; i + mlen <= len; ++i) {
        if ((i == 0u || text[i - 1u] == '\n') && memcmp(text + i, EW_TL_MARKER, mlen) == 0) { at = i; }
    }
    return at;
}

/* 從遠端 log 拿新的行放進暫存；回從遠端 log 讀了幾個位元組（-1＝讀失敗，0＝沒有新的），*more 是還要再來一輪。
 * 遠端 log 的環形緩衝裡還有前幾次開機留下的行，要從這次開機的分隔行（EW_TL_MARKER，遠端 log 安裝時寫的第一行）起才存：
 *   第一階段（掃描）：從最舊的行讀起（after＝0、epoch＝0）一頁一頁掃到環的尾端，記下「最後一個分隔行所在那一頁」的起點，什麼都不存；
 *   第二階段（複製）：回到那一頁的起點，丟掉分隔行之前的，之後的都存。環裡一個分隔行都沒有就從最舊的全存（寧可多存）。 */
static int pull(ew_tl *t, ew_tl_source src, void *sctx, int *more)
{
    ew_tl_chunk ck;
    const uint32_t free_room = EW_TL_BUF - t->buf_len;
    char *dst = t->buf + t->buf_len;
    uint32_t len, from_after = t->after, from_epoch = t->epoch;

    *more = 0;
    if (free_room < EW_TL_PAGE + NOTE_ROOM) {
        *more = 1;                                                   /* 暫存滿了：先寫出去再回來拿（寫不出去就是額度用完，呼叫者會停） */
        return 0;
    }
    memset(&ck, 0, sizeof(ck));
    if (src(sctx, 1, t->after, t->epoch, dst, free_room - NOTE_ROOM, &ck) != 0) { return -1; }
    len = umin(ck.len, free_room - NOTE_ROOM);
    sanitize(dst, len);
    t->after = ck.next;
    t->epoch = ck.epoch;
    if (t->phase == 0u) {
        if (last_marker(dst, len) < len) { t->mc_after = from_after; t->mc_epoch = from_epoch; t->mc_set = 1; }
        if (ck.more) { *more = 1; return (int)ck.len; }
        t->phase = 1u;                                               /* 掃完了：回到最後一個分隔行那一頁 */
        t->trim = t->mc_set;
        t->after = t->mc_set ? t->mc_after : 0u;
        t->epoch = t->mc_set ? t->mc_epoch : 0u;
        *more = 1;
        return 1;
    }
    if (t->trim) {
        const uint32_t start = last_marker(dst, len);
        t->trim = 0;
        if (start < len) { memmove(dst, dst + start, len - start); len -= start; }
    } else if (ck.dropped > 0u) {
        char note[NOTE_ROOM];
        const char *a = "[triallog] ", *b = " log lines were overwritten before they were saved\n";
        char num[12];
        uint32_t v = ck.dropped, k = 0u, n = 0u;
        size_t la = strlen(a), lb = strlen(b);

        do { num[k++] = (char)('0' + v % 10u); v /= 10u; } while (v != 0u && k < sizeof(num));
        memcpy(note, a, la);
        n = (uint32_t)la;
        while (k > 0u) { note[n++] = num[--k]; }
        memcpy(note + n, b, lb);
        n += (uint32_t)lb;
        memmove(dst + n, dst, len);
        memcpy(dst, note, n);
        len += n;
    }
    *more = ck.more != 0;
    t->buf_len += len;
    return (int)ck.len;
}

uint32_t ew_tl_pump(ew_tl *t, uint32_t now_ms, ew_tl_source src, void *sctx, int force)
{
    uint32_t wrote = 0u, iter;
    int idle;

    if (!t->active || t->io_error || src == NULL) { return 0u; }
    refill(t, now_ms);
    for (iter = 0u; iter < MAX_ITER; ++iter) {
        int more = 0;
        const int n = pull(t, src, sctx, &more);
        uint32_t w;

        if (n > 0 && t->phase != 0u) { t->last_data_ms = now_ms; }
        idle = (uint32_t)(now_ms - t->last_data_ms) >= IDLE_MS;
        w = flush(t, !force, force || idle);
        wrote += w;
        if (n < 0 || (n == 0 && w == 0u) || !more) { break; }
    }
    return wrote;
}

int ew_tl_validate(ew_tl *t)
{
    if (!t->active) { return 0; }
    t->active = 0;
    t->buf_len = 0u;
    return write_mark(t, OFF_VALID, MAGIC_VALID, t->id, NULL) == 0 ? 0 : -1;
}

/* ---- 讀 */

typedef struct {
    uint32_t off, len;
} seg;

/* 一個內容 sector 裡實際寫了多少（最後一個不是 0xFF 的位元組之後）；從尾端一個 page 一個 page 往前找。 */
static int sector_len(ew_tl *t, uint32_t sec, uint32_t *len)
{
    uint8_t pg[EW_TL_PAGE];
    int p;

    for (p = (int)(EW_TL_SECTOR / EW_TL_PAGE) - 1; p >= 0; --p) {
        uint32_t i;
        if (t->fl.read(t->fl.ctx, sec * EW_TL_SECTOR + (uint32_t)p * EW_TL_PAGE, pg, sizeof(pg)) != 0) { return -1; }
        for (i = EW_TL_PAGE; i > 0u; --i) {
            const uint32_t pos = (uint32_t)p * EW_TL_PAGE + i - 1u;
            if (pos < EW_TL_HDR) { break; }
            if (pg[i - 1u] != 0xffu) {
                *len = pos + 1u - EW_TL_HDR;
                return 0;
            }
        }
    }
    *len = 0u;
    return 0;
}

static int sector_hdr(ew_tl *t, uint32_t sec, uint32_t id, uint32_t *seq)
{
    uint8_t h[EW_TL_HDR];

    if (t->fl.read(t->fl.ctx, sec * EW_TL_SECTOR, h, sizeof(h)) != 0) { return -1; }
    if (get32(h) != MAGIC_SEC || get32(h + 12) != fnv(h, 12, 2166136261u) || get32(h + 4) != id) { return 0; }
    *seq = get32(h + 8);
    return 1;
}

/* 段 s 裡第一個（from_end＝0）或最後一個（from_end＝1）換行的位置（含）；沒有回 -1。 */
static int seg_find_nl(ew_tl *t, const seg *s, int from_end, uint32_t *pos)
{
    uint8_t b[64];
    uint32_t done = 0u;

    while (done < s->len) {
        const uint32_t n = umin(sizeof(b), s->len - done);
        const uint32_t at = from_end ? s->len - done - n : done;
        uint32_t i;

        if (t->fl.read(t->fl.ctx, s->off + at, b, n) != 0) { return -1; }
        for (i = 0; i < n; ++i) {
            const uint32_t k = from_end ? n - 1u - i : i;
            if (b[k] == '\n') { *pos = at + k; return 1; }
        }
        done += n;
    }
    return 0;
}

/* 目前這份 log 在 flash 上的段（開頭、環裡連續的幾個 sector）。回 0＝有（可能 0 段），-1＝讀失敗。 */
static int layout(ew_tl *t, const ctl *c, seg *segs, uint32_t *nseg, uint32_t *omitted)
{
    uint32_t seqs[EW_TL_MAX_SECTORS], secs[EW_TL_MAX_SECTORS], n = 0u, i, j, s, hseq = 0u, maxseq = 0u, first = 0u, run = 0u;
    int rc, have_head;

    *nseg = 0u;
    *omitted = 0u;
    rc = sector_hdr(t, 1u, c->id, &hseq);
    if (rc < 0) { return -1; }
    have_head = rc == 1 && hseq == 1u;
    for (s = 2u; s < 2u + t->ring_n; ++s) {
        uint32_t q = 0u;
        rc = sector_hdr(t, s, c->id, &q);
        if (rc < 0) { return -1; }
        if (rc == 1 && q >= 2u) { seqs[n] = q; secs[n] = s; ++n; }
    }
    for (i = 1u; i < n; ++i) {                                      /* 依序號排 */
        const uint32_t q = seqs[i], sc = secs[i];
        for (j = i; j > 0u && seqs[j - 1u] > q; --j) { seqs[j] = seqs[j - 1u]; secs[j] = secs[j - 1u]; }
        seqs[j] = q;
        secs[j] = sc;
    }
    if (n > 0u) {                                                   /* 只取結尾那一段連續的序號（更舊的是上一圈殘留） */
        maxseq = seqs[n - 1u];
        run = 1u;
        while (run < n && seqs[n - 1u - run] + run == maxseq) { ++run; }
        first = n - run;
    }
    if (have_head) {
        uint32_t len = 0u;
        if (sector_len(t, 1u, &len) != 0) { return -1; }
        if (len > 0u) { segs[*nseg].off = EW_TL_SECTOR + EW_TL_HDR; segs[*nseg].len = len; ++*nseg; }
    }
    for (i = 0u; i < run; ++i) {
        uint32_t len = 0u;
        if (sector_len(t, secs[first + i], &len) != 0) { return -1; }
        if (len > 0u) { segs[*nseg].off = secs[first + i] * EW_TL_SECTOR + EW_TL_HDR; segs[*nseg].len = len; ++*nseg; }
    }
    if (run > 0u && seqs[first] > 2u) {                             /* 環繞過了：中間有被蓋掉的；開頭尾端與環開頭的半行不要 */
        uint32_t pos = 0u;
        *omitted = (seqs[first] - 2u) * EW_TL_PAYLOAD;
        if (have_head && *nseg > 0u && segs[0].off == EW_TL_SECTOR + EW_TL_HDR) {
            rc = seg_find_nl(t, &segs[0], 1, &pos);
            if (rc < 0) { return -1; }
            segs[0].len = rc == 1 ? pos + 1u : 0u;
        }
        for (i = 0u; i < *nseg; ++i) {
            if (segs[i].off == secs[first] * EW_TL_SECTOR + EW_TL_HDR) {
                rc = seg_find_nl(t, &segs[i], 0, &pos);
                if (rc < 0) { return -1; }
                if (rc == 1) { segs[i].off += pos + 1u; segs[i].len -= pos + 1u; } else { segs[i].len = 0u; }
                break;
            }
        }
    }
    return 0;
}

int ew_tl_read(ew_tl *t, uint32_t offset, char *buf, size_t cap, ew_tl_page *pg)
{
    ctl c;
    seg segs[EW_TL_MAX_SECTORS];
    uint32_t nseg, omitted, size = 0u, i, skip, w = 0u, r = 0u, cut_w = 0u, cut_r = 0u;
    int rc;

    memset(pg, 0, sizeof(*pg));
    rc = ctl_read(t, &c);
    if (rc < 0) { return -1; }
    if (rc == 0 || c.validated || c.acked || t->active) { return 0; }
    if (layout(t, &c, segs, &nseg, &omitted) != 0) { return -1; }
    for (i = 0u; i < nseg; ++i) { size += segs[i].len; }
    pg->id = c.id;
    memcpy(pg->version, c.version, sizeof(pg->version));
    memcpy(pg->app, c.app, sizeof(pg->app));
    memcpy(pg->reset, c.reset, sizeof(pg->reset));
    pg->size = size;
    pg->omitted = omitted;
    skip = offset;
    for (i = 0u; i < nseg && w < cap; ++i) {
        uint32_t at = 0u;
        uint8_t chunk[64];

        if (skip >= segs[i].len) { skip -= segs[i].len; continue; }
        at = skip;
        skip = 0u;
        while (at < segs[i].len && w < cap) {
            const uint32_t n = umin((uint32_t)sizeof(chunk), umin(segs[i].len - at, (uint32_t)(cap - w)));
            uint32_t k;
            if (t->fl.read(t->fl.ctx, segs[i].off + at, chunk, n) != 0) { return -1; }
            for (k = 0u; k < n; ++k) {
                ++r;
                if (chunk[k] == 0xffu) { continue; }                /* 為了對齊 page 留的空洞 */
                buf[w++] = (char)chunk[k];
                if (chunk[k] == '\n') { cut_w = w; cut_r = r; }
            }
            at += n;
        }
    }
    if (offset + r < size && cut_w > 0u) {                          /* 後面還有：在最後一個整行結束（一行放不進一頁就照原樣切） */
        w = cut_w;
        r = cut_r;
    }
    pg->len = w;
    pg->next = offset < size ? offset + r : size;
    pg->more = pg->next < size;
    return 1;
}

int ew_tl_ack(ew_tl *t, uint32_t id)
{
    ctl c;
    int rc = ctl_read(t, &c);

    if (rc < 0) { return -1; }
    if (rc == 0 || c.validated || c.acked || c.id != id || t->active) { return 0; }
    return write_mark(t, OFF_ACK, MAGIC_ACK, c.id, NULL) == 0 ? 1 : -1;
}
