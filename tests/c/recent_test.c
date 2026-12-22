/*
 * recent-test: what the system remembers of the apps that ran lately (firmware/ew_system/recent.c, the real one), with a system around it that is made here. Commands on stdin, one JSON line each, for tests/test_recent.py:
 *   room <n>                     the shell remembers n apps (0 = none), and everything is forgotten
 *   run <app> <rev>              a run of that app begins (it is in front; nothing is on the screen of its own yet)          chrome <app> <0|1>   1 = the app draws the whole screen, without the frame of the system
 *   draw <hex> <title>           the app shows this
 *   input | place <text> | overlay <0|1>     an input is about to reach it; it says where it is; a page of the system lies on top of it
 *   launch <app> <rev>           what a launch puts on the screen before the app runs: `shown` is null or [app, scene, title, banner held back], and `left` says that no app is in front afterwards
 *   where <app>                  its place            drop <app>
 *   no_memory <0|1>              nothing can be allocated
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include BOARD_HEADER

#include "ew_sys_priv.h"

static ew_system S;
static ew_shell shell;
static ew_app_def defs[8];
static char revs[8][48], ids[8][EW_APP_ID_MAX];
static int broke, overlay, live;
static char shown[2048];

void *ew_alloc(ew_system *s, size_t n) { (void)s; if (broke) { return NULL; } ++live; return calloc(1, n); }
void ew_free(ew_system *s, void *p) { (void)s; if (p != NULL) { --live; } free(p); }
void ew_logf(ew_system *s, const char *fmt, ...) { (void)s; (void)fmt; }
#ifndef ew_overlay_is_open
int ew_overlay_is_open(const ew_system *s) { (void)s; return overlay; }
#endif
void ew_softkeys_clear(ew_system *s) { memset(s->sk_label, 0, sizeof(s->sk_label)); }
void ew_chrome_reset(ew_system *s, const ew_app_def *def) { s->chrome_mode = def->chrome; s->chrome_back = 0; s->chrome_title[0] = '\0'; }
int ew_present_last_ex(ew_system *s, const char *refresh, char *err, size_t cap)
{
    size_t i, n;

    (void)refresh; (void)err; (void)cap;
    n = (size_t)snprintf(shown, sizeof(shown), "[\"%s\", \"", s->fg_def->id);
    for (i = 0; i < s->lastshow_len; ++i) { n += (size_t)snprintf(shown + n, sizeof(shown) - n, "%02x", s->lastshow[i]); }
    snprintf(shown + n, sizeof(shown) - n, "\", \"%s\", %d]", s->chrome_title, s->banner_hold);
    return 1;
}

static ew_app_def *def(const char *id, const char *rev)
{
    unsigned i;

    for (i = 0; i < 8u && ids[i][0] != '\0' && strcmp(ids[i], id) != 0; ++i) { }
    if (i == 8u) { exit(3); }
    if (ids[i][0] == '\0') { snprintf(ids[i], sizeof(ids[i]), "%.*s", (int)sizeof(ids[i]) - 1, id); defs[i].id = ids[i]; defs[i].chrome = EW_CHROME_FULL; }
    if (rev != NULL) { snprintf(revs[i], sizeof(revs[i]), "%s", rev); defs[i].rev = revs[i]; }
    return &defs[i];
}

int main(void)
{
    static char line[4096], a[2048], b[64];
    static uint8_t scene[1024];
    int v = 0;

    shell.recent_apps = 2;
    S.p.shell = &shell;
    while (fgets(line, sizeof(line), stdin) != NULL) {
        int rc = 0;

        line[strcspn(line, "\r\n")] = '\0';
        a[0] = b[0] = '\0';
        snprintf(shown, sizeof(shown), "null");
        if (sscanf(line, "room %d", &v) == 1) { ew_recent_free(&S); shell.recent_apps = (uint8_t)v; }
        else if (sscanf(line, "run %2047s %63s", a, b) == 2) { S.fg_def = def(a, b); S.fg_kind = EW_FG_APP; S.pic_done = 0; S.lastshow_len = 0; ew_chrome_reset(&S, S.fg_def); }
        else if (sscanf(line, "chrome %2047s %d", a, &v) == 2) { def(a, NULL)->chrome = v ? EW_CHROME_FULL + 1 : EW_CHROME_FULL; }
        else if (sscanf(line, "draw %2047s %63s", a, b) == 2) {
            size_t n = 0;
            unsigned x;

            while (n < sizeof(scene) && sscanf(a + 2u * n, "%2x", &x) == 1) { scene[n++] = (uint8_t)x; }
            if (S.lastshow == NULL) { S.lastshow = (uint8_t *)calloc(1, EW_ARG_MAX); ++live; }
            memcpy(S.lastshow, scene, n);
            S.lastshow_len = n;
            snprintf(S.chrome_title, sizeof(S.chrome_title), "%s", b);
        }
        else if (strcmp(line, "input") == 0) { ew_recent_input(&S); }
        else if (sscanf(line, "place %2047s", a) == 1) { rc = ew_recent_set_place(&S, a, strlen(a)); }
        else if (sscanf(line, "overlay %d", &overlay) == 1) { }
        else if (sscanf(line, "no_memory %d", &broke) == 1) { }
        else if (sscanf(line, "launch %2047s %63s", a, b) == 2) { S.fg_def = NULL; S.fg_kind = EW_FG_NONE; ew_recent_show(&S, def(a, b)); }
        else if (sscanf(line, "where %2047s", a) == 1) { snprintf(b, sizeof(b), "%s", ew_recent_place(&S, a)); }
        else if (sscanf(line, "drop %2047s", a) == 1) { ew_recent_drop(&S, a); }
        else { rc = -99; }
        printf("{\"rc\": %d, \"shown\": %s, \"place\": \"%s\", \"left\": %d, \"live\": %d}\n", rc, shown, strncmp(line, "where", 5) == 0 ? b : "", S.fg_def == NULL && S.fg_kind == EW_FG_NONE && S.lastshow_len == 0 && !S.banner_hold, live);
        fflush(stdout);
    }
    ew_recent_free(&S);
    ew_free(&S, S.lastshow);
    return live == 0 ? 0 : 5;
}
