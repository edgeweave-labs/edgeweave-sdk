#define _POSIX_C_SOURCE 200809L
/*
 * rescue-test: when the rescue combo switches to the factory image. The real rescue.c with the system layer's real struct, on a clock the test sets; what it calls of the rest is counted here.
 * Commands on stdin, one JSON line each for tests/test_ew_rescue.py:
 *   boot <ms>          a new system that booted at this now_ms (the shell: the combo is taken for the first 10 s and needs a hold of 5 s)
 *   now <ms>           the clock
 *   down, up           the input task: the rescue key goes down or up, at the time the clock says
 *   other              the input task: another key goes down
 *   step               the ui task looks at the hold (ew_rescue_step), now
 *   late <ms>          the ui task looks at the hold as its step does: the step began <ms> ago and was busy since (it took the time when it began)
 *   quit
 * Every line: how often the factory image was asked for, whether a hold is being counted, and how long the ui task would wait.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ew_sys_priv.h"

#define KEY 5

static ew_system S;
static ew_shell SHELL;
static uint32_t clock_ms;
static unsigned rescues;

static uint32_t p_now(void *c) { (void)c; return clock_ms; }
void ew_logf(ew_system *s, const char *fmt, ...) { (void)s; (void)fmt; }
void ew_fg_stop(ew_system *s) { (void)s; }
int ew_show_text(ew_system *s, const char *title, const char *line) { (void)s; (void)title; (void)line; return 0; }
int node_request_rescue(node *n) { (void)n; ++rescues; return 0; }

int main(void)
{
    char line[64];

    SHELL.keys.nkeys = 6;
    SHELL.keys.rescue_pkey = KEY;
    SHELL.keys.rescue_window_ms = 10000u;
    SHELL.keys.rescue_hold_ms = 5000u;
    while (fgets(line, sizeof(line), stdin) != NULL) {
        unsigned long v = 0ul;
        char cmd[16] = "";

        (void)sscanf(line, "%15s %lu", cmd, &v);
        if (!strcmp(cmd, "boot")) {
            memset(&S, 0, sizeof(S));
            S.p.shell = &SHELL;
            S.p.now_ms = p_now;
            clock_ms = (uint32_t)v;
            S.boot_ms = clock_ms;
            rescues = 0u;
        } else if (!strcmp(cmd, "now")) {
            clock_ms = (uint32_t)v;
        } else if (!strcmp(cmd, "down")) {
            ew_rescue_key(&S, KEY, EW_KEY_DOWN, clock_ms);
        } else if (!strcmp(cmd, "up")) {
            ew_rescue_key(&S, KEY, EW_KEY_UP, clock_ms);
        } else if (!strcmp(cmd, "other")) {
            ew_rescue_key(&S, KEY - 1, EW_KEY_DOWN, clock_ms);
        } else if (!strcmp(cmd, "step")) {
            ew_rescue_step(&S, clock_ms);
        } else if (!strcmp(cmd, "late")) {
            ew_rescue_step(&S, clock_ms - (uint32_t)v);
        } else {
            break;
        }
        printf("{\"rescues\":%u,\"held\":%d,\"wait\":%d}\n", rescues, S.vold_t != 0u, ew_rescue_wait_ms(&S, clock_ms));
        fflush(stdout);
    }
    return 0;
}
