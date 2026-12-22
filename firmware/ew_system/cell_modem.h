/* The generic part of a cellular module on a UART (portable, pure: the board gives bytes, a clock and a way to wait; nothing here knows a pin, a task or a library).
 *
 * What a board has to supply is `ew_cell_link`: send text to the module, receive text from it, read the clock, wait (a wait that a stop request cuts short). Everything else about the module is here, so that a
 * second product with the same module (or one like it) does not write it again and so that a host test can play whole sessions against a fake module:
 *   - the AT channel: send a command, collect the reply up to its final line (OK, ERROR, +CME ERROR: n), tell a timeout from a dead link;
 *   - the session: find the module, choose the SIM slot (the physical slot first, the built-in card only when the physical slot has no card), register, and when registration fails (refused, no card, no signal in time)
 *     wait by the back-off table and try again; the module's radio is off while it waits;
 *   - the read-only eSIM check of the built-in card;
 *   - enabling the module's Ethernet port (the board then runs its own handshake and gives the stack its network interface);
 *   - ew_cell_wanted: the one rule that says when the module may run at all (Wi-Fi first: 4G is the way out only when Wi-Fi is not).
 * The order of the networks for a request (Wi-Fi, 4G, the host's) is not here: it is net_route.c, once.
 *
 * What is never sent: anything that writes to a card or switches an eSIM profile, and anything that asks for the identity of a card (its ICCID, IMSI or number): the code has no such command, and so there is nothing
 * that could reach a log. The eSIM check reads whether the built-in card is an eUICC and its EID, through a logical channel (the card the network uses is not touched). */
#ifndef EW_CELL_MODEM_H
#define EW_CELL_MODEM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- the back-off: the wait before the n-th try after n failures in a row, as a table (data) and one function. The last entry is the cap: never a try more often than that. */
#define EW_CELL_BACKOFF_CAP_MS 3600000u
unsigned ew_cell_backoff_count(void);
uint32_t ew_cell_backoff_entry(unsigned i);
uint32_t ew_cell_backoff_ms(unsigned failures);       /* failures 1 or more */

/* ---- the link the board gives */
typedef struct {
    void *ctx;
    int (*write)(void *ctx, const char *text, size_t n);                  /* one AT command (text with its closing carriage return) in one piece; 0 = sent */
    int (*read)(void *ctx, char *buf, size_t cap, uint32_t timeout_ms);   /* AT text from the module: > 0 bytes, 0 = nothing came in time, < 0 = the link is gone */
    uint32_t (*now_ms)(void *ctx);                                         /* a clock that does not stop while the code waits */
    int (*wait)(void *ctx, uint32_t ms);                                   /* sleeps; returns non-zero when a stop was asked (the sleep ends then) */
    int (*stop)(void *ctx);                                                /* non-zero: the session is asked to end (Wi-Fi came back, the radio went off) */
    int unsure;                                                            /* the AT channel's own, the board starts it at 0 with the link: a command timed out, and its answer may still come (cell_modem.c, find_place) */
} ew_cell_link;

/* ---- the AT channel */
enum { EW_CELL_AT_OK = 0, EW_CELL_AT_ERROR, EW_CELL_AT_CME, EW_CELL_AT_TIMEOUT, EW_CELL_AT_LINK };
/* Sends cmd (without its carriage return), collects text into resp (cap bytes, always ended; text past cap is dropped) until the final line. After a command that timed out, the next one first waits until what is still owed cannot be taken for its answer (one more AT is sent for that), within its own timeout_ms. Returns EW_CELL_AT_*; *cme is the number of a +CME ERROR (else 0). */
int ew_cell_at(ew_cell_link *lk, const char *cmd, char *resp, size_t cap, uint32_t timeout_ms, int *cme);

/* ---- what the module's answers say */
enum { EW_CELL_SIM_UNKNOWN = 0, EW_CELL_SIM_READY, EW_CELL_SIM_ABSENT, EW_CELL_SIM_LOCKED };
int ew_cell_parse_cpin(const char *resp, int at_status, int cme);          /* EW_CELL_SIM_*, from the reply to AT+CPIN? */
int ew_cell_parse_cereg(const char *resp);                                  /* the registration status (0..5, 1 and 5 are registered, 3 is refused), -1 = not found */
int ew_cell_parse_simslot(const char *resp);                                /* the slot number the module reports, -1 = not found */
int ew_cell_parse_cops(const char *resp, char *out, size_t cap);            /* the operator name of +COPS: <mode>,<format>,"<name>"[,<act>]: its length, 0 = none (not registered) */

/* ---- the eSIM check (read only) */
typedef struct {
    int checked;                       /* 1 once the check ran */
    int is_euicc;                      /* 1 yes, 0 no, -1 the module would not say */
    int eid_known;
    char eid[33];                      /* 32 hex digits; the owner's number: the board does not log it */
} ew_cell_esim;
/* 0 = the check ran (see out), -1 = it could not even begin (the module's answer to the first command was an AT failure: out->is_euicc stays -1). */
int ew_cell_esim_check(ew_cell_link *lk, ew_cell_esim *out, uint32_t at_ms);

/* ---- the session */
typedef struct {
    int phys_slot;                     /* the slot number of the physical card holder */
    int builtin_slot;                  /* the slot number of the built-in card */
    uint32_t detect_ms;                /* how long a module may take to answer AT after power */
    uint32_t sim_ms;                   /* how long a card may take to say ready */
    uint32_t reg_ms;                   /* how long the network may take to register */
    uint32_t at_ms;                    /* the time one AT command may take */
    uint32_t cfun_ms;                  /* the time AT+CFUN may take */
    const char *apn;                   /* NULL: the module's and the network's default */
    int roaming;                       /* 1 (the default): a registration as roaming (status 5) counts as connected, like the home network (status 1). 0: it counts as not connected, the radio goes off and the back-off table applies */
} ew_cell_cfg;
void ew_cell_cfg_defaults(ew_cell_cfg *cfg);

enum { EW_CELL_OFF = 0, EW_CELL_DETECTING, EW_CELL_CHECKING_SIM, EW_CELL_SEARCHING, EW_CELL_UP, EW_CELL_BACKOFF, EW_CELL_ABSENT };
enum { EW_CELL_CAUSE_NONE = 0, EW_CELL_CAUSE_NO_SIM, EW_CELL_CAUSE_DENIED, EW_CELL_CAUSE_TIMEOUT, EW_CELL_CAUSE_SLOT, EW_CELL_CAUSE_AT, EW_CELL_CAUSE_ROAMING };
enum { EW_CELL_RUN_UP = 0, EW_CELL_RUN_STOPPED, EW_CELL_RUN_ABSENT };

#define EW_CELL_CARRIER_MAX 32

typedef struct {
    int phase;                         /* EW_CELL_*: what the session is doing; read by the board for its log and its status */
    int slot;                          /* the slot the module is on */
    int cause;                         /* EW_CELL_CAUSE_*: why the last try failed */
    unsigned failures;                 /* failed tries in a row: 0 after a success */
    uint32_t backoff_ms;               /* the wait that follows the last failure */
    uint32_t retry_at_ms;              /* the clock time before which no try may begin (the back-off counted from the last failure: it survives a stop and a new session) */
    int retry_pending;
    int roaming;                       /* the network it registered on is a roaming one (status 5); meaningful while UP */
    char carrier[EW_CELL_CARRIER_MAX]; /* the operator's name (AT+COPS?), empty when the module did not say; meaningful while UP. An operator is not a card's identity */
    ew_cell_esim esim;                 /* the check of the built-in card, made once */
} ew_cell;

void ew_cell_init(ew_cell *c);
/* Runs a session: detect the module, wait out a back-off that is still running, then try until it is registered. Blocks (through link->wait and link->read).
 * EW_CELL_RUN_UP: registered (c->slot says on which card). EW_CELL_RUN_STOPPED: link->stop asked to end it (the failures and the back-off are kept, so the next session does not try earlier than the table allows).
 * EW_CELL_RUN_ABSENT: no answer to AT within detect_ms: no module (the board leaves the capability out). */
int ew_cell_run(ew_cell *c, const ew_cell_cfg *cfg, ew_cell_link *lk);
/* The module's radio off (AT+CFUN=0): what the session does while it waits, and what the board does when it stops 4G. */
void ew_cell_radio_off(ew_cell_link *lk, uint32_t cfun_ms);

/* ---- the module's Ethernet port: after registration, before the board's own handshake */
enum { EW_CELL_DATA_READY = 0, EW_CELL_DATA_RESET = 1, EW_CELL_DATA_ALREADY = 2, EW_CELL_DATA_FAILED = -1 };
/* READY: the port was switched on just now (the board runs the handshake the module expects). ALREADY: it was on (no handshake: the module is past it). RESET: the module's network settings were wrong and are fixed,
 * and the module is resetting itself (the board starts again from the session). */
int ew_cell_data_enable(ew_cell_link *lk, uint32_t at_ms);

/* ---- how long ending it takes
 * The longest time from the moment a stop is asked (link->stop turns non-zero) until the module's radio is off: the longest stretch of commands in a session that has no look at the stop request in it (an AT
 * command in flight is answered or times out first; the session's own radio-off after a failed step counts), the module's Ethernet port setup (ew_cell_data_enable, which is not interruptible either), and then the
 * radio-off the board does once the session has returned. A board that waits for 4G to stop waits at least this long, and has an answer when it is over: the wait is not a guess. */
uint32_t ew_cell_stop_bound_ms(const ew_cell_cfg *cfg);

/* ---- when the module runs */
typedef struct {
    int present;                       /* a module answered (the board's one fact from the session) */
    int radio_on;                      /* the power loop's radio is on (a sync window, or the device in use) */
    int wifi_ip;                       /* Wi-Fi has an IP */
    int wifi_none_coming;              /* Wi-Fi has concluded that no IP is coming (nothing known in range, or every known network tried and failed) */
    int unlocked;                      /* somebody is using the device: a net.http request can come (a locked device's windows only talk to the Hub, which 4G does not reach) */
    int halted;                        /* the board ended 4G for good (the device is powering off): once true it is never true-to-false, and nothing else in this struct can make 4G run again */
} ew_cell_want_in;
int ew_cell_wanted(const ew_cell_want_in *in);

#ifdef __cplusplus
}
#endif
#endif
