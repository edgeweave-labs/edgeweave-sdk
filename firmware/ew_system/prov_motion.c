/* sense.motion: one reading of the accelerometer (the capability reads a measurement, so it asks for no permission).
 *
 * Only compiled for a board that declares the capability (CAPGATE.toml, docs/design/capability-gating.md). The chip and its power are the board layer's (ew_sysplat.motion): this file only
 * turns one reading into the reply. Nothing is sampled in the background and nothing is streamed, so a device that never asks pays nothing; what an app does with the numbers (pick-up wake,
 * turning the screen) is not decided here. */
#include <string.h>

#include "ew_sys_priv.h"

#if EW_CAP_SENSE_MOTION

size_t ew_prov_motion(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    int x = 0, y = 0, z = 0;
    ncbor_w w;

    (void)args;
    (void)n;
    if (strcmp(method, "read") != 0) {
        return ew_result_not_supported(s, "sense.motion", method);
    }
    if (s->p.motion == NULL || s->p.motion(s->p.ctx, &x, &y, &z) != 0) {
        return ew_result_error(s, "failed: the accelerometer did not answer");
    }
    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, 4);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    ncbor_w_text(&w, "x");
    ncbor_w_int(&w, x);
    ncbor_w_text(&w, "y");
    ncbor_w_int(&w, y);
    ncbor_w_text(&w, "z");
    ncbor_w_int(&w, z);
    return w.overflow ? ew_result_error(s, "too_large") : w.len;
}

#endif
