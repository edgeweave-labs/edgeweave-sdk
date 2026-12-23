/*
 * save-test: what the user changes on the device (system settings, app settings, the home layout) and what an app keeps (weave.store), on a persistent store whose writes can fail.
 * The real prov_settings.c, prov_widget.c, perm.c and store.c; commands on stdin, one JSON line each for tests/test_save.py.
 *   store ok|full|none           the persistent store: works, refuses every change, or is not there (as on a board without one)
 *   record <key> <hex>           a record is there with these bytes, whoever wrote them           spoil <key>   reading it breaks halfway: the first bytes come, then the error
 *   started                      what the app gets as its store when it starts, and the log since the boot
 *   boot                         the device starts: everything in memory is gone, what was saved is read
 *   call settings|widget <method> <hex>     a call of the settings page or the home (a system app)
 *   keep <key> <hex>             the app writes weave.store          turn | stop    a turn of the app ends | the app goes
 *   wait <ms>                    time goes by
 *   state                        what the device shows and does now, the app's store as it is saved, the writes tried so far, and how long the ui task may sleep for the store (-1 = as long as it likes)
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include BOARD_HEADER

#include "ew_sys_priv.h"

/* ---- the persistent store */
typedef struct { char key[64]; uint8_t v[20000]; size_t n; int spoiled; } record;
static record recs[16];
static unsigned nrecs, tries;
static int full;

static record *rec(const char *key)
{
    unsigned i;

    for (i = 0; i < nrecs; ++i) { if (strcmp(recs[i].key, key) == 0) { return &recs[i]; } }
    return NULL;
}
static int t_get(void *c, const char *key, uint8_t *buf, size_t cap, size_t *len)
{
    const record *r = rec(key);

    (void)c;
    if (r == NULL) { return -1; }
    if (r->spoiled || r->n > cap) {                  /* as a file does it: what came before the error, or what fits, is in the buffer by now */
        const size_t came = r->spoiled ? r->n / 2u : cap;
        memcpy(buf, r->v, came < cap ? came : cap);
        return EW_KV_UNREADABLE;
    }
    memcpy(buf, r->v, r->n);
    *len = r->n;
    return 0;
}
static int t_put(void *c, const char *key, const uint8_t *buf, size_t n)
{
    record *r = rec(key);

    (void)c;
    ++tries;
    if (full) { return -1; }
    if (r == NULL) {
        if (nrecs == sizeof(recs) / sizeof(recs[0])) { exit(3); }
        r = &recs[nrecs++];
        snprintf(r->key, sizeof(r->key), "%s", key);
    }
    if (n > sizeof(r->v)) { exit(3); }
    memcpy(r->v, buf, n);
    r->n = n;
    r->spoiled = 0;
    return 0;
}
static int t_del(void *c, const char *key)
{
    record *r = rec(key);

    (void)c;
    if (full || r == NULL) { return -1; }
    *r = recs[--nrecs];
    return 0;
}

/* ---- the rest of the system */
static ew_system S;
static ew_shell shell = {.keys = {.home_pkey = -1, .assistant_pkey = -1}};
static uint32_t now = 1000;
static int no_store;
static const char *const k_opts[] = {"a", "b"};
static const ew_setting_decl k_decls[] = {{.key = "sort", .label = "sort", .unit = "", .kind = EW_SET_CHOICE, .nopts = 2, .opts = k_opts, .def_s = ""}};
static const uint8_t k_defaults[] = {0xa1, 0x64, 's', 'o', 'r', 't', 0x61, 'a'};
static const ew_app_need k_all[] = {{.kind = "audio.mic"}, {.kind = "audio.speaker"}, {.kind = "camera.still"}, {.kind = "sys.overlay"}, {.kind = "net.http"}, {.kind = "light.led"}, {.kind = "display.scene"}, {.kind = "sys.notify"}};
static const ew_app_need k_draws[] = {{.kind = "display.scene"}};
static const ew_app_def k_apps[] = {
    {.id = "page", .name = "page", .system = 1, .needs = k_all, .nneeds = 8, .widget_sizes = EW_WSIZE_SMALL, .version = "", .rev = ""},
    {.id = "todo", .name = "todo", .needs = k_all, .nneeds = 8, .widget_sizes = EW_WSIZE_SMALL, .settings = k_defaults, .settings_len = sizeof(k_defaults), .decls = k_decls, .ndecls = 1, .version = "", .rev = ""},
    {.id = "sun", .name = "sun", .needs = k_draws, .nneeds = 1, .widget_sizes = EW_WSIZE_SMALL, .version = "", .rev = ""},
};
#define NAPPS (sizeof(k_apps) / sizeof(k_apps[0]))
const ew_kind_def ew_catalog[] = {{.kind = "audio.mic", .permission = "mic"}, {.kind = "audio.speaker", .permission = "speaker"}, {.kind = "camera.still", .permission = "camera"}, {.kind = "sys.overlay", .permission = "overlay"},
                                  {.kind = "net.http", .permission = "network"}, {.kind = "light.led", .permission = "control"}, {.kind = "display.scene", .permission = "control"}, {.kind = "sys.notify", .permission = "read"}};
const unsigned ew_catalog_count = sizeof(ew_catalog) / sizeof(ew_catalog[0]);
const char *const ew_bytes_fields[1];
const unsigned ew_bytes_fields_count = 0u;
static uint32_t t_now(void *c) { (void)c; return now; }
void *ew_alloc(ew_system *s, size_t n) { (void)s; return calloc(1, n); }
void ew_free(ew_system *s, void *p) { (void)s; free(p); }
void ew_lock(ew_system *s) { (void)s; }
void ew_unlock(ew_system *s) { (void)s; }
static char logged[4096];
void ew_logf(ew_system *s, const char *fmt, ...)
{
    const size_t have = strlen(logged);
    va_list a;

    (void)s;
    va_start(a, fmt);
    vsnprintf(logged + have, sizeof(logged) - have, fmt, a);
    va_end(a);
    snprintf(logged + strlen(logged), sizeof(logged) - strlen(logged), "|");
}
unsigned ew_app_count(const ew_system *s) { (void)s; return NAPPS; }
const ew_app_def *ew_app_at(const ew_system *s, unsigned i) { (void)s; return &k_apps[i]; }
const ew_app_def *ew_app_find(const ew_system *s, const char *id) { unsigned i; (void)s; for (i = 0; i < NAPPS; ++i) { if (strcmp(k_apps[i].id, id) == 0) { return &k_apps[i]; } } return NULL; }
int ew_app_exists(ew_system *s, const char *id) { return ew_app_find(s, id) != NULL; }
void ew_overlay_note_ask(ew_system *s) { (void)s; }
int ew_install_call(ew_system *s, const char *m, const uint8_t *a, size_t n, uint8_t *o, size_t c, size_t *l) { (void)s; (void)m; (void)a; (void)n; (void)o; (void)c; (void)l; return -1; }
int ew_install_request(ew_system *s, int op, const char *id, char *err, size_t cap) { (void)s; (void)op; (void)id; (void)err; (void)cap; return -1; }
#ifndef ew_usb_calling
int ew_usb_calling(const ew_system *s) { (void)s; return 0; }
#endif
#ifndef ew_usb_hides
int ew_usb_hides(const ew_system *s, const ew_app_def *owner) { (void)s; (void)owner; return 0; }
#endif
void node_set_ghost_scale(node *n, unsigned pct) { (void)n; (void)pct; }
void node_set_quick_start(node *n, int on) { (void)n; (void)on; }
int rt_deliver(rt *r, const uint8_t *msg, size_t n) { (void)r; (void)msg; (void)n; return 0; }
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

/* ---- the commands */
static void boot(void)
{
    uint8_t *out = S.outbuf, *arg = S.argbuf;

    logged[0] = '\0';
    ew_widgets_free(&S);
    free(S.store);
    memset(&S, 0, sizeof(S));
    S.outbuf = out != NULL ? out : (uint8_t *)malloc(EW_OUT_MAX);
    S.argbuf = arg != NULL ? arg : (uint8_t *)malloc(EW_ARG_MAX);
    S.p.shell = &shell;
    S.kr.keys = &shell.keys;
    S.p.now_ms = t_now;
    if (!no_store) { S.p.kv_get = t_get; S.p.kv_put = t_put; S.p.kv_del = t_del; }
    S.lcaps[S.nlcaps++].kind = "display.scene";       /* the device has a screen of its own: drawing on it is not controlling another device */
    ew_settings_load(&S);
    ew_widgets_init(&S);
    ew_store_load(&S, &k_apps[1]);
    S.fg_kind = EW_FG_APP;
    S.fg_def = &k_apps[1];
}

static size_t unhex(const char *h, uint8_t *b, size_t cap)
{
    size_t n = 0;
    unsigned v;

    while (n < cap && sscanf(h + 2u * n, "%2x", &v) == 1) { b[n++] = (uint8_t)v; }
    return n;
}
static void hex(const uint8_t *b, size_t n) { size_t i; for (i = 0; i < n; ++i) { printf("%02x", b[i]); } }

static void run(const char *cmd)
{
    static uint8_t in[20000], init[20000];
    char a[16] = "", b[64] = "";
    int at = 0;
    unsigned i;

    if (sscanf(cmd, "store %15s", a) == 1) {
        full = strcmp(a, "full") == 0;
        no_store = strcmp(a, "none") == 0;
        printf("{}\n");
    } else if (sscanf(cmd, "record %63s %n", b, &at) == 1) {
        const size_t n = unhex(cmd + at, in, sizeof(in));
        printf("{\"rc\": %d}\n", t_put(NULL, b, in, n));
    } else if (sscanf(cmd, "spoil %63s", b) == 1) {
        rec(b)->spoiled = 1;
        printf("{}\n");
    } else if (strcmp(cmd, "started") == 0) {
        ncbor_w w;
        ncbor_w_init(&w, init, sizeof(init));
        (void)ew_store_put_init(&S, &w);
        printf("{\"store\": \"");
        hex(init, w.len);
        printf("\", \"log\": \"%s\"}\n", logged);
    } else if (strcmp(cmd, "boot") == 0) {
        boot();
        printf("{}\n");
    } else if (sscanf(cmd, "call %15s %31s %n", a, b, &at) == 2) {
        const size_t n = unhex(cmd + at, in, sizeof(in));
        size_t r;
        S.fg_def = &k_apps[0];
        r = strcmp(a, "settings") == 0 ? ew_prov_settings(&S, b, in, n) : ew_prov_widget(&S, b, in, n);
        S.fg_def = &k_apps[1];
        printf("{\"out\": \"");
        hex(S.outbuf, r);
        printf("\"}\n");
    } else if (sscanf(cmd, "keep %31s %n", b, &at) == 1) {
        const size_t n = unhex(cmd + at, in, sizeof(in));
        ew_store_set(&S, b, strlen(b), in, n, 0);
        printf("{}\n");
    } else if (strcmp(cmd, "turn") == 0 || strcmp(cmd, "stop") == 0) {
        ew_store_flush(&S, cmd[0] == 's');
        printf("{}\n");
    } else if (sscanf(cmd, "wait %u", &i) == 1) {
        now += i;
        printf("{}\n");
    } else if (strcmp(cmd, "state") == 0) {
        const record *r = rec("store.todo");
        printf("{\"set\": [");
        for (i = 0; i < EW_SYSSET_COUNT; ++i) { printf("%s%d", i ? ", " : "", ew_system_setting(&S, (int)i)); }
        printf("], \"home\": [");
        for (i = 0; i < S.nwidgets; ++i) { printf("%s[\"%s\", %s]", i ? ", " : "", S.widgets[i].app, S.widgets[i].shown ? "true" : "false"); }
        printf("], \"kept\": \"");
        if (r != NULL) { hex(r->v, r->n); }
        printf("\", \"tries\": %u, \"sleep\": %d}\n", tries, ew_store_wait_ms(&S, now));
    } else {
        printf("{\"bad\": 1}\n");
    }
}

int main(void)
{
    static char line[65536];

    boot();
    while (fgets(line, sizeof(line), stdin) != NULL) {
        line[strcspn(line, "\n")] = '\0';
        run(line);
        fflush(stdout);
    }
    return 0;
}
