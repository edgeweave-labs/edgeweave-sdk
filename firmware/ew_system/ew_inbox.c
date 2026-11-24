#include <string.h>

#include "ew_inbox.h"

static int is_move(const ew_ev *e)
{
    return e->type == EW_EV_TOUCH && e->kind == EW_TOUCH_MOVE;
}

void ew_inbox_init(ew_inbox *b)
{
    memset(b, 0, sizeof(*b));
}

int ew_inbox_empty(const ew_inbox *b)
{
    return b->head == b->tail;
}

unsigned ew_inbox_count(const ew_inbox *b)
{
    return (b->tail + EW_INBOX - b->head) % EW_INBOX;
}

int ew_inbox_push(ew_inbox *b, const ew_ev *e)
{
    const unsigned next = (b->tail + 1u) % EW_INBOX;

    if (is_move(e) && b->head != b->tail) {
        ew_ev *last = &b->q[(b->tail + EW_INBOX - 1u) % EW_INBOX];

        if (is_move(last)) {                 /* nothing came between the two: the older position is of no use to anybody */
            *last = *e;
            ++b->coalesced;
            return 2;
        }
    }
    if (next == b->head) {
        ++b->dropped;
        return 0;
    }
    b->q[b->tail] = *e;
    b->tail = next;
    return 1;
}

int ew_inbox_pop(ew_inbox *b, ew_ev *out)
{
    if (b->head == b->tail) {
        return 0;
    }
    *out = b->q[b->head];
    b->head = (b->head + 1u) % EW_INBOX;
    return 1;
}
