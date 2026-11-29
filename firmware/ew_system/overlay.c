/* sys.overlay: a second app, in its own Lua state, drawn over the foreground app.
 *
 * Only compiled for a board that declares the capability (CAPGATE.toml, docs/design/capability-gating.md).
 *
 * How it is built. The system layer runs one app at a time: the fields of EW_SESSION_FIELDS (ew_sys_priv.h) are "the running app". An overlay does not need a second copy of the app host:
 * while it is open the foreground app is *parked* (its block of fields copied to `ovl.parked`; its Lua state stays alive and is not run) and the overlay is started in the same fields, so every
 * provider, the permission check, the Hub binding and the call routing work for it as they do for any app. Closing stops the overlay, copies the block back and draws the foreground again.
 * What is the system's and not an app's (the input queue, the notices, the widgets, the catalogue, the settings) is shared and not copied.
 *
 * Three things keep this simple and safe:
 *   - The overlay never draws with display.scene. `sys.overlay.show` keeps the overlay's elements (`ovl.scene`); scene_compose.c appends them to the foreground scene every time the system draws
 *     the foreground (an overlay change, a new minute...), and the node's own refresh decision then refreshes only the rectangle that changed. To compose, inspect or capture, the foreground block is put
 *     back for a moment (ew_overlay_with_foreground) so that the code that knows the chrome and the last scene reads its own fields.
 *   - While an overlay is open every input goes to it (touch, the side key) or to the system (HOME, the close key, lock); the foreground app gets nothing and does not redraw.
 *   - The catalogue of apps, the lock and a launch request of the overlay close it first, so a parked app is never left pointing into something that changed.
 * What the foreground app loses: remote calls it had in flight when the overlay opened are dropped (their replies carry the old generation), and its subscriptions to the Hub are made again when it
 * comes back. An overlay is a few seconds of someone's attention, not a background task. */
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

#if EW_CAP_SYS_OVERLAY

#define SESS(s) ((void *)&(s)->lastshow)      /* lastshow is the first field of EW_SESSION_FIELDS */

_Static_assert(offsetof(ew_sess, lastshow) == 0, "lastshow has to be the first field of the session block");
_Static_assert(offsetof(struct ew_system, next_launch) - offsetof(struct ew_system, lastshow) == sizeof(ew_sess), "the running-app block of ew_system and ew_sess have to be the same size");

static const char *const k_btn[] = {"", "down", "up", "click", "long"};
static const char *const k_touch[] = {"", "tap", "down", "move", "up"};

/* The copies are made under the lock: the input task reads s->rt there (HOME aborts the running app), and it must see either the old running app or the new one, never half of a swap. */
static void sess_load(ew_system *s, const ew_sess *src)
{
    ew_lock(s);
    memcpy(SESS(s), src, sizeof(*src));
    ew_unlock(s);
}

/* parked -> scratch -> running, and back, as one step each */
static void sess_swap(ew_system *s, ew_sess *out, const ew_sess *in)
{
    ew_lock(s);
    memcpy(out, SESS(s), sizeof(*out));
    memcpy(SESS(s), in, sizeof(*in));
    ew_unlock(s);
}

int ew_overlay_is_open(const ew_system *s)
{
    return s->ovl.open;
}

static const ew_cap *overlay_cap(const ew_system *s)
{
    unsigned i;

    for (i = 0; i < s->nlcaps; ++i) {
        if (strcmp(s->lcaps[i].kind, "sys.overlay") == 0) {
            return &s->lcaps[i];
        }
    }
    return NULL;
}

/* ---- open and close */

int ew_overlay_open(ew_system *s, const char *app_id, const char *mode)
{
    const ew_app_def *def;
    ew_sess *parked, *scratch;
    uint8_t launch[EW_LAUNCH_MAX];
    ncbor_w w;

    if (s->ovl.open || s->ovl.closing || s->fg_kind != EW_FG_APP || s->fg_def == NULL || s->standby || s->lock_req || s->pass_active || strcmp(s->fg_def->id, EW_LOCK_APP_ID) == 0) {
        ew_logf(s, "overlay: cannot open one now");
        return -1;
    }
    def = ew_app_find(s, app_id);
    if (def == NULL) {
        ew_logf(s, "overlay: no app %s", app_id);
        return -1;
    }
    parked = (ew_sess *)ew_alloc(s, sizeof(ew_sess));
    scratch = (ew_sess *)ew_alloc(s, sizeof(ew_sess));
    if (parked == NULL || scratch == NULL) {
        ew_free(s, parked);
        ew_free(s, scratch);
        ew_logf(s, "overlay: not enough memory");
        return -1;
    }
    ncbor_w_init(&w, launch, sizeof(launch));
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "mode");
    ncbor_w_text(&w, mode != NULL && mode[0] != '\0' ? mode : "overlay");
    if (w.overflow) {
        ew_free(s, parked);
        ew_free(s, scratch);
        return -1;
    }
    ew_camera_drop(s);                                 /* so does a camera shot: the camera belongs to the app that is running */
    ew_mic_drop(s);                                    /* a recording of the foreground app stops here: the microphone belongs to the app that is running (its blobs stay with it) */
    memset(scratch, 0, sizeof(*scratch));
    sess_swap(s, parked, scratch);                     /* the foreground app is parked: its Lua state is kept, nothing runs it until the overlay is closed; the running app is an empty slot for the overlay */
    s->ovl.parked = parked;
    s->ovl.scratch = scratch;
    s->ovl.parked_gen = s->fg_gen;
    ++s->fg_gen;                                       /* the overlay's calls to the Hub carry a generation of their own */
    s->ovl.open = 1;
    s->ovl.n = 0;
    s->ovl.scene_len = 0;
    s->ovl.close_req = 0;
    s->ovl.notice[0] = '\0';
    memcpy(s->next_launch, launch, w.len);
    s->next_launch_len = w.len;
    s->fg_reason = "overlay";
    ew_fg_start_overlay(s, def);                       /* a failure inside closes the overlay again (fgapp.c fail_app) */
    if (s->ovl.open) {
        ew_logf(s, "overlay opened: %s over %s", def->id, s->ovl.parked->fg_def != NULL ? s->ovl.parked->fg_def->id : "?");
    }
    return s->ovl.open ? 0 : -1;
}

void ew_overlay_close(ew_system *s, const char *why)
{
    unsigned i;

    if (!s->ovl.open || s->ovl.closing) {
        return;
    }
    s->ovl.closing = 1;
    if (s->rt != NULL && s->fail[0] == '\0' && ew_apphost_subscribed_data(s, "sys.overlay", "closed")) {   /* tell the overlay once, so it can save its state */
        const ew_cap *cap = overlay_cap(s);
        uint8_t buf[32];
        ncbor_w w;

        ncbor_w_init(&w, buf, sizeof(buf));
        ncbor_w_map(&w, 1);
        ncbor_w_text(&w, "why");
        ncbor_w_text(&w, why);
        if (cap != NULL && !w.overflow) {
            rt_clear_abort(s->rt);                     /* a HOME that aborted a busy turn: the overlay is idle now, this turn has to run through */
            ew_apphost_deliver_data(s, cap, "closed", buf, w.len);
            ew_apphost_drop_pending(s);                /* what it asked for in that turn is not done (a store write was taken when it was sent) */
        }
    }
    ew_fg_stop(s);                                     /* the overlay's store is written, its Lua state freed, its Hub binding released (this bumps fg_gen) */
    ew_free(s, s->store);
    ew_free(s, s->lastshow);
    for (i = 0; i < 2; ++i) {
        ew_free(s, s->loaded[i]);
    }
    sess_load(s, s->ovl.parked);                       /* the foreground app is the running app again */
    s->fg_gen = s->ovl.parked_gen;
    ew_free(s, s->ovl.parked);
    ew_free(s, s->ovl.scratch);
    ew_free(s, s->ovl.scene);
    s->ovl.parked = NULL;
    s->ovl.scratch = NULL;
    s->ovl.scene = NULL;
    s->ovl.scene_len = 0;
    s->ovl.n = 0;
    s->ovl.open = 0;
    s->ovl.close_req = 0;
    s->ovl.open_req = 0;
    s->ovl.closing = 0;
    ew_logf(s, "overlay closed: %s", why);
    if (strcmp(why, "app") == 0 && s->ovl.notice[0] != '\0') {
        s->banner_slim = 0;
        snprintf(s->banner, sizeof(s->banner), "%s", s->ovl.notice);       /* the redraw below puts it at the top of the foreground; the draw after that does not have it */
    }
    s->ovl.notice[0] = '\0';
    if (strcmp(why, "switch") == 0 || strcmp(why, "lock") == 0) {
        s->banner[0] = '\0';
        return;                                        /* another app or the lock screen is drawn next: no picture of the foreground in between, no waiting for the Hub */
    }
    (void)ew_present_last_ex(s, NULL, NULL, 0);        /* the covered area is drawn again from the foreground scene (the node refreshes what changed) */
    if (s->hub) {
        ew_remote_hub_changed(s, 1);                   /* the overlay's release took the Hub's binding of this device: bind the foreground app again */
    }
}

/* Put the foreground app's block back for a moment, and the overlay's out of the way (scratch); on = 0 undoes it. The pair has to stay together: nothing else may run in between. */
void ew_overlay_with_foreground(ew_system *s, int on)
{
    if (!s->ovl.open) {
        return;
    }
    if (on) {
        sess_swap(s, s->ovl.scratch, s->ovl.parked);
    } else {
        sess_swap(s, s->ovl.parked, s->ovl.scratch);
    }
}

void ew_overlay_scene_elements(const ew_system *s, const uint8_t **p, size_t *len, unsigned *n)
{
    *p = s->ovl.open ? s->ovl.scene : NULL;
    *len = s->ovl.open ? s->ovl.scene_len : 0u;
    *n = s->ovl.open ? s->ovl.n : 0u;
}

/* ---- a permission question raised by the overlay

 * The question page replaces the foreground (perm.c); when it is answered it starts the app again. For an overlay that would start the app as an ordinary foreground app and leave the user on
 * a screen they did not ask for. So the overlay writes down what it was (the app under it, its own app and mode) when it raised the question, and the start the page asks for is turned into:
 * the app that was under the overlay comes back, then the overlay opens again in the same mode. */
void ew_overlay_note_ask(ew_system *s)
{
    ncbor_r r;
    const uint8_t *v;
    size_t vn;

    s->ovl.ask_mode[0] = '\0';
    if (!s->ovl.open || s->ovl.parked == NULL || s->ovl.parked->fg_def == NULL || s->fg_def == NULL) {
        return;
    }
    snprintf(s->ovl.ask_under, sizeof(s->ovl.ask_under), "%s", s->ovl.parked->fg_def->id);
    snprintf(s->ovl.ask_ret, sizeof(s->ovl.ask_ret), "%s", s->fg_def->id);
    snprintf(s->ovl.ask_mode, sizeof(s->ovl.ask_mode), "overlay");
    if (ew_cbor_map_find(s->launch, s->launch_len, "mode", &v, &vn) == 0) {          /* the mode the overlay was started with */
        const char *t;
        size_t tl;

        ncbor_r_init(&r, v, vn);
        if (ew_r_str(&r, &t, &tl) == 0 && tl > 0 && tl < sizeof(s->ovl.ask_mode)) {
            memcpy(s->ovl.ask_mode, t, tl);
            s->ovl.ask_mode[tl] = '\0';
        }
    }
}

int ew_overlay_after_ask(ew_system *s, const char *id)
{
    char under[EW_APP_ID_MAX], app[EW_APP_ID_MAX], mode[EW_OVL_MODE_MAX];

    if (s->ovl.ask_mode[0] == '\0' || s->fg_def == NULL || strcmp(s->fg_def->id, "ask") != 0 || strcmp(id, s->ovl.ask_ret) != 0) {
        return 0;
    }
    snprintf(under, sizeof(under), "%s", s->ovl.ask_under);
    snprintf(app, sizeof(app), "%s", s->ovl.ask_ret);
    snprintf(mode, sizeof(mode), "%s", s->ovl.ask_mode);
    s->ovl.ask_mode[0] = '\0';
    ew_fg_launch(s, under, NULL);                       /* what the user was looking at */
    if (s->fg_kind == EW_FG_APP && s->fg_def != NULL && strcmp(s->fg_def->id, under) == 0 && !s->ovl.open) {
        (void)ew_overlay_open(s, app, mode);            /* and the overlay on it again, now with the answer */
    }
    return 1;
}

/* ---- the end of a turn */

int ew_overlay_turn_end(ew_system *s)
{
    char id[sizeof(s->pending_launch)];

    if (!s->ovl.open) {
        if (s->ovl.open_req) {
            char mode[EW_OVL_MODE_MAX];

            s->ovl.open_req = 0;
            snprintf(mode, sizeof(mode), "%s", s->ovl.open_mode);
            if (s->fg_kind == EW_FG_APP && s->fg_def != NULL) {
                snprintf(id, sizeof(id), "%s", s->fg_def->id);     /* an app opens an overlay of itself */
                (void)ew_overlay_open(s, id, mode);
                return 1;
            }
        }
        return 0;
    }
    if (s->fail[0] != '\0') {
        return 0;                                      /* fail_app closes it */
    }
    if (s->ovl.close_req || (s->rt != NULL && rt_quit_requested(s->rt))) {
        ew_overlay_close(s, "app");
        return 1;
    }
    if (s->pending_launch[0] != '\0') {                /* the overlay app asked for another app: the overlay goes first */
        snprintf(id, sizeof(id), "%s", s->pending_launch);
        s->pending_launch[0] = '\0';
        ew_overlay_close(s, "switch");
        ew_fg_launch(s, id, NULL);
        return 1;
    }
    return 0;
}

/* ---- input */

void ew_overlay_touch(ew_system *s, const ew_ev *e)
{
    const ew_cap *cap = overlay_cap(s);
    uint8_t buf[48];
    ncbor_w w;

    if (cap == NULL || s->rt == NULL || e->kind < 1 || e->kind > 4) {
        return;
    }
    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_map(&w, 3);
    ncbor_w_text(&w, "kind");
    ncbor_w_text(&w, k_touch[e->kind]);
    ncbor_w_text(&w, "x");
    ncbor_w_int(&w, e->x);
    ncbor_w_text(&w, "y");
    ncbor_w_int(&w, e->y);
    ew_apphost_deliver_data(s, cap, "touch", buf, w.len);
    ew_fg_after_turn(s);
}

/* An open overlay and a key event: the key the shell names closes it (a click; its other events are eaten, the foreground app is not to get them either). 1 = the event is taken. */
int ew_overlay_key(ew_system *s, int pkey, int code)
{
    if (s->p.shell->keys.overlay_close_pkey >= 0 && pkey == s->p.shell->keys.overlay_close_pkey) {
        if (code == EW_KEY_CLICK) {
            ew_overlay_close(s, "key");
        }
        return 1;
    }
    return 0;
}

/* The side key (the shell's assistant key) and the app that owns it, as the shell says. The app that owns it is the running app (overlay or foreground): the key is its own, sent as sys.overlay `key`
 * when it listens. Otherwise a click opens it as an overlay and a long press starts it in the foreground (with the shell's launch mode); down and up are for the owner only. */
void ew_overlay_side_key(ew_system *s, int code)
{
    const ew_keys *k = &s->p.shell->keys;
    const char *app = k->assistant_app;
    uint8_t launch[EW_LAUNCH_MAX];
    ncbor_w w;

    if (app == NULL || app[0] == '\0') {
        return;
    }
    if (s->fg_kind == EW_FG_APP && s->fg_def != NULL && strcmp(s->fg_def->id, app) == 0) {
        const ew_cap *cap = overlay_cap(s);
        uint8_t buf[16];

        if (cap != NULL && code >= EW_KEY_DOWN && code <= EW_KEY_LONG && ew_apphost_subscribed_data(s, "sys.overlay", "key")) {
            ncbor_w_init(&w, buf, sizeof(buf));
            ncbor_w_map(&w, 1);
            ncbor_w_text(&w, "code");
            ncbor_w_text(&w, k_btn[code]);
            ew_apphost_deliver_data(s, cap, "key", buf, w.len);
            ew_fg_after_turn(s);
        }
        return;
    }
    if (code == EW_KEY_CLICK) {
        if (ew_app_find(s, app) == NULL) {
            ew_logf(s, "side key: app %s is not installed; nothing to open", app);
            return;
        }
        (void)ew_overlay_open(s, app, "overlay");
    } else if (code == EW_KEY_LONG) {
        if (ew_app_find(s, app) == NULL) {
            ew_logf(s, "side key: app %s is not installed; nothing to open", app);
            return;
        }
        ew_overlay_close(s, "switch");                 /* an overlay another app opened is in the way */
        ncbor_w_init(&w, launch, sizeof(launch));
        if (k->assistant_long_mode != NULL && k->assistant_long_mode[0] != '\0') {
            ncbor_w_map(&w, 1);
            ncbor_w_text(&w, "mode");
            ncbor_w_text(&w, k->assistant_long_mode);
        } else {
            ncbor_w_map(&w, 0);
        }
        ew_fg_launch_with(s, app, launch, w.overflow ? 0u : w.len);
    }
}

/* ---- the provider */

static size_t ok_result(ew_system *s, unsigned elements, int with_elements)
{
    ncbor_w w;

    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, with_elements ? 2u : 1u);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    if (with_elements) {
        ncbor_w_text(&w, "elements");
        ncbor_w_uint(&w, elements);
    }
    return w.len;
}

static int key_is(const char *k, size_t kl, const char *name)
{
    return kl == strlen(name) && memcmp(k, name, kl) == 0;
}

/* The elements of args.scene: `*items` is the run of the element items (not the array head), `*count` how many. 0 = found. */
static int scene_elements(const uint8_t *args, size_t n, const uint8_t **items, size_t *items_len, uint64_t *count)
{
    const uint8_t *sc, *el;
    size_t scn, eln;
    ncbor_r r;
    uint64_t c, i;
    size_t st;

    if (ew_cbor_map_find(args, n, "scene", &sc, &scn) != 0 || ew_cbor_map_find(sc, scn, "elements", &el, &eln) != 0) {
        return -1;
    }
    ncbor_r_init(&r, el, eln);
    if (ncbor_r_array(&r, &c) != 0) {
        return -1;
    }
    st = r.pos;
    for (i = 0; i < c; ++i) {
        if (ncbor_r_skip(&r) != 0) {
            return -1;
        }
    }
    *items = el + st;
    *items_len = r.pos - st;
    *count = c;
    return 0;
}

static unsigned max_elements(const ew_system *s)
{
    const unsigned m = s->p.shell->overlay.max_elements;

    return m != 0 ? m : EW_OVERLAY_DEFAULT_ELEMENTS;
}

static size_t overlay_show(ew_system *s, const uint8_t *args, size_t n)
{
    const uint8_t *items;
    size_t alen = 0, ilen;
    uint64_t count;
    uint8_t *fresh, *old = s->ovl.scene;
    size_t old_len = s->ovl.scene_len;
    unsigned old_n = s->ovl.n;
    char err[96];
    int rc;

    if (n == 0 || ew_cbor_text_fix(args, n, s->argbuf, EW_ARG_MAX, &alen) != 0 || scene_elements(s->argbuf, alen, &items, &ilen, &count) != 0) {
        return ew_result_error(s, "bad_args: need { scene = <a scene with elements> }");
    }
    if (count > max_elements(s)) {
        snprintf(err, sizeof(err), "too_many_elements: an overlay may draw %u elements", max_elements(s));
        return ew_result_error(s, err);
    }
    fresh = count > 0 ? (uint8_t *)ew_alloc(s, ilen) : NULL;
    if (count > 0 && fresh == NULL) {
        return ew_result_error(s, "no_memory");
    }
    if (count > 0) {
        memcpy(fresh, items, ilen);
    }
    s->ovl.scene = fresh;
    s->ovl.scene_len = count > 0 ? ilen : 0u;
    s->ovl.n = (unsigned)count;
    s->ovl.dropped = 0;
    err[0] = '\0';
    ew_overlay_with_foreground(s, 1);
    rc = ew_present_last_ex(s, NULL, err, sizeof(err));
    ew_overlay_with_foreground(s, 0);
    if (rc != 1 || s->ovl.dropped) {
        const int left_out = s->ovl.dropped;

        s->ovl.scene = old;                             /* what was shown stays what the overlay has */
        s->ovl.scene_len = old_len;
        s->ovl.n = old_n;
        ew_free(s, fresh);
        if (left_out && old_n > 0) {                    /* the foreground was drawn alone: draw the old overlay on it again */
            ew_overlay_with_foreground(s, 1);
            (void)ew_present_last_ex(s, NULL, NULL, 0);
            ew_overlay_with_foreground(s, 0);
        }
        if (rc < 0) {
            return ew_result_error(s, "no_scene: the foreground app has drawn nothing to draw over");
        }
        if (left_out) {
            return ew_result_error(s, "too_many_elements: with the foreground scene and the system's own elements the screen cannot take that many");
        }
        return ew_result_error(s, err[0] != '\0' ? err : "the scene was refused");
    }
    ew_free(s, old);
    return ok_result(s, (unsigned)count, 1);
}

size_t ew_prov_overlay(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    const char *gate;

    if (strcmp(method, "close") == 0) {
        const uint8_t *v;
        size_t vn;

        if (!s->ovl.open) {
            return ew_result_error(s, "not_supported: no overlay is open (only an overlay closes itself)");
        }
        s->ovl.notice[0] = '\0';
        if (n > 0 && ew_cbor_map_find(args, n, "notice", &v, &vn) == 0) {
            ncbor_r r;
            const char *t;
            size_t tl;

            ncbor_r_init(&r, v, vn);
            if (ew_r_str(&r, &t, &tl) == 0) {            /* a Lua string arrives as bytes: both forms are text here */
                if (tl > 40u) {
                    return ew_result_error(s, "bad_args: notice is at most 40 bytes");
                }
                memcpy(s->ovl.notice, t, tl);
                s->ovl.notice[tl] = '\0';
            }
        }
        s->ovl.close_req = 1;                           /* done when this turn is over: the app that asks is the one that is stopped */
        return ok_result(s, 0, 0);
    }
    if (strcmp(method, "open") != 0 && strcmp(method, "show") != 0) {
        return ew_result_not_supported(s, "sys.overlay", method);
    }
    gate = ew_perm_gate(s, EW_PERM_OVERLAY);
    if (gate != NULL) {
        return ew_result_error(s, gate);
    }
    if (strcmp(method, "show") == 0) {
        if (!s->ovl.open) {
            return ew_result_error(s, "not_supported: only an overlay draws with show");
        }
        return overlay_show(s, args, n);
    }
    /* open */
    {
        ncbor_r r;
        uint64_t pairs, i;

        if (s->ovl.open) {
            return ew_result_error(s, "busy: an overlay is open already (an overlay does not open another)");
        }
        if (s->fg_kind != EW_FG_APP || s->standby || s->lock_req) {
            return ew_result_error(s, "not_supported: no overlay while the device is locked or no app is in front");
        }
        snprintf(s->ovl.open_mode, sizeof(s->ovl.open_mode), "overlay");
        ncbor_r_init(&r, args, n);
        if (n > 0 && ncbor_r_map(&r, &pairs) == 0) {
            for (i = 0; i < pairs; ++i) {
                const char *k, *v;
                size_t kl, vl;

                if (ew_r_str(&r, &k, &kl) != 0) {
                    break;
                }
                if (key_is(k, kl, "mode") && ew_r_str(&r, &v, &vl) == 0) {
                    if (vl == 0 || vl >= sizeof(s->ovl.open_mode)) {
                        return ew_result_error(s, "bad_args: mode is 1 to 15 bytes");
                    }
                    memcpy(s->ovl.open_mode, v, vl);
                    s->ovl.open_mode[vl] = '\0';
                } else if (ncbor_r_skip(&r) != 0) {
                    break;
                }
            }
        }
        s->ovl.open_req = 1;                            /* done when this turn is over: the caller is the app that gets parked */
        return ok_result(s, 0, 0);
    }
}

#else
typedef int ew_overlay_not_compiled;        /* the board does not declare sys.overlay (CAPGATE.toml keeps this file out of its build) */
#endif
