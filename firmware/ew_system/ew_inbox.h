/* The input queue of the system layer (portable pure code, no time source, no lock: the caller holds ew_lock around every call).
 *
 * One owner of "what waits for the UI task": every input (key, touch, power key, lock request, data) is pushed here by the task that saw it and popped by the UI task. The queue is a ring of EW_INBOX events.
 *
 * Moves are coalesced. A finger on the panel produces a touch move every few milliseconds; while the UI task is busy (a Lua turn, a refresh of the panel that takes a second) they pile up, and every stale one
 * would then run a Lua turn and a redraw for a position the finger left long ago, one panel refresh after the other. A move that comes right behind a move (nothing else was queued between them, so
 * nothing observed the first one) replaces it: the queue keeps only the latest position of the contact. Down, up, tap and every other event are never merged or reordered. Because the replacement happens
 * when the event is pushed, a long stall cannot fill the ring with moves and push the "up" out (a full ring drops the new event). */
#ifndef EW_INBOX_H
#define EW_INBOX_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EW_INBOX 96                      /* a tap is three events (down, up, tap): 96 hold a burst of 30 keys that came in while the panel was busy (typing on the on-screen keyboard); 48 held 16 */

enum { EW_EV_KEY = 1, EW_EV_TOUCH, EW_EV_DATA, EW_EV_HUB, EW_EV_LOCK, EW_EV_POWER_CLICK, EW_EV_POWER_WAKE, EW_EV_LOCK_REDRAW, EW_EV_NET, EW_EV_SYNC, EW_EV_REMOTE, EW_EV_LOCK_CLOCK, EW_EV_CHARGE };
#define EW_TOUCH_TAP 1
#define EW_TOUCH_DOWN 2
#define EW_TOUCH_UP 4
#define EW_TOUCH_MOVE 3                   /* touch kind (contract TouchKind): 1 tap, 2 down, 3 move, 4 up */

typedef struct {
    uint8_t type;
    uint8_t code;                        /* key event code */
    int8_t pkey;
    uint8_t kind;                        /* touch kind */
    int16_t x, y;
    uint32_t t;
    uint8_t vlen;
    char cap[12];
    char name[12];
    uint8_t val[24];
} ew_ev;

typedef struct {
    ew_ev q[EW_INBOX];
    unsigned head, tail;
    unsigned coalesced;                  /* how many moves were replaced by a newer one since the start (for the log and the tests) */
    unsigned dropped;                    /* how many events were lost because the ring was full */
} ew_inbox;

void ew_inbox_init(ew_inbox *b);
/* Queue an event. Returns 1 = queued, 2 = queued in place of the move before it, 0 = dropped (the ring is full: events are best effort). */
int ew_inbox_push(ew_inbox *b, const ew_ev *e);
/* Take the oldest event. Returns 1, or 0 when the queue is empty. */
int ew_inbox_pop(ew_inbox *b, ew_ev *out);
int ew_inbox_empty(const ew_inbox *b);
unsigned ew_inbox_count(const ew_inbox *b);

#ifdef __cplusplus
}
#endif

#endif
