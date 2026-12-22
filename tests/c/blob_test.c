#define _POSIX_C_SOURCE 200809L
/*
 * blob-test: who holds the bytes of a blob. The real blob.c, audio_mic.c, audio_speaker.c, camera_still.c and capture.c on fake drivers and an allocator that counts what is still allocated.
 * Commands on stdin, one JSON line each for tests/test_blob_store.py:
 *   start [seconds]   mic.start            stop               mic.stop
 *   feed <samples>    the microphone has captured this many more samples        fail   the next read of the microphone fails        step   one turn of the ui task
 *   take <bytes>      camera.take, and the driver has a JPEG of that many bytes at once (0 = it says DONE without one)          get    camera.get
 *   screen            capture.screen, of an empty scene
 *   play <id>         speaker.play         spk_end            the playback ends          spk_cut   a recording takes the line          hush   speaker.stop
 *   discard <kind> <id>   the method `discard` of mic, camera or capture with the handle of that blob          bare <kind>   the same without a handle          cancel   mic.cancel
 *   upload <id>...    a call to the Hub that carries these handles is held while their bytes are sent           sent          the Hub has taken the first of them (its last answer)
 *   session <n>       the session that runs is number n now (an overlay opens over the app, or closes); the blobs of the other one stay
 *   noshrink 0|1      an allocation that makes a block smaller fails (1)        nomem 0|1   a new allocation fails
 *   end               the session stops    quit
 *   hear 0|1          the app listens to `ended` of its playback; the reply to `step` is what it was told last
 *   onlevel <what>    what the app does in the turn it gets for the event `level` of its recording: stop (mic.stop), die (the turn ends its session, as an error in the handler does), 0 (it does not listen)
 * Every line: the result of the call as hex, the blobs and bytes the store accounts for (ew_blob_stats), and the blocks and bytes that are really allocated; `events` counts what was delivered to the app.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include BOARD_HEADER

#include "ew_sys_priv.h"

static ew_system S;
static ew_shell SHELL;
static uint8_t outbuf[EW_OUT_MAX];

/* ---- the allocator: realloc semantics, n = 0 frees and returns NULL (ew_sysplat.alloc) */
typedef struct { size_t n; size_t pad; } head;
static void t_free(head *h) { memset(h + 1, 0xdd, h->n); free(h); }     /* bytes that are read after they were given back are not the samples any more */
static unsigned blocks;
static size_t bytes;
static int no_shrink, no_mem;

static void *t_alloc(void *c, void *ptr, size_t n)
{
    head *h = ptr != NULL ? (head *)ptr - 1 : NULL, *q;

    (void)c;
    if (n == 0u) {
        if (h != NULL) { --blocks; bytes -= h->n; t_free(h); }
        return NULL;
    }
    if (h != NULL ? (no_shrink && n < h->n) : no_mem) { return NULL; }
    q = (head *)malloc(sizeof(head) + n);                    /* always a new block: whoever keeps the old pointer after a block was made smaller reads 0xdd */
    if (q == NULL) { return NULL; }
    q->n = n;
    if (h != NULL) { memcpy(q + 1, ptr, n < h->n ? n : h->n); --blocks; bytes -= h->n; t_free(h); }
    ++blocks;
    bytes += n;
    return q + 1;
}

/* ---- what the files under test use of the rest of the system layer */
const char *const ew_bytes_fields[] = {0};            /* generated for a build; not looked at here */
const unsigned ew_bytes_fields_count = 0u;
void *ew_alloc(ew_system *s, size_t n) { return s->p.alloc(s->p.ctx, NULL, n); }
void ew_free(ew_system *s, void *p) { if (p != NULL) { (void)s->p.alloc(s->p.ctx, p, 0); } }
void ew_lock(ew_system *s) { (void)s; }
void ew_unlock(ew_system *s) { (void)s; }
const char *ew_perm_gate(ew_system *s, int perm) { (void)s; (void)perm; return NULL; }
/* The turn the app gets after an event (fgapp.c pumps the calls the handler made, and ends the session of an app that failed or left) */
enum { ON_NOTHING = 0, ON_STOP, ON_DIE, ON_GET };
static int on_level;
static unsigned events;
static int hears_ended;
static uint8_t told[24];                                     /* the last event `ended` */
static size_t told_len;
static size_t in_turn_len;                                   /* the reply to the call the app made in its turn */
static uint8_t got[160];                                     /* and to the one before it */
static size_t got_len;
void ew_fg_after_turn(ew_system *s)
{
    if (on_level == ON_STOP) {
        in_turn_len = ew_prov_mic(s, "stop", NULL, 0u);
    } else if (on_level == ON_DIE) {
        ew_blob_session_end(s);
        ++s->fg_gen;                                         /* whatever runs next is another session */
    } else if (on_level == ON_GET) {
        got_len = ew_prov_camera(s, "get", NULL, 0u);
        memcpy(got, s->outbuf, got_len < sizeof(got) ? got_len : 0u);
        in_turn_len = ew_prov_camera(s, "take", NULL, 0u);    /* it has its picture: it takes the next one */
    }
}

/* ---- a second session: the widget pass (widget_pass.c, session.c) runs an app behind the home screen, which is the running app of these tests */
static ew_app_def pass_app;
static uint32_t now;
static int pass_does;                                        /* what the app of the pass calls: 0 nothing, 1 the microphone's and the camera's cancel, 2 stop, 3 get */
static uint32_t t_now(void *c) { (void)c; return now; }
unsigned ew_app_count(const ew_system *s) { (void)s; return 1u; }
const ew_app_def *ew_app_at(const ew_system *s, unsigned i) { (void)s; (void)i; return &pass_app; }
int ew_fg_home_in_front(const ew_system *s) { (void)s; return 1; }
int ew_system_queued(ew_system *s) { (void)s; return 0; }
void ew_app_widgets_changed(ew_system *s) { (void)s; }
void rt_request_abort(rt *r) { (void)r; }
void ew_logf(ew_system *s, const char *fmt, ...) { (void)s; (void)fmt; }
void ew_fg_start_pass(ew_system *s, const ew_app_def *def)
{
    (void)def;
    if (pass_does == 1) {
        (void)ew_prov_mic(s, "cancel", NULL, 0u);
        (void)ew_prov_camera(s, "cancel", NULL, 0u);
        (void)ew_prov_speaker(s, "stop", NULL, 0u);
    } else if (pass_does == 2) {
        in_turn_len = ew_prov_mic(s, "stop", NULL, 0u);
    } else if (pass_does == 3) {
        in_turn_len = ew_prov_camera(s, "get", NULL, 0u);
    }
}
void ew_fg_stop(ew_system *s) { ew_blob_session_end(s); s->rt = NULL; ++s->fg_gen; }        /* fgapp.c, remote.c */
void ew_overlay_with_foreground(ew_system *s, int on) { (void)s; (void)on; }
size_t ew_scene_compose(ew_system *s, const uint8_t *args, size_t n, const char *refresh, uint8_t *out, size_t cap) { (void)s; (void)args; (void)n; (void)refresh; (void)out; (void)cap; return 0u; }      /* nothing of the system's to add */
int ew_apphost_subscribed_data(const ew_system *s, const char *kind, const char *name) { (void)s; (void)kind; return strcmp(name, "ended") == 0 ? hears_ended : on_level != ON_NOTHING && (strcmp(name, "level") == 0 || strcmp(name, "done") == 0); }
void ew_apphost_deliver_data(ew_system *s, const ew_cap *cap, const char *name, const uint8_t *cbor, size_t len) { (void)s; (void)cap; ++events; if (strcmp(name, "ended") == 0 && len <= sizeof(told)) { memcpy(told, cbor, len); told_len = len; } }

size_t ew_result_error(ew_system *s, const char *error)
{
    ncbor_w w;

    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 0);
    ncbor_w_text(&w, "error");
    ncbor_w_text(&w, error);
    return w.len;
}

size_t ew_result_not_supported(ew_system *s, const char *kind, const char *method) { (void)kind; (void)method; return ew_result_error(s, "not_supported"); }

/* ---- the drivers */
static unsigned mic_ready, mic_opens, mic_closes;
static int mic_fail;
static int m_open(void *c) { (void)c; ++mic_opens; mic_ready = 0u; return 0; }
static void m_close(void *c) { (void)c; ++mic_closes; }
static int m_read(void *c, int16_t *pcm, size_t max)
{
    size_t i, n = mic_ready < max ? mic_ready : max;

    (void)c;
    if (n == 0u && mic_fail) { mic_fail = 0; return -1; }    /* the samples that came before the failure are read first */
    for (i = 0; i < n; ++i) { pcm[i] = (int16_t)(i + 1u); }
    mic_ready -= (unsigned)n;
    return (int)n;
}
static const ew_mic_ops MIC = {m_open, m_read, m_close};

static uint8_t *jpeg;
static uint32_t jpeg_n;
static int cam_works;                                        /* from start to release the driver has the line: a second start is busy, and a release ends the shot that is going on */
static int c_start(void *c) { (void)c; if (cam_works) { return EW_CAM_BUSY; } cam_works = 1; return 0; }
static int c_state(void *c) { (void)c; return cam_works ? EW_CAM_DONE : EW_CAM_ABORTED; }
static int c_result(void *c, const uint8_t **p, uint32_t *n, uint16_t *w, uint16_t *h) { (void)c; *p = jpeg; *n = jpeg_n; *w = 4; *h = 3; return 0; }
static void c_release(void *c) { (void)c; cam_works = 0; }
static const ew_camera_ops CAM = {c_start, c_state, c_result, c_release};

static int spk_state = EW_SPK_IDLE;
static int s_play(void *c, const uint8_t *pcm, uint32_t n, unsigned v) { (void)c; (void)v; spk_state = EW_SPK_PLAYING; return pcm[0] == 1u && n > 0u ? 0 : -3; }
static void s_stop(void *c) { (void)c; spk_state = EW_SPK_IDLE; }
static void s_volume(void *c, unsigned v) { (void)c; (void)v; }
static int s_state(void *c) { (void)c; return spk_state; }
static const ew_speaker_ops SPK = {s_play, s_stop, s_volume, s_state};

static void report(size_t n)
{
    unsigned count;
    uint32_t held;
    size_t i;

    ew_blob_stats(&S, &count, &held);
    printf("{\"out\":\"");
    for (i = 0; i < n; ++i) { printf("%02x", S.outbuf[i]); }
    printf("\",\"blobs\":%u,\"held\":%u,\"blocks\":%u,\"bytes\":%u,\"mic_open\":%d,\"events\":%u,\"playing\":%d,\"passes\":%u,\"got\":\"", count, (unsigned)held, blocks, (unsigned)bytes, (int)mic_opens - (int)mic_closes, events,
           spk_state == EW_SPK_PLAYING, (unsigned)S.passes);
    for (i = 0; i < got_len; ++i) { printf("%02x", got[i]); }
    printf("\"}\n");
    fflush(stdout);
}

/* what the foreground app showed last: show{scene = {background = <the first colour>, elements = {}}} */
static void shown(void)
{
    static uint8_t show[64];
    static node hub_node;
    static ew_app_def app;
    ncbor_w w;

    ncbor_w_init(&w, show, sizeof(show));
    ncbor_w_map(&w, 1);
    ncbor_w_text(&w, "scene");
    ncbor_w_map(&w, 2);
    ncbor_w_text(&w, "background");
    ncbor_w_text(&w, EDGEWEAVE_BOARD.scene.palette[0]);
    ncbor_w_text(&w, "elements");
    ncbor_w_array(&w, 0);
    hub_node.cfg.board = &EDGEWEAVE_BOARD;
    S.node = &hub_node;
    S.fg_kind = EW_FG_APP;
    S.fg_def = &app;
    S.lastshow = show;
    S.lastshow_len = w.len;
}

/* the last answer of the Hub for the blob that is being sent: it has all of it */
static void hub_has_it(void)
{
    ew_rcall commit;

    memset(&commit, 0, sizeof(commit));
    snprintf(commit.method, sizeof(commit.method), "commit");
    (void)ew_bup_reply(&S, &commit, 1, NULL);
}

static size_t provide(const char *kind, const char *method, const uint8_t *args, size_t n)
{
    return !strcmp(kind, "mic") ? ew_prov_mic(&S, method, args, n) : !strcmp(kind, "camera") ? ew_prov_camera(&S, method, args, n) : ew_prov_capture(&S, method, args, n);
}

int main(void)
{
    char line[128];

    SHELL.blob.max_blobs = 4;                                /* the numbers of a board with a 30 second microphone: 960,000 bytes reserved, 1.5 MB together */
    SHELL.blob.max_bytes = 1536u * 1024u;
    SHELL.mic.max_seconds = 30;
    S.p.shell = &SHELL;
    S.p.alloc = t_alloc;
    S.p.now_ms = t_now;
    pass_app.widget_pass = 1;
    S.p.mic = &MIC;
    S.p.camera = &CAM;
    S.p.speaker = &SPK;
    S.outbuf = outbuf;
    S.fg_gen = 7u;
    shown();
    while (fgets(line, sizeof(line), stdin) != NULL) {
        uint8_t args[64];
        ncbor_w w;
        size_t n = 0u;
        unsigned v = 0u;
        const int has = sscanf(line, "%*s %u", &v) == 1;
        char cmd[16] = "", kind[16] = "";

        (void)sscanf(line, "%15s %15s", cmd, kind);
        ncbor_w_init(&w, args, sizeof(args));
        if (!strcmp(cmd, "start")) {
            ncbor_w_map(&w, has ? 1u : 0u);
            if (has) { ncbor_w_text(&w, "max_seconds"); ncbor_w_uint(&w, v); }
            n = ew_prov_mic(&S, "start", args, w.len);
        } else if (!strcmp(cmd, "stop")) {
            n = ew_prov_mic(&S, "stop", NULL, 0u);
        } else if (!strcmp(cmd, "feed")) {
            mic_ready += v;
        } else if (!strcmp(cmd, "fail")) {
            mic_fail = 1;
        } else if (!strcmp(cmd, "step")) {
            in_turn_len = 0u;
            told_len = 0u;
            ew_mic_step(&S); ew_camera_step(&S); ew_speaker_step(&S);
            n = in_turn_len;                                 /* what the app was told when it called in its turn */
            if (told_len != 0u) { memcpy(S.outbuf, told, told_len); n = told_len; }
        } else if (!strcmp(cmd, "hear")) {
            hears_ended = (int)v;
            S.lcaps[0].kind = "audio.speaker";
            S.nlcaps = 1;
            S.rt = (rt *)&S;
        } else if (!strcmp(cmd, "onlevel")) {
            static ew_cap mic;

            on_level = !strcmp(kind, "stop") ? ON_STOP : !strcmp(kind, "die") ? ON_DIE : !strcmp(kind, "get") ? ON_GET : ON_NOTHING;
            mic.kind = "audio.mic";                          /* an app that listens runs, and holds the capabilities */
            S.lcaps[0] = mic;
            S.lcaps[1].kind = "camera.still";
            S.nlcaps = 2;
            S.rt = (rt *)&S;                                 /* only asked whether there is one */
        } else if (!strcmp(cmd, "take")) {
            free(jpeg);
            jpeg = v != 0u ? (uint8_t *)calloc(1u, v) : NULL;
            jpeg_n = v;
            n = ew_prov_camera(&S, "take", NULL, 0u);
        } else if (!strcmp(cmd, "get")) {
            n = ew_prov_camera(&S, "get", NULL, 0u);
        } else if (!strcmp(cmd, "play")) {
            ncbor_w_map(&w, 1); ncbor_w_text(&w, "blob"); ncbor_w_map(&w, 1); ncbor_w_text(&w, "$blob"); ncbor_w_uint(&w, v);
            n = ew_prov_speaker(&S, "play", args, w.len);
        } else if (!strcmp(cmd, "hush")) {
            n = ew_prov_speaker(&S, "stop", NULL, 0u);
        } else if (!strcmp(cmd, "screen")) {
            n = ew_prov_capture(&S, "screen", NULL, 0u);
        } else if (!strcmp(cmd, "discard")) {
            (void)sscanf(line, "%*s %*s %u", &v);
            ncbor_w_map(&w, 1); ncbor_w_text(&w, "blob"); ncbor_w_map(&w, 1); ncbor_w_text(&w, "$blob"); ncbor_w_uint(&w, v);
            n = provide(kind, "discard", args, w.len);
        } else if (!strcmp(cmd, "bare")) {
            n = provide(kind, "discard", NULL, 0u);
        } else if (!strcmp(cmd, "cancel")) {
            n = ew_prov_mic(&S, "cancel", NULL, 0u);
        } else if (!strcmp(cmd, "upload")) {
            uint32_t ids[EW_BLOB_REFS];
            const int k = sscanf(line, "%*s %u %u %u", &ids[0], &ids[1], &ids[2]);

            if (k < 1 || ew_bup_check(&S, ids, (unsigned)k) != NULL) { break; }
            ew_bup_begin(&S, 1u, ids, (unsigned)k);
        } else if (!strcmp(cmd, "sent")) {
            hub_has_it();
        } else if (!strcmp(cmd, "session")) {
            S.fg_gen = v;
        } else if (!strcmp(cmd, "spk_end")) {
            spk_state = EW_SPK_DONE;
        } else if (!strcmp(cmd, "spk_cut")) {
            spk_state = EW_SPK_PREEMPTED;
        } else if (!strcmp(cmd, "noshrink")) {
            no_shrink = (int)v;
        } else if (!strcmp(cmd, "nomem")) {
            no_mem = (int)v;
        } else if (!strcmp(cmd, "pass")) {                   /* the home screen is in front and quiet: a round of the widget pass is due */
            in_turn_len = 0u;
            pass_does = (int)v;
            now += 60000u;
            S.rt = (rt *)&S;
            ew_pass_ask(&S);
            ew_pass_step(&S);
            n = in_turn_len;
        } else if (!strcmp(cmd, "seal")) {                   /* sealed once more, as if it had just been filled with nothing: a blob that an app holds */
            ew_blob *b = ew_blob_get(&S, v);

            if (b == NULL) { break; }
            ew_blob_seal(&S, b, 0u);
        } else if (!strcmp(cmd, "end")) {
            ew_blob_session_end(&S);
        } else {
            break;
        }
        report(n);
    }
    ew_blob_free_all(&S);                                    /* also the buffer of the upload */
    free(jpeg);
    return blocks == 0u ? 0 : 5;
}
