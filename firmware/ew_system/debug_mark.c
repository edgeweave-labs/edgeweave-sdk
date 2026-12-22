/* The mark on the screen while Debug Mode is on (docs/design/capability-gating.md: compiled for a board that declares sys.debug). It is on every picture: every app, a page without a status bar, the lock screen, a
 * scene of the Hub; so nobody uses the device without seeing that a computer may read it, or drive it. That is why it is not an element of the status bar (an app can turn that off) and not a part of a scene: node_core
 * calls ew_system_scene_drawn after every scene it draws, and the mark goes over the finished picture. The pixels under it are kept, so that closing Debug Mode takes it away without asking whoever drew them.
 *
 * Everything here is protected by the node's lock (node_platform.lock): ew_system_scene_drawn runs with it, and the ui task changes the mark only inside node_local_paint. */
#include <string.h>

#include "ew_sys_priv.h"

#define MARK_PX 16
#define PAD_X 10
#define PAD_Y 3
#define FRAME 2                                  /* a white line around the black field: it stands out on a dark picture too */
#define BLANK_W 96                               /* no font, or no memory for the words: the field alone. The mark is never left out */
#define BLANK_H 16

struct ew_mark {
    int state;                                   /* EW_DBG_* the mark shows */
    int tw, th;                                  /* the words: size and bits (1 bpp, rows padded to bytes) */
    uint8_t *ink;
    uint8_t *under;                              /* what the picture has where the mark is */
    int x, y, w, h;                              /* where that is */
    int saved;                                   /* `under` is of the picture that is in the framebuffer now */
};

static const char *words(int state)
{
    return state == EW_DBG_USB ? "除錯中・USB 可控制" : "除錯中";
}

/* The words of `state` as bits, and room for what is under them. */
static void prepare(ew_system *s, struct ew_mark *m, int state)
{
    const ew_font *f = s->p.font_for_px != NULL ? s->p.font_for_px(s->p.ctx, MARK_PX) : NULL;
    const char *t = words(state);
    ew_text_layout lay;

    ew_free(s, m->ink);
    ew_free(s, m->under);
    m->ink = m->under = NULL;
    m->saved = 0;
    m->state = state;
    m->tw = BLANK_W;
    m->th = BLANK_H;
    if (state == EW_DBG_OFF) {
        return;
    }
    memset(&lay, 0, sizeof(lay));
    if (f != NULL && ew_text_measure(f, t, strlen(t), 4096, &lay) == EW_FONT_OK && lay.width > 0) {
        const size_t cap = (size_t)((lay.width + 7) / 8) * (size_t)lay.height;
        int w = 0, h = 0;

        m->ink = (uint8_t *)ew_alloc(s, cap);
        if (m->ink != NULL && ew_text_render(f, t, strlen(t), 4096, m->ink, cap, &w, &h, NULL) == EW_FONT_OK) {
            m->tw = w;
            m->th = h;
        } else {
            ew_free(s, m->ink);
            m->ink = NULL;
        }
    }
    m->w = m->tw + 2 * (PAD_X + FRAME);
    m->h = m->th + 2 * (PAD_Y + FRAME);
    m->under = (uint8_t *)ew_alloc(s, (size_t)m->w * (size_t)m->h);
}

static uint8_t color_of(const ew_system *s, const char *name, uint8_t fallback)
{
    const weave_spec *sp = &s->node->cfg.board->scene;
    uint32_t i;

    for (i = 0; i < sp->palette_count; ++i) {
        if (strcmp(sp->palette[i], name) == 0) {
            return (uint8_t)i;
        }
    }
    return fallback;
}

static void draw(ew_system *s, struct ew_mark *m, uint8_t *fb, int w, int h)
{
    const uint8_t black = color_of(s, "black", 0u), white = color_of(s, "white", 1u);
    int x, y;

    if (m->state == EW_DBG_OFF || m->w > w || m->h > h) {
        return;
    }
    m->x = (w - m->w) / 2;
    m->y = 0;
    for (y = 0; y < m->h; ++y) {
        uint8_t *row = fb + (size_t)(m->y + y) * (size_t)w + (size_t)m->x;

        if (m->under != NULL) {
            memcpy(m->under + (size_t)y * (size_t)m->w, row, (size_t)m->w);
        }
        for (x = 0; x < m->w; ++x) {
            const int tx = x - FRAME - PAD_X, ty = y - FRAME - PAD_Y;
            const int edge = x < FRAME || y < FRAME || x >= m->w - FRAME || y >= m->h - FRAME;
            const int on = m->ink != NULL && tx >= 0 && ty >= 0 && tx < m->tw && ty < m->th && ((m->ink[(size_t)ty * (size_t)((m->tw + 7) / 8) + (size_t)(tx / 8)] >> (7 - tx % 8)) & 1) != 0;

            row[x] = edge || on ? white : black;
        }
    }
    m->saved = m->under != NULL;
}

/* The picture as it was drawn: what is under the mark comes back. */
static void lift(const struct ew_mark *m, uint8_t *fb, int w)
{
    int y;

    for (y = 0; y < m->h; ++y) {
        memcpy(fb + (size_t)(m->y + y) * (size_t)w + (size_t)m->x, m->under + (size_t)y * (size_t)m->w, (size_t)m->w);
    }
}

/* node_local_paint: the mark that is there goes, the one of the new state comes. */
static void change(void *sv, uint8_t *fb, int w, int h)
{
    ew_system *s = (ew_system *)sv;
    struct ew_mark *m = s->mark;

    if (m->saved) {
        lift(m, fb, w);
    }
    prepare(s, m, s->p.debug->state(s->p.ctx));
    draw(s, m, fb, w, h);
}

void ew_system_scene_drawn(void *sv, uint8_t *fb, int w, int h)
{
    ew_system *s = (ew_system *)sv;

    if (s != NULL && s->mark != NULL) {
        draw(s, s->mark, fb, w, h);
    }
}

int ew_system_scene_lift(void *sv, uint8_t *fb, int w, int h, int up)
{
    ew_system *s = (ew_system *)sv;
    struct ew_mark *m = s != NULL ? s->mark : NULL;

    if (m == NULL || m->state == EW_DBG_OFF || m->w > w || m->h > h) {
        return 0;                                /* no mark on the picture */
    }
    if (!up) {
        draw(s, m, fb, w, h);
        return 1;
    }
    if (!m->saved) {
        return -1;                               /* there was no memory for what is under it */
    }
    lift(m, fb, w);
    return 1;
}

void ew_mark_init(ew_system *s)
{
    if (s->p.debug == NULL) {
        return;
    }
    s->mark = (struct ew_mark *)ew_alloc(s, sizeof(*s->mark));
    if (s->mark != NULL) {
        memset(s->mark, 0, sizeof(*s->mark));
        prepare(s, s->mark, s->p.debug->state(s->p.ctx));
    }
}

void ew_mark_step(ew_system *s)
{
    if (s->mark != NULL && s->p.debug->state(s->p.ctx) != s->mark->state) {
        (void)node_local_paint(s->node, change, s);
    }
}

void ew_mark_free(ew_system *s)
{
    if (s->mark != NULL) {
        ew_free(s, s->mark->ink);
        ew_free(s, s->mark->under);
        ew_free(s, s->mark);
        s->mark = NULL;
    }
}

void ew_system_debug_changed(ew_system *s)
{
    if (s->p.wake != NULL) {
        s->p.wake(s->p.ctx);
    }
}
