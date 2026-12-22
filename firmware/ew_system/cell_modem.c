#include "cell_modem.h"

#include <stdio.h>
#include <string.h>

/* ---------------------------------------------------------------- the back-off */

/* The wait before the next try after the n-th failure in a row. A refused card (the built-in one is, in a country its operator has no roaming in) is not going to be accepted a minute later, and every try costs
 * the module's radio for up to the registration time; so the waits grow and stop growing at an hour. The first entries are short because a refusal can also be a network that is busy or a cell edge. */
static const uint32_t kBackoffMs[] = {60000u, 300000u, 900000u, 1800000u, EW_CELL_BACKOFF_CAP_MS};

unsigned ew_cell_backoff_count(void)
{
    return (unsigned)(sizeof(kBackoffMs) / sizeof(kBackoffMs[0]));
}

uint32_t ew_cell_backoff_entry(unsigned i)
{
    return i < ew_cell_backoff_count() ? kBackoffMs[i] : EW_CELL_BACKOFF_CAP_MS;
}

uint32_t ew_cell_backoff_ms(unsigned failures)
{
    const unsigned n = ew_cell_backoff_count();

    if (failures == 0) {
        return 0;
    }
    return ew_cell_backoff_entry(failures > n ? n - 1u : failures - 1u);
}

/* ---------------------------------------------------------------- the AT channel */

static int stopped(const ew_cell_link *lk)
{
    return lk->stop != NULL && lk->stop(lk->ctx) != 0;
}

/* The final line of a reply: OK, ERROR, or an error with a number. Anything else (the text of the answer, an unsolicited line, the echo) is not final. */
static int final_line(const char *line, int *cme)
{
    *cme = 0;
    if (strcmp(line, "OK") == 0) {
        return EW_CELL_AT_OK;
    }
    if (strcmp(line, "ERROR") == 0) {
        return EW_CELL_AT_ERROR;
    }
    if (strncmp(line, "+CME ERROR:", 11) == 0) {
        const char *p = line + 11;
        int v = 0;
        while (*p == ' ') {
            ++p;
        }
        while (*p >= '0' && *p <= '9' && v < 100000) {
            v = v * 10 + (*p - '0');
            ++p;
        }
        *cme = v;
        return EW_CELL_AT_CME;
    }
    if (strncmp(line, "+CMS ERROR:", 11) == 0) {
        return EW_CELL_AT_ERROR;
    }
    return -1;
}

static int send_line(const ew_cell_link *lk, const char *cmd)
{
    char tx[160];
    const size_t n = strlen(cmd);

    if (n + 1u > sizeof(tx)) {
        return -1;
    }
    memcpy(tx, cmd, n);
    tx[n] = '\r';
    return lk->write(lk->ctx, tx, n + 1u);
}

/* Reads until a final line, at most until timeout_ms after `start`; the text goes to resp (cap 0: nowhere). */
static int read_reply(const ew_cell_link *lk, char *resp, size_t cap, uint32_t start, uint32_t timeout_ms, int *cme)
{
    char line[128];
    size_t ll = 0, len = 0;

    for (;;) {
        const uint32_t elapsed = (uint32_t)(lk->now_ms(lk->ctx) - start);
        char buf[64];
        int r, i;

        if (elapsed >= timeout_ms) {
            return EW_CELL_AT_TIMEOUT;
        }
        r = lk->read(lk->ctx, buf, sizeof(buf), timeout_ms - elapsed);
        if (r < 0) {
            return EW_CELL_AT_LINK;
        }
        for (i = 0; i < r; ++i) {
            const char c = buf[i];
            if (cap > 0 && len + 1u < cap) {
                resp[len++] = c;
                resp[len] = '\0';
            }
            if (c == '\r' || c == '\n') {
                if (ll > 0) {
                    int code, v;
                    line[ll] = '\0';
                    ll = 0;
                    code = final_line(line, &v);
                    if (code >= 0) {
                        if (cme != NULL) {
                            *cme = v;
                        }
                        return code;
                    }
                }
            } else if (ll + 1u < sizeof(line)) {
                line[ll++] = c;
            }
        }
    }
}

/* Reads and drops what comes until nothing came for QUIET_MS. */
#define QUIET_MS 150u
static int read_silence(const ew_cell_link *lk, uint32_t start, uint32_t timeout_ms)
{
    for (;;) {
        const uint32_t elapsed = (uint32_t)(lk->now_ms(lk->ctx) - start);
        char buf[64];
        uint32_t wait;
        int r;

        if (elapsed >= timeout_ms) {
            return EW_CELL_AT_TIMEOUT;
        }
        wait = timeout_ms - elapsed < QUIET_MS ? timeout_ms - elapsed : QUIET_MS;
        r = lk->read(lk->ctx, buf, sizeof(buf), wait);
        if (r < 0) {
            return EW_CELL_AT_LINK;
        }
        if (r == 0 && wait == QUIET_MS) {
            return EW_CELL_AT_OK;
        }
    }
}

/* A command timed out, and its answer may still come, or never. Counting the answers that are owed cannot tell the two apart, so the channel finds its place again: silence, then an AT, whose answer is the last thing
 * the module has to say (it does one command after the other: what was owed comes before it), and silence after it. Everything on the way is dropped. All of it is part of the time of the command that waits. */
static int find_place(const ew_cell_link *lk, uint32_t start, uint32_t timeout_ms)
{
    int st = read_silence(lk, start, timeout_ms);

    if (st != EW_CELL_AT_OK) {
        return st;
    }
    if (send_line(lk, "AT") != 0) {
        return EW_CELL_AT_LINK;
    }
    st = read_reply(lk, NULL, 0, start, timeout_ms, NULL);
    return st == EW_CELL_AT_TIMEOUT || st == EW_CELL_AT_LINK ? st : read_silence(lk, start, timeout_ms);
}

int ew_cell_at(ew_cell_link *lk, const char *cmd, char *resp, size_t cap, uint32_t timeout_ms, int *cme)
{
    const uint32_t start = lk->now_ms(lk->ctx);
    int st = EW_CELL_AT_OK;

    if (cme != NULL) {
        *cme = 0;
    }
    if (cap > 0) {
        resp[0] = '\0';
    }
    if (lk->unsure) {
        st = find_place(lk, start, timeout_ms);
        if (st != EW_CELL_AT_OK) {
            return st;
        }
        lk->unsure = 0;
    }
    if (send_line(lk, cmd) != 0) {
        return EW_CELL_AT_LINK;
    }
    st = read_reply(lk, resp, cap, start, timeout_ms, cme);
    if (st == EW_CELL_AT_TIMEOUT) {
        lk->unsure = 1;
    }
    return st;
}

/* ---------------------------------------------------------------- what the answers say */

int ew_cell_parse_cpin(const char *resp, int at_status, int cme)
{
    if (at_status == EW_CELL_AT_CME) {
        return (cme == 10 || cme == 13) ? EW_CELL_SIM_ABSENT : EW_CELL_SIM_UNKNOWN;   /* 10 not inserted, 13 failure; 14 (busy) is a card that is not ready yet */
    }
    if (at_status != EW_CELL_AT_OK) {
        return EW_CELL_SIM_UNKNOWN;
    }
    if (strstr(resp, "+CPIN: READY") != NULL) {
        return EW_CELL_SIM_READY;
    }
    if (strstr(resp, "+CPIN: SIM P") != NULL) {                                          /* SIM PIN, SIM PUK, SIM PIN2, SIM PUK2 */
        return EW_CELL_SIM_LOCKED;
    }
    return EW_CELL_SIM_UNKNOWN;
}

static const char *skip_space(const char *p)
{
    while (*p == ' ' || *p == '\t') {
        ++p;
    }
    return p;
}

static int read_int(const char **pp, int *out)
{
    const char *p = skip_space(*pp);
    int v = 0, any = 0;

    while (*p >= '0' && *p <= '9' && v < 100000) {
        v = v * 10 + (*p - '0');
        ++p;
        any = 1;
    }
    if (any) {
        *out = v;
        *pp = p;
    }
    return any;
}

int ew_cell_parse_cereg(const char *resp)
{
    const char *p = strstr(resp, "+CEREG:");
    int a, b;

    if (p == NULL) {
        return -1;
    }
    p += 7;
    if (!read_int(&p, &a)) {
        return -1;
    }
    if (*p != ',') {
        return a;                                         /* the one-number form: the status itself */
    }
    ++p;
    p = skip_space(p);
    if (*p == '"') {
        return a;                                         /* the unsolicited form, status then the cell: the first number is the status */
    }
    return read_int(&p, &b) ? b : a;                      /* the answer to the query: mode then status */
}

int ew_cell_parse_simslot(const char *resp)
{
    const char *p = strstr(resp, "\"SimSlot\"");
    int v;

    if (p == NULL) {
        return -1;
    }
    p = skip_space(p + 9);
    if (*p == ',') {
        ++p;
    }
    return read_int(&p, &v) ? v : -1;
}

int ew_cell_parse_cops(const char *resp, char *out, size_t cap)
{
    const char *p = strstr(resp, "+COPS:");
    const char *q, *e;
    size_t n;

    if (cap > 0) {
        out[0] = '\0';
    }
    q = p != NULL ? strchr(p, '"') : NULL;
    e = q != NULL ? strchr(q + 1, '"') : NULL;
    if (e == NULL || cap == 0) {
        return 0;
    }
    n = (size_t)(e - (q + 1));
    if (n >= cap) {
        n = cap - 1u;
    }
    memcpy(out, q + 1, n);
    out[n] = '\0';
    return (int)n;
}

/* ---------------------------------------------------------------- the eSIM check */

#define ISDR_AID "A0000005591010FFFFFFFF8900000100"

/* One APDU through AT+CSIM: the card's answer (data and status word) as hex text. 0 = the module gave an answer, -1 = it did not (AT failure). */
static int csim(ew_cell_link *lk, uint32_t at_ms, const char *apdu, char *hex, size_t cap)
{
    char cmd[128], resp[200];
    const char *q, *e;
    size_t n;
    int cme;

    snprintf(cmd, sizeof(cmd), "AT+CSIM=%u,\"%s\"", (unsigned)strlen(apdu), apdu);
    if (ew_cell_at(lk, cmd, resp, sizeof(resp), at_ms, &cme) != EW_CELL_AT_OK) {
        return -1;
    }
    q = strstr(resp, "+CSIM:");
    q = q != NULL ? strchr(q, '"') : NULL;
    e = q != NULL ? strchr(q + 1, '"') : NULL;
    if (e == NULL) {
        return -1;
    }
    n = (size_t)(e - (q + 1));
    if (n + 1u > cap) {
        return -1;
    }
    memcpy(hex, q + 1, n);
    hex[n] = '\0';
    return 0;
}

/* The status word at the end of an answer, 0 when the answer is too short to have one. */
static unsigned status_word(const char *hex)
{
    const size_t n = strlen(hex);
    unsigned v = 0;
    size_t i;

    if (n < 4) {
        return 0;
    }
    for (i = n - 4; i < n; ++i) {
        const char c = hex[i];
        v = v * 16u + (unsigned)(c >= 'A' ? (c >= 'a' ? c - 'a' + 10 : c - 'A' + 10) : c - '0');
    }
    return v;
}

static int answered(unsigned sw)
{
    return sw == 0x9000u || (sw & 0xFF00u) == 0x6100u;     /* done, or done with more to fetch with GET RESPONSE */
}

int ew_cell_esim_check(ew_cell_link *lk, ew_cell_esim *out, uint32_t at_ms)
{
    char apdu[64], hex[160];
    unsigned sw;
    int ch;
    const char *p;

    memset(out, 0, sizeof(*out));
    out->checked = 1;
    out->is_euicc = -1;
    /* A logical channel, so that the basic channel (the one the module's registration runs on) is never given another application to talk to. */
    if (csim(lk, at_ms, "0070000001", hex, sizeof(hex)) != 0) {
        return -1;
    }
    sw = status_word(hex);
    ch = (strlen(hex) >= 6 && hex[0] == '0' && hex[1] >= '1' && hex[1] <= '3') ? hex[1] - '0' : 0;
    if (sw != 0x9000u || ch == 0) {
        out->is_euicc = 0;                                  /* a card that has no logical channel is not an eUICC */
        return 0;
    }
    snprintf(apdu, sizeof(apdu), "%02XA4040010%s", ch, ISDR_AID);
    if (csim(lk, at_ms, apdu, hex, sizeof(hex)) != 0) {
        out->is_euicc = -1;
    } else {
        sw = status_word(hex);
        out->is_euicc = answered(sw) ? 1 : (sw != 0 ? 0 : -1);
    }
    if (out->is_euicc == 1) {                               /* GetEuiccData for the tag 5A: the EID (an ES10c read; nothing is changed on the card) */
        snprintf(apdu, sizeof(apdu), "%02XE2910006BF3E035C015A", 0x80 | ch);
        if (csim(lk, at_ms, apdu, hex, sizeof(hex)) == 0) {
            sw = status_word(hex);
            if ((sw & 0xFF00u) == 0x6100u) {
                snprintf(apdu, sizeof(apdu), "%02XC00000%02X", ch, sw & 0xFFu);
                if (csim(lk, at_ms, apdu, hex, sizeof(hex)) != 0) {
                    hex[0] = '\0';
                }
            }
            p = strstr(hex, "5A10");
            if (p != NULL && strlen(p) >= 4u + 32u) {
                memcpy(out->eid, p + 4, 32);
                out->eid[32] = '\0';
                out->eid_known = 1;
            }
        }
    }
    snprintf(apdu, sizeof(apdu), "%02X7080%02X00", ch, ch);
    (void)csim(lk, at_ms, apdu, hex, sizeof(hex));
    return 0;
}

/* ---------------------------------------------------------------- the session */

void ew_cell_cfg_defaults(ew_cell_cfg *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->phys_slot = 0;
    cfg->builtin_slot = 1;
    cfg->detect_ms = 10000u;
    cfg->sim_ms = 10000u;
    cfg->reg_ms = 60000u;
    cfg->at_ms = 1000u;
    cfg->cfun_ms = 5000u;
    cfg->apn = NULL;
    cfg->roaming = 1;
}

void ew_cell_init(ew_cell *c)
{
    memset(c, 0, sizeof(*c));
    c->slot = -1;
}

enum { A_STOP = -1, A_FAIL = 0, A_OK = 1 };

static int at_simple(ew_cell_link *lk, const char *cmd, uint32_t ms)
{
    char resp[96];
    int cme;

    return ew_cell_at(lk, cmd, resp, sizeof(resp), ms, &cme);
}

void ew_cell_radio_off(ew_cell_link *lk, uint32_t cfun_ms)
{
    (void)at_simple(lk, "AT+CFUN=0", cfun_ms);
}

static int slot_now(ew_cell_link *lk, uint32_t at_ms)
{
    char resp[128];
    int cme;

    return ew_cell_at(lk, "AT+ECSIMCFG?", resp, sizeof(resp), at_ms, &cme) == EW_CELL_AT_OK ? ew_cell_parse_simslot(resp) : -1;
}

/* The module on `slot` with its radio on. The slot changes only with the radio off (the module refuses otherwise), and an APN is set in the same window. */
static int use_slot(ew_cell *c, const ew_cell_cfg *cfg, ew_cell_link *lk, int slot)
{
    const int cur = slot_now(lk, cfg->at_ms);
    char cmd[128];

    if (cur != slot || (cfg->apn != NULL && strchr(cfg->apn, '"') == NULL)) {
        if (at_simple(lk, "AT+CFUN=0", cfg->cfun_ms) != EW_CELL_AT_OK) {
            c->cause = EW_CELL_CAUSE_AT;
            return A_FAIL;
        }
        if (lk->wait(lk->ctx, 500u)) {
            return A_STOP;
        }
        if (cur != slot) {
            snprintf(cmd, sizeof(cmd), "AT+ECSIMCFG=SimSlot,%d", slot);
            if (at_simple(lk, cmd, cfg->at_ms) != EW_CELL_AT_OK) {
                (void)at_simple(lk, "AT+CFUN=1", cfg->cfun_ms);
                c->cause = EW_CELL_CAUSE_SLOT;
                return A_FAIL;
            }
        }
        if (cfg->apn != NULL && strchr(cfg->apn, '"') == NULL) {
            snprintf(cmd, sizeof(cmd), "AT+CGDCONT=1,\"IP\",\"%s\"", cfg->apn);
            (void)at_simple(lk, cmd, cfg->at_ms);
        }
        if (lk->wait(lk->ctx, 500u)) {
            return A_STOP;
        }
    }
    if (at_simple(lk, "AT+CFUN=1", cfg->cfun_ms) != EW_CELL_AT_OK) {
        c->cause = EW_CELL_CAUSE_AT;
        return A_FAIL;
    }
    if (cur != slot) {
        if (lk->wait(lk->ctx, 2000u)) {                         /* the card takes a moment after the switch */
            return A_STOP;
        }
        if (slot_now(lk, cfg->at_ms) != slot) {
            c->cause = EW_CELL_CAUSE_SLOT;
            return A_FAIL;
        }
    }
    c->slot = slot;
    return A_OK;
}

/* Waits for the card of the slot the module is on: *sim is what it said last (ready, absent, locked, or unknown when it did not say in time). */
static int wait_sim(const ew_cell_cfg *cfg, ew_cell_link *lk, int *sim)
{
    const uint32_t start = lk->now_ms(lk->ctx);

    for (;;) {
        char resp[64];
        int cme = 0;
        const int st = ew_cell_at(lk, "AT+CPIN?", resp, sizeof(resp), cfg->at_ms, &cme);

        *sim = ew_cell_parse_cpin(resp, st, cme);
        if (*sim != EW_CELL_SIM_UNKNOWN) {
            return A_OK;
        }
        if ((uint32_t)(lk->now_ms(lk->ctx) - start) >= cfg->sim_ms) {
            return A_OK;
        }
        if (lk->wait(lk->ctx, 1000u)) {
            return A_STOP;
        }
    }
}

static int register_net(ew_cell *c, const ew_cell_cfg *cfg, ew_cell_link *lk)
{
    const uint32_t start = lk->now_ms(lk->ctx);

    c->phase = EW_CELL_SEARCHING;
    (void)at_simple(lk, "AT+CEREG=2", cfg->at_ms);
    for (;;) {
        char resp[96];
        int cme, stat = -1;

        if (stopped(lk)) {
            return A_STOP;
        }
        if (ew_cell_at(lk, "AT+CEREG?", resp, sizeof(resp), cfg->at_ms, &cme) == EW_CELL_AT_OK) {
            stat = ew_cell_parse_cereg(resp);
        }
        if (stat == 1) {
            c->roaming = 0;
            return A_OK;
        }
        if (stat == 5 && cfg->roaming) {
            c->roaming = 1;
            return A_OK;
        }
        if (stat == 5) {                                        /* registered, but as a roaming guest and roaming is off: not connected; the radio goes off and the table decides when to look again */
            c->cause = EW_CELL_CAUSE_ROAMING;
            return A_FAIL;
        }
        if (stat == 3) {                                        /* refused is the answer; asking again does not change it */
            c->cause = EW_CELL_CAUSE_DENIED;
            return A_FAIL;
        }
        if ((uint32_t)(lk->now_ms(lk->ctx) - start) >= cfg->reg_ms) {
            c->cause = EW_CELL_CAUSE_TIMEOUT;
            return A_FAIL;
        }
        if (lk->wait(lk->ctx, 1000u)) {
            return A_STOP;
        }
    }
}

/* One try: the physical slot first; the built-in card only when the physical slot has no card (a card the owner put in that the network refuses stays the card). */
static int attempt(ew_cell *c, const ew_cell_cfg *cfg, ew_cell_link *lk)
{
    int sim = EW_CELL_SIM_UNKNOWN, r;

    c->phase = EW_CELL_CHECKING_SIM;
    c->cause = EW_CELL_CAUSE_NONE;
    (void)at_simple(lk, "ATE0", cfg->at_ms);
    r = use_slot(c, cfg, lk, cfg->phys_slot);
    if (r != A_OK) {
        return r;
    }
    r = wait_sim(cfg, lk, &sim);
    if (r != A_OK) {
        return r;
    }
    if (sim == EW_CELL_SIM_ABSENT && cfg->builtin_slot != cfg->phys_slot) {
        r = use_slot(c, cfg, lk, cfg->builtin_slot);
        if (r != A_OK) {
            return r;
        }
        r = wait_sim(cfg, lk, &sim);
        if (r != A_OK) {
            return r;
        }
    }
    if (sim != EW_CELL_SIM_READY) {
        c->cause = EW_CELL_CAUSE_NO_SIM;
        return A_FAIL;
    }
    if (c->slot == cfg->builtin_slot && cfg->builtin_slot != cfg->phys_slot && !c->esim.checked) {
        (void)ew_cell_esim_check(lk, &c->esim, cfg->at_ms);
    }
    return register_net(c, cfg, lk);
}

static int detect(ew_cell *c, const ew_cell_cfg *cfg, ew_cell_link *lk)
{
    const uint32_t start = lk->now_ms(lk->ctx);

    c->phase = EW_CELL_DETECTING;
    for (;;) {
        if (stopped(lk)) {
            return A_STOP;
        }
        const int st = at_simple(lk, "AT", 500u);
        if (st == EW_CELL_AT_OK) {
            return A_OK;
        }
        if ((uint32_t)(lk->now_ms(lk->ctx) - start) >= cfg->detect_ms) {
            return A_FAIL;
        }
        if (st != EW_CELL_AT_TIMEOUT && lk->wait(lk->ctx, 200u)) {      /* an answer that is not OK came at once: do not ask in a tight loop */
            return A_STOP;
        }
    }
}

int ew_cell_run(ew_cell *c, const ew_cell_cfg *cfg, ew_cell_link *lk)
{
    int r;

    if (stopped(lk)) {
        return EW_CELL_RUN_STOPPED;
    }
    if (c->retry_pending) {                                     /* the last session ended inside a back-off: the table still holds, however many sessions there are */
        const int32_t left = (int32_t)(c->retry_at_ms - lk->now_ms(lk->ctx));
        if (left > 0) {
            c->phase = EW_CELL_BACKOFF;
            if (lk->wait(lk->ctx, (uint32_t)left)) {
                return EW_CELL_RUN_STOPPED;
            }
        }
        c->retry_pending = 0;
    }
    r = detect(c, cfg, lk);
    if (r == A_STOP) {
        return EW_CELL_RUN_STOPPED;
    }
    if (r == A_FAIL) {
        c->phase = EW_CELL_ABSENT;
        return EW_CELL_RUN_ABSENT;
    }
    for (;;) {
        r = attempt(c, cfg, lk);
        if (r == A_OK) {
            {
                char resp[96];
                int cme;
                c->carrier[0] = '\0';
                if (ew_cell_at(lk, "AT+COPS?", resp, sizeof(resp), cfg->at_ms, &cme) == EW_CELL_AT_OK) {
                    (void)ew_cell_parse_cops(resp, c->carrier, sizeof(c->carrier));
                }
            }
            c->phase = EW_CELL_UP;
            c->failures = 0;
            c->backoff_ms = 0;
            c->retry_pending = 0;
            return EW_CELL_RUN_UP;
        }
        if (r == A_STOP) {
            return EW_CELL_RUN_STOPPED;
        }
        ++c->failures;
        c->backoff_ms = ew_cell_backoff_ms(c->failures);
        c->retry_at_ms = lk->now_ms(lk->ctx) + c->backoff_ms;
        c->retry_pending = 1;
        c->phase = EW_CELL_BACKOFF;
        ew_cell_radio_off(lk, cfg->cfun_ms);                    /* nothing to search for while it waits */
        if (lk->wait(lk->ctx, c->backoff_ms)) {
            return EW_CELL_RUN_STOPPED;
        }
        c->retry_pending = 0;
    }
}

/* ---------------------------------------------------------------- the module's Ethernet port */

int ew_cell_data_enable(ew_cell_link *lk, uint32_t at_ms)
{
    char resp[128];
    int cme, state = 0;
    const char *p;

    if (ew_cell_at(lk, "AT+ECNETCFG?", resp, sizeof(resp), at_ms, &cme) != EW_CELL_AT_OK || strstr(resp, "\"nat\",1") == NULL) {
        /* the port's own settings (it is a router with a DHCP server for the one host on the UART) are kept by the module: set once, and the module restarts to take them */
        (void)at_simple(lk, "AT+ECPCFG=\"usbCtrl\",1", at_ms);
        (void)at_simple(lk, "AT+ECNETCFG=\"nat\",1,\"192.168.10.2\"", at_ms);
        (void)at_simple(lk, "AT+ECRST", 500u);
        return EW_CELL_DATA_RESET;
    }
    if (ew_cell_at(lk, "AT+ECNETDEVCTL?", resp, sizeof(resp), at_ms, &cme) == EW_CELL_AT_OK) {
        p = strstr(resp, "+ECNETDEVCTL:");
        if (p != NULL) {
            int v[4] = {0, 0, 0, 0}, i;
            p += 13;
            for (i = 0; i < 4; ++i) {
                if (!read_int(&p, &v[i])) {
                    break;
                }
                p = skip_space(p);
                if (*p == ',') {
                    ++p;
                }
            }
            state = v[3];
        }
    }
    if (state == 1) {
        return EW_CELL_DATA_ALREADY;
    }
    return at_simple(lk, "AT+ECNETDEVCTL=2,1,1", 5000u) == EW_CELL_AT_OK ? EW_CELL_DATA_READY : EW_CELL_DATA_FAILED;
}

/* ---------------------------------------------------------------- when the module runs */

int ew_cell_wanted(const ew_cell_want_in *in)
{
    return in->halted == 0 && in->present != 0 && in->radio_on != 0 && in->wifi_ip == 0 && in->wifi_none_coming != 0 && in->unlocked != 0;
}

static uint32_t max_of(uint32_t a, uint32_t b)
{
    return a > b ? a : b;
}

/* The stretches between two looks at the stop request, each as the commands that run in it (at = one command, cf = AT+CFUN, ...); the worst of them, and the board's radio-off after it.
 *   detect's AT answered (500 ms), then ATE0, ECSIMCFG?, CFUN=1, CPIN? (no card), ECSIMCFG? and CFUN=0 for the built-in card .. until use_slot's wait looks:   500 + 4 at + 2 cf
 *   (the same start with a card that is ready: CPIN?, CEREG=2 .. until register_net looks:   500 + 4 at + cf, the shorter one)
 *   after use_slot's wait(500): the slot set, then CFUN=1 refused: that is a failure, and the session turns the radio off itself:   at + 2 cf
 *   after the wait of a retry ((CPIN? .. the built-in card) ECSIMCFG? + CFUN=0 refused, the same:   at + 2 cf
 *   after wait_sim's wait: CPIN?, the eSIM check (open, select, read, get response, close), CEREG=2:   8 at (a retry with ECSIMCFG? first)
 * and what follows a session that ended in UP with no look at the stop request in between (the board has none before it starts the port): the last CEREG? and COPS? of the session, then the module's Ethernet port:
 *   ECNETCFG? ECNETDEVCTL? and the start (5 s) = 2 at + 5 s, or a port that is set up first (ECNETCFG? and 2 settings and ECRST 0.5 s) = 3 at + 0.5 s; so after UP:   2 at + (2 at + 5 s) = 4 at + 5 s, or 2 at + (3 at + 0.5 s) = 5 at + 0.5 s */
uint32_t ew_cell_stop_bound_ms(const ew_cell_cfg *cfg)
{
    const uint32_t at = cfg->at_ms, cf = cfg->cfun_ms;
    uint32_t worst = 500u + 4u * at + 2u * cf;

    worst = max_of(worst, at + 2u * cf);
    worst = max_of(worst, 8u * at);
    worst = max_of(worst, 4u * at + 5000u);
    worst = max_of(worst, 5u * at + 500u);
    return worst + cf;
}
