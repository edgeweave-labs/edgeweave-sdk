/* What the system remembers of the apps that ran lately, in RAM until the next boot: the last main picture of each, and the place an app says it is at.
 *
 * The picture. Starting an app takes 0.3 to 3 s (its Lua state, its files, its data, what it borrows) and none of that is a reason for the screen to stand still: the first thing a launch does is to show
 * the picture the app had the last time (ew_recent_show), or, for an app that has not run since the boot, its frame (status bar and title row) with nothing in it. The app then starts while the panel moves, and its
 * own first picture replaces this one; where they are the same nothing moves. The picture is the scene as the app sent it, so the clock, the connection and the battery around it are those of now.
 * It is the app's main page and not the page where the user left it, because an app starts at its main page: the scene that was on the screen when the first input of the run reached the app. An app that keeps its place
 * starts where it was: its picture is the one on the screen when it said so (it calls sys.app.place after it has drawn the page, and not for something that lies on top of one, like a menu).
 *
 * The place (sys.app.place). An app that is put aside is stopped, and starts again at its beginning. An app that says where it is (a short text of its own) gets that text back at its next start as weave.settings.place,
 * and the HOME key treats a home app that does so as one that stays: with home already in front the key is a `foreground` with the reason "home" (go to your first page) and not a new start.
 *
 * How many apps are remembered is the shell's number (ew_shell.recent_apps, 0 = none): the least recently used one gives its place up. */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

static ew_recent *find(ew_system *s, const char *id)
{
    unsigned i;

    for (i = 0; s->recent != NULL && i < s->p.shell->recent_apps; ++i) {
        if (s->recent[i].id[0] != '\0' && strcmp(s->recent[i].id, id) == 0) {
            return &s->recent[i];
        }
    }
    return NULL;
}

static void clear(ew_system *s, ew_recent *r)
{
    ew_free(s, r->scene);
    memset(r, 0, sizeof(*r));
}

/* The entry of this app; a new one takes a free slot or the one that was used longest ago. NULL = nothing is remembered on this device. */
static ew_recent *entry(ew_system *s, const char *id)
{
    const unsigned n = s->p.shell->recent_apps;
    ew_recent *r = find(s, id);
    unsigned i;

    if (r == NULL && n > 0u) {
        if (s->recent == NULL) {
            s->recent = (ew_recent *)ew_alloc(s, n * sizeof(ew_recent));
            if (s->recent == NULL) {
                return NULL;
            }
            memset(s->recent, 0, n * sizeof(ew_recent));
        }
        r = &s->recent[0];
        for (i = 0; i < n && r->id[0] != '\0'; ++i) {
            if (s->recent[i].id[0] == '\0' || (int32_t)(s->recent[i].used - r->used) < 0) {
                r = &s->recent[i];
            }
        }
        clear(s, r);
        snprintf(r->id, sizeof(r->id), "%s", id);
    }
    if (r != NULL) {
        r->used = ++s->recent_seq;
    }
    return r;
}

static int remembers(const ew_system *s)
{
    return s->p.shell->recent_apps > 0u && s->fg_kind == EW_FG_APP && s->fg_def != NULL && !s->pass_run && !ew_overlay_is_open((ew_system *)s) && strcmp(s->fg_def->id, EW_LOCK_APP_ID) != 0;
}

/* Keep what is on the screen as this app's picture. */
static void keep(ew_system *s)
{
    ew_recent *r;
    uint8_t *mem;

    if (s->lastshow == NULL || s->lastshow_len == 0 || (r = entry(s, s->fg_def->id)) == NULL) {
        return;
    }
    if (r->scene == NULL || r->scene_len != s->lastshow_len) {
        mem = (uint8_t *)ew_alloc(s, s->lastshow_len);
        if (mem == NULL) {
            return;                                  /* no room: the older picture, or the empty frame, does */
        }
        ew_free(s, r->scene);
        r->scene = mem;
        r->scene_len = s->lastshow_len;
    }
    memcpy(r->scene, s->lastshow, s->lastshow_len);
    snprintf(r->rev, sizeof(r->rev), "%s", s->fg_def->rev);
    r->mode = s->chrome_mode;
    r->back = s->chrome_back;
    memcpy(r->title, s->chrome_title, sizeof(r->title));
    memcpy(r->sk_label, s->sk_label, sizeof(r->sk_label));
}

void ew_recent_input(ew_system *s)
{
    if (!s->pic_done && remembers(s)) {
        s->pic_done = 1;
        keep(s);
    }
}

/* The picture of `def` before the app itself runs. Nothing of it stays: the app starts from a clean session (start_app). */
void ew_recent_show(ew_system *s, const ew_app_def *def)
{
    /* { scene = { background = "white", elements = {} } }: the chrome is drawn in black on white */
    static const uint8_t EMPTY[] = {0xA1, 0x65, 's', 'c', 'e', 'n', 'e', 0xA2, 0x6A, 'b', 'a', 'c', 'k', 'g', 'r', 'o', 'u', 'n', 'd', 0x65, 'w', 'h', 'i', 't', 'e',
                                    0x68, 'e', 'l', 'e', 'm', 'e', 'n', 't', 's', 0x80};
    const ew_recent *r = find(s, def->id);
    const uint8_t *src = EMPTY;
    char why[96];
    int shown;
    size_t n = sizeof(EMPTY);

    if (s->p.shell->recent_apps == 0u || strcmp(def->id, EW_LOCK_APP_ID) == 0) {
        return;
    }
    if (r != NULL && r->scene != NULL && strcmp(r->rev, def->rev) == 0) {
        src = r->scene;
        n = r->scene_len;
    } else {
        r = NULL;
    }
    if (r == NULL && def->chrome != EW_CHROME_FULL) {
        return;                                      /* no picture and no frame of the system's either: there is nothing to show */
    }
    if (s->lastshow == NULL) {
        s->lastshow = (uint8_t *)ew_alloc(s, EW_ARG_MAX);
        if (s->lastshow == NULL) {
            return;
        }
    }
    ew_chrome_reset(s, def);
    s->fg_def = def;
    s->fg_kind = EW_FG_APP;
    if (r != NULL) {
        s->chrome_mode = r->mode;
        s->chrome_back = r->back;
        memcpy(s->chrome_title, r->title, sizeof(s->chrome_title));
        memcpy(s->sk_label, r->sk_label, sizeof(s->sk_label));
    }
    memcpy(s->lastshow, src, n);
    s->lastshow_len = n;
    s->banner_hold = 1;                              /* a line for the top of the screen belongs to the app's own picture, it is shown once */
    s->pic_no = ++s->marks;
    shown = ew_present_last_ex(s, NULL, why, sizeof(why));
    s->launch_mark = shown == 1 ? s->pic_no : 0u;
    s->banner_hold = 0;
    s->lastshow_len = 0;
    ew_softkeys_clear(s);
    s->fg_def = NULL;
    s->fg_kind = EW_FG_NONE;
    ew_logf(s, "launch picture of %s: %s%s%s", def->id, r != NULL ? "the last one" : "its empty frame", shown == 1 ? "" : ", not shown: ", shown == 1 ? "" : why);
}

const char *ew_recent_place(ew_system *s, const char *id)
{
    const ew_recent *r = find(s, id);
    return r != NULL ? r->place : "";
}

int ew_recent_set_place(ew_system *s, const char *place, size_t n)
{
    ew_recent *r;

    if (!remembers(s) || n >= sizeof(r->place) || (r = entry(s, s->fg_def->id)) == NULL) {
        return -1;
    }
    memcpy(r->place, place, n);
    r->place[n] = '\0';
    s->pic_done = 1;
    keep(s);
    return 0;
}

void ew_recent_drop(ew_system *s, const char *id)
{
    ew_recent *r = find(s, id);

    if (r != NULL) {
        clear(s, r);
    }
}

void ew_recent_free(ew_system *s)
{
    unsigned i;

    for (i = 0; s->recent != NULL && i < s->p.shell->recent_apps; ++i) {
        clear(s, &s->recent[i]);
    }
    ew_free(s, s->recent);
    s->recent = NULL;
}
