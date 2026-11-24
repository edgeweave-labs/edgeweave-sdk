/* The lock screen's part that belongs to the system, not to the lock screen app (firmware/sysapps/standby).
 *
 * One owner per thing:
 *   - the lock screen app draws the widgets, the rule, the slider and the battery, once, when the lock begins and after a sync window;
 *   - this file owns the clock block (the date line and the time, drawn in C into every scene of the lock screen), the minute tick that redraws it, and the refresh hint of the lock screen;
 *   - ew_system.c owns what a locked device accepts (the slider and the power key; the key rule is in ew_system_post_key).
 *
 * The minute tick runs no Lua and no radio: it composes the app's last scene again (scene_compose.c) with the time of now, and the node finds the change by comparing with the picture on the panel,
 * so only the glyphs that changed are refreshed; the date line costs nothing until the date changes. The refresh is `ambient` (see ew_scene.h), so it is a partial refresh unless the debt of the touched
 * tiles reached the hard limit (node_refresh.c). */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

#define DATE_X 32
#define DATE_Y 36
#define DATE_PX 16
#define TIME_X 28
#define TIME_Y 62
#define TIME_PX 96

static int clock_read(ew_system *s, node_clock *k)
{
    return s->node->plat.clock_now != NULL && s->node->plat.clock_now(s->node->plat.ctx, k) == 0 && k->source != NULL && strcmp(k->source, "none") != 0;
}

/* The clock block: the date and the time, as masks added to the scene of the lock screen. No time that can be trusted: nothing (no made-up date). */
void ew_lock_build(ew_items *c)
{
    static const char *const WDAY[] = {"日", "一", "二", "三", "四", "五", "六"};
    ew_system *s = c->s;
    node_clock k;
    char buf[48];

    if (!s->lock_ui || !clock_read(s, &k)) {
        return;
    }
    snprintf(buf, sizeof(buf), "%d月%d日 星期%s", k.mo, k.d, WDAY[(unsigned)k.wday % 7u]);
    (void)ew_items_text(c, DATE_PX, buf, DATE_X, DATE_Y, ew_screen_w(s), 0, NULL);
    snprintf(buf, sizeof(buf), "%d:%02d", k.h, k.mi);
    (void)ew_items_text(c, TIME_PX, buf, TIME_X, TIME_Y, ew_screen_w(s), 0, NULL);
}

/* The refresh hint of the system: nobody operates the screen while it is locked, and the update that draws the page back at unlock is part of the lock. */
int ew_lock_wants_ambient(const ew_system *s)
{
    return s->lock_ui || s->ambient_once;
}

/* A new minute while locked: redraw the clock block and log one line (what was redrawn and how). */
void ew_lock_tick(ew_system *s)
{
    node_present_stat before, after;
    node_clock k;

    node_last_present(s->node, &before);
    ew_present_last(s, NULL);
    node_last_present(s->node, &after);
    ++s->lock_ticks;
    if (!clock_read(s, &k)) {
        return;
    }
    if (after.seq == before.seq) {
        ew_logf(s, "lock tick %d:%02d redraw=none mode=skip", k.h, k.mi);
        return;
    }
    ew_logf(s, "lock tick %d:%02d redraw=%d,%d,%d,%d area=%u%% mode=%s why=%s debt=%u ms=%u", k.h, k.mi, after.rect.x, after.rect.y, after.rect.w, after.rect.h, after.area_pct,
            after.partial ? "partial" : (after.fast ? "full_fast" : "full"), node_refresh_why_name(after.why), after.ghost, (unsigned)(after.t_end - after.t_draw));
}
