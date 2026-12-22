/* The block of the running app (EW_SESSION_FIELDS, ew_sys_priv.h) put aside while another app runs in the same fields: its Lua state stays alive and is not run until the block is put back.
 * Two users: the overlay (overlay.c: for as long as it is open) and the widget pass (widget_pass.c: for one app that publishes its snapshot behind the home screen).
 *
 * The copies are made under the lock: the input task reads s->rt there (it aborts the running app), and it must see either the old running app or the new one, never half of a swap. */
#include <string.h>

#include "ew_sys_priv.h"

#define SESS(s) ((void *)&(s)->lastshow)      /* lastshow is the first field of EW_SESSION_FIELDS */

_Static_assert(offsetof(ew_sess, lastshow) == 0, "lastshow has to be the first field of the session block");
_Static_assert(offsetof(struct ew_system, next_launch) - offsetof(struct ew_system, lastshow) == sizeof(ew_sess), "the running-app block of ew_system and ew_sess have to be the same size");

/* The running app goes to `out`, the running app becomes an empty slot. What the new one sends to the Hub carries a generation of its own; the returned one belongs to `out`. */
uint32_t ew_sess_park(ew_system *s, ew_sess *out)
{
    ew_lock(s);
    memcpy(out, SESS(s), sizeof(*out));
    memset(SESS(s), 0, sizeof(*out));
    ew_unlock(s);
    return s->fg_gen++;
}

/* The app in the slot is stopped (ew_fg_stop): what it still holds is freed and the parked app is the running app again. */
void ew_sess_unpark(ew_system *s, const ew_sess *parked, uint32_t gen)
{
    unsigned i;

    ew_free(s, s->store);
    ew_free(s, s->lastshow);
    for (i = 0; i < 2; ++i) {
        ew_free(s, s->loaded[i]);
    }
    ew_lock(s);
    memcpy(SESS(s), parked, sizeof(*parked));
    ew_unlock(s);
    s->fg_gen = gen;
}

/* running -> out, in -> running, as one step */
void ew_sess_swap(ew_system *s, ew_sess *out, const ew_sess *in)
{
    ew_lock(s);
    memcpy(out, SESS(s), sizeof(*out));
    memcpy(SESS(s), in, sizeof(*in));
    ew_unlock(s);
}
