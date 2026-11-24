/* The lock screen's part that belongs to the system, not to the lock screen app (firmware/sysapps/standby).
 *
 * One owner per thing:
 *   - the lock screen app draws the widgets, the rule, the slider and the battery, once, when the lock begins and after a sync window;
 *   - this file owns the clock block (the date line and the time, drawn in C into every scene of the lock screen), the minute tick that redraws it, and the refresh hint of the lock screen;
 *   - ew_system.c owns what a locked device accepts (the slider and the power key; the key rule is in ew_system_post_key).
 *
 * Where the clock block goes (the position and the size of the date, the time and the sync time) is the shell's data (ew_lock_geom); this file only draws it.
 *
 * The minute tick runs no Lua and no radio: it composes the app's last scene again (scene_compose.c) with the time of now, and the node finds the change by comparing with the picture on the panel,
 * so only the glyphs that changed are refreshed; the date line costs nothing until the date changes. The refresh is `ambient` (see ew_scene.h), so it is a partial refresh unless the debt of the touched
 * tiles reached the hard limit (node_refresh.c). */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

static int clock_read(ew_system *s, node_clock *k)
{
    return s->node->plat.clock_now != NULL && s->node->plat.clock_now(s->node->plat.ctx, k) == 0 && k->source != NULL && strcmp(k->source, "none") != 0;
}

/* The clock block: the date and the time, as masks added to the scene of the lock screen. No time that can be trusted: nothing (no made-up date).
 * While the clock is paused (before a deep sleep, when no minute can tick) the time is "--:--" and nothing else says so: a clock that shows nothing cannot show a wrong time.
 * On the date line, at the right: the time of the last sync (net.status last_sync, "同步 14:03"), not a live Wi-Fi or Hub state: the radio is off while the device is locked, so a live state would only be a guess.
 * The same line and the same refresh as the date, so a new sync time costs nothing extra on the panel. Nothing when there was no sync yet. */
void ew_lock_build(ew_items *c)
{
    static const char *const WDAY[] = {"日", "一", "二", "三", "四", "五", "六"};
    ew_system *s = c->s;
    const ew_lock_geom *g = &s->p.shell->lock;
    node_clock k;
    char buf[48];
    int64_t synced;
    int paused;

    if (!s->lock_ui || !clock_read(s, &k)) {
        return;
    }
    snprintf(buf, sizeof(buf), "%d月%d日 星期%s", k.mo, k.d, WDAY[(unsigned)k.wday % 7u]);
    (void)ew_items_text(c, g->date.px, buf, g->date.x, g->date.y, ew_screen_w(s), 0, NULL);
    ew_lock(s);
    synced = s->last_sync;
    paused = s->lock_clock_paused;
    ew_unlock(s);
    if (synced > 0) {
        const int64_t t = (synced + (int64_t)k.tz_offset_min * 60) % 86400;
        snprintf(buf, sizeof(buf), "同步 %d:%02d", (int)(t / 3600), (int)((t % 3600) / 60));
        (void)ew_items_text(c, g->sync.px, buf, g->sync.x, g->sync.y, ew_screen_w(s), 1, NULL);
    }
    if (paused) {
        snprintf(buf, sizeof(buf), "--:--");
    } else {
        snprintf(buf, sizeof(buf), "%d:%02d", k.h, k.mi);
    }
    (void)ew_items_text(c, g->time.px, buf, g->time.x, g->time.y, ew_screen_w(s), 0, NULL);
}

/* The refresh hint of the system: nobody operates the screen while it is locked, and the update that draws the page back at unlock is part of the lock. */
int ew_lock_wants_ambient(const ew_system *s)
{
    return s->lock_ui || s->ambient_once;
}

/* Redraw the clock block (and what the lock screen shows next to it) from the last scene: no app runs, no radio is needed. The node compares the new picture with the one on the panel. */
static void redraw_clock_block(ew_system *s, node_present_stat *before, node_present_stat *after)
{
    node_last_present(s->node, before);
    ew_present_last(s, NULL);
    node_last_present(s->node, after);
}

static void log_redraw(ew_system *s, const char *what, int h, int mi, const node_present_stat *before, const node_present_stat *after)
{
    if (after->seq == before->seq) {
        ew_logf(s, "%s %d:%02d redraw=none mode=skip", what, h, mi);
        return;
    }
    ew_logf(s, "%s %d:%02d redraw=%d,%d,%d,%d area=%u%% mode=%s why=%s debt=%u ms=%u", what, h, mi, after->rect.x, after->rect.y, after->rect.w, after->rect.h, after->area_pct,
            after->partial ? "partial" : (after->fast ? "full_fast" : "full"), node_refresh_why_name(after->why), after->ghost, (unsigned)(after->t_end - after->t_draw));
}

/* A new minute while locked: redraw the clock block and log one line (what was redrawn and how). With the sync mode LIVE the link is up all the time, so every minute is a sync (last_sync moves with the time). */
void ew_lock_tick(ew_system *s)
{
    node_present_stat before, after;
    node_clock k;

    if (s->hub && ew_power_sync_period_ms(&s->p.shell->power, ew_system_sync_mode(s)) == 0u) {
        ew_net_mark_synced(s);
    }
    redraw_clock_block(s, &before, &after);
    ++s->lock_ticks;
    if (!clock_read(s, &k)) {
        return;
    }
    log_redraw(s, "lock tick", k.h, k.mi, &before, &after);
}

/* The power loop paused or resumed the clock (ew_system_lock_pause_clock): the same redraw, not counted as a tick. */
void ew_lock_clock_redraw(ew_system *s)
{
    node_present_stat before, after;
    node_clock k;

    redraw_clock_block(s, &before, &after);
    if (clock_read(s, &k)) {
        log_redraw(s, s->lock_clock_paused ? "lock clock paused" : "lock clock resumed", k.h, k.mi, &before, &after);
    }
}
