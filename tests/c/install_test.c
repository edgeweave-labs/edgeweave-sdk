#define _POSIX_C_SOURCE 200809L
/*
 * install-test: the installer of the device (install.c, appcat.c, app_package.c) on two storages in memory whose power can go, or whose writes can fail, at any step.
 * Commands on stdin, one JSON line each for tests/test_install_power.py. <store> is 0 (the card) or 1 (the internal storage).
 *   wipe                        both storages empty, the device off
 *   file <store> <path> <hex>   a file (its folders are made)         dir <store> <path>    an empty folder
 *   boot                        the device starts: ew_install_recover, then the catalogue is read
 *   call <method> <hex>         sys.install.<method> (`-` = no arguments)          step      one turn of the ui task (ew_install_step)
 *   ask remove|rollback <id>    ew_install_request, as the settings page asks it   wait <ms> time goes by
 *   cut <k>                     the power goes at the k-th change of a storage from now (0 = the next one): it does not happen, or half of it when it is a write. The device is off until `boot`
 *   fail <k> <n>                the changes k to k+n-1 from now fail             changes   how many changes there were since `boot`, `cut` or `fail`
 *   apps                        the catalogue                                     ls <store>  every folder and file (hex)
 */
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include BOARD_HEADER

#include "ew_sys_priv.h"

/* ---- a storage: a flat list of paths */
#define NODES 512
typedef struct { char path[96]; int is_dir; uint8_t *data; size_t len; } item;
typedef struct { item *n[NODES]; unsigned c; } disk;
static disk disks[EW_STORE_COUNT];
static jmp_buf power;
static long changes, cut_at = -1, fail_from = -1, fail_n;

/* one change of a storage is about to happen: 0 = it does, -1 = it fails, 1 = the power goes while it happens */
static int change(void)
{
    const long k = changes++;

    if (cut_at >= 0 && k == cut_at) { return 1; }
    return fail_from >= 0 && k >= fail_from && k < fail_from + fail_n ? -1 : 0;
}

static item *find(disk *d, const char *path)
{
    unsigned i;

    for (i = 0; i < d->c; ++i) { if (strcmp(d->n[i]->path, path) == 0) { return d->n[i]; } }
    return NULL;
}

static item *add(disk *d, const char *path, int is_dir)
{
    item *n = find(d, path);

    if (n != NULL) { return n; }
    if (d->c == NODES || strlen(path) >= sizeof(n->path)) { fprintf(stderr, "the disk of the test is too small\n"); exit(3); }
    n = (item *)calloc(1, sizeof(*n));
    strcpy(n->path, path);
    n->is_dir = is_dir;
    d->n[d->c++] = n;
    return n;
}

static int parent_ok(disk *d, const char *path)
{
    char dir[96];
    char *slash;
    const item *n;

    snprintf(dir, sizeof(dir), "%s", path);
    slash = strrchr(dir, '/');
    if (slash == NULL) { return 1; }
    *slash = '\0';
    n = find(d, dir);
    return n != NULL && n->is_dir;
}

static int under(const char *path, const char *dir) { const size_t k = strlen(dir); return strncmp(path, dir, k) == 0 && path[k] == '/'; }

static int d_present(void *c) { (void)c; return 1; }
static int d_list(void *c, const char *dir, ew_fs_visit visit, void *user)
{
    disk *d = (disk *)c;
    const item *n = find(d, dir);
    unsigned i;

    if (n == NULL || !n->is_dir) { return -1; }
    for (i = 0; i < d->c; ++i) {
        const char *p = d->n[i]->path;
        if (under(p, dir) && strchr(p + strlen(dir) + 1, '/') == NULL && visit(user, p + strlen(dir) + 1, d->n[i]->is_dir) != 0) { break; }
    }
    return 0;
}
static int d_stat(void *c, const char *path, int *is_dir, size_t *len)
{
    const item *n = find((disk *)c, path);

    if (n == NULL) { return -1; }
    *is_dir = n->is_dir;
    *len = n->is_dir ? 0u : n->len;
    return 0;
}
static int d_read(void *c, const char *path, size_t off, void *buf, size_t cap, size_t *len)
{
    const item *n = find((disk *)c, path);

    if (n == NULL || n->is_dir || off > n->len) { return -1; }
    *len = n->len - off < cap ? n->len - off : cap;
    if (*len > 0u) { memcpy(buf, n->data + off, *len); }
    return 0;
}
static int d_mkdir(void *c, const char *path)
{
    disk *d = (disk *)c;
    const item *n = find(d, path);
    int rc;

    if (n != NULL) { return n->is_dir ? 0 : -1; }
    if (!parent_ok(d, path)) { return -1; }
    rc = change();
    if (rc > 0) { longjmp(power, 1); }
    if (rc < 0) { return -1; }
    (void)add(d, path, 1);
    return 0;
}
static int d_write(void *c, const char *path, size_t off, const void *data, size_t len)
{
    disk *d = (disk *)c;
    item *n = find(d, path);
    int rc;

    if (!parent_ok(d, path) || (n != NULL && n->is_dir) || (off > 0u && (n == NULL || n->len != off))) { return -1; }
    rc = change();
    if (rc < 0) { return -1; }
    if (n == NULL) { n = add(d, path, 0); }
    if (rc > 0) { len /= 2u; }
    n->data = (uint8_t *)realloc(n->data, off + len + 1u);
    if (len > 0u) { memcpy(n->data + off, data, len); }
    n->len = off + len;
    if (rc > 0) { longjmp(power, 1); }
    return 0;
}
static int d_rename(void *c, const char *from, const char *to)
{
    disk *d = (disk *)c;
    const size_t k = strlen(from);
    unsigned i;
    int rc;

    if (find(d, from) == NULL || find(d, to) != NULL || !parent_ok(d, to)) { return -1; }
    rc = change();
    if (rc > 0) { longjmp(power, 1); }
    if (rc < 0) { return -1; }
    for (i = 0; i < d->c; ++i) {
        item *n = d->n[i];
        if (strcmp(n->path, from) == 0 || under(n->path, from)) {
            char p[200];
            snprintf(p, sizeof(p), "%s%s", to, n->path + k);
            if (strlen(p) >= sizeof(n->path)) { return -1; }
            strcpy(n->path, p);
        }
    }
    return 0;
}
static void drop(disk *d, unsigned i) { free(d->n[i]->data); free(d->n[i]); d->n[i] = d->n[--d->c]; }      /* the last one takes its place: the order of a folder is not one to rely on */
static int d_remove(void *c, const char *path)
{
    disk *d = (disk *)c;
    unsigned i;
    int rc;

    for (i = 0; i < d->c; ++i) { if (under(d->n[i]->path, path)) { return -1; } }
    if (find(d, path) == NULL) { return -1; }
    rc = change();
    if (rc > 0) { longjmp(power, 1); }
    if (rc < 0) { return -1; }
    for (i = 0; i < d->c; ++i) { if (strcmp(d->n[i]->path, path) == 0) { drop(d, i); break; } }
    return 0;
}
static const ew_fs fs_of[EW_STORE_COUNT] = {
    {&disks[0], d_present, d_list, d_stat, d_read, d_mkdir, d_write, d_rename, d_remove, NULL},
    {&disks[1], d_present, d_list, d_stat, d_read, d_mkdir, d_write, d_rename, d_remove, NULL},
};

/* ---- what the files under test use of the rest of the system layer */
static ew_system S;
static uint32_t now = 1000;
static unsigned dropped;                                     /* how often the data of an app was dropped */
static char notice[256];
const ew_app_pkg ew_builtin_apps[1];
const unsigned ew_builtin_apps_count = 0u;
const ew_kind_def ew_catalog[1];
const unsigned ew_catalog_count = 0u;
static uint32_t t_now(void *c) { (void)c; return now; }
void *ew_alloc(ew_system *s, size_t n) { (void)s; return malloc(n); }
void ew_free(ew_system *s, void *p) { (void)s; free(p); }
void ew_lock(ew_system *s) { (void)s; }
void ew_unlock(ew_system *s) { (void)s; }
void ew_logf(ew_system *s, const char *fmt, ...) { (void)s; (void)fmt; }
void ew_overlay_close(ew_system *s, const char *why) { (void)s; (void)why; }
void ew_fg_stop(ew_system *s) { (void)s; }
void ew_fg_go_home(ew_system *s, const char *why) { (void)s; (void)why; }
void ew_pass_apps_changed(ew_system *s) { (void)s; }
void ew_widgets_declare(ew_system *s) { (void)s; }
void ew_res_dirty(ew_system *s) { (void)s; }
void ew_app_data_drop(ew_system *s, const char *id) { (void)s; (void)id; ++dropped; }
void ew_apps_notify_changed(ew_system *s, const char *op, const char *id, int ok) { (void)s; (void)op; (void)id; (void)ok; }
int ew_perm_set(ew_system *s, const ew_app_def *d, int perm, int mode) { (void)s; (void)d; (void)perm; (void)mode; return 0; }
void ew_system_notify_post(ew_system *s, const char *level, const char *title, const char *text) { (void)s; (void)level; snprintf(notice, sizeof(notice), "%s|%s", title, text); }

/* ---- the commands */
static char line[400000];
static uint8_t in[200000], out[8192];

static size_t unhex(const char *h, uint8_t *b, size_t cap)
{
    size_t n = 0;
    unsigned v;

    while (n < cap && sscanf(h + 2u * n, "%2x", &v) == 1) { b[n++] = (uint8_t)v; }
    return n;
}
static void hex(const uint8_t *b, size_t n) { size_t i; for (i = 0; i < n; ++i) { printf("%02x", b[i]); } }

static void run(char *cmd)
{
    char a[16] = "", b[96] = "";
    int st = 0, at = 0;
    unsigned i;

    if (sscanf(cmd, "file %d %95s %n", &st, b, &at) == 2) {
        char *q;
        item *n;
        for (q = strchr(b, '/'); q != NULL; q = strchr(q + 1, '/')) { *q = '\0'; (void)add(&disks[st], b, 1); *q = '/'; }
        n = add(&disks[st], b, 0);
        n->len = unhex(cmd + at, in, sizeof(in));
        n->data = (uint8_t *)realloc(n->data, n->len + 1u);
        memcpy(n->data, in, n->len);
        printf("{}\n");
    } else if (sscanf(cmd, "dir %d %95s", &st, b) == 2) {
        (void)add(&disks[st], "apps", 1);
        (void)add(&disks[st], b, 1);
        printf("{}\n");
    } else if (strcmp(cmd, "wipe") == 0) {
        for (st = 0; st < EW_STORE_COUNT; ++st) { while (disks[st].c > 0u) { drop(&disks[st], disks[st].c - 1u); } }
        printf("{}\n");
    } else if (strcmp(cmd, "boot") == 0) {
        memset(&S, 0, sizeof(S));
        S.p.fs[0] = &fs_of[0];
        S.p.fs[1] = &fs_of[1];
        S.p.now_ms = t_now;
        changes = 0;
        ew_install_recover(&S);
        ew_appcat_scan(&S);
        printf("{}\n");
    } else if (sscanf(cmd, "call %15s %n", a, &at) == 1) {
        size_t n = 0;
        const int rc = ew_install_call(&S, a, in, unhex(cmd + at, in, sizeof(in)), out, sizeof(out), &n);
        printf("{\"rc\": %d, \"out\": \"", rc);
        hex(out, rc == 0 ? n : 0u);
        printf("\"}\n");
    } else if (sscanf(cmd, "ask %15s %95s", a, b) == 2) {
        char err[96];
        const int rc = ew_install_request(&S, strcmp(a, "remove") == 0 ? OP_REMOVE : OP_ROLLBACK, b, err, sizeof(err));
        printf("{\"rc\": %d, \"error\": \"%s\"}\n", rc, err);
    } else if (strcmp(cmd, "step") == 0) {
        dropped = 0;
        notice[0] = '\0';
        ew_install_step(&S);
        printf("{\"dropped\": %u, \"notice\": \"%s\"}\n", dropped, notice);
    } else if (sscanf(cmd, "wait %d", &st) == 1) {
        now += (uint32_t)st;
        printf("{}\n");
    } else if (sscanf(cmd, "cut %ld", &cut_at) == 1) {
        changes = 0;
        printf("{}\n");
    } else if (sscanf(cmd, "fail %ld %ld", &fail_from, &fail_n) == 2) {
        changes = 0;
        printf("{}\n");
    } else if (strcmp(cmd, "changes") == 0) {
        printf("{\"changes\": %ld}\n", changes);
    } else if (strcmp(cmd, "apps") == 0) {
        printf("{");
        for (i = 0; i < S.napps; ++i) { printf("%s\"%s\": [%d, \"%s\", %d]", i ? ", " : "", S.apps[i]->id, S.apps[i]->src - 1, S.apps[i]->version, S.apps[i]->has_prev); }
        printf("}\n");
    } else if (sscanf(cmd, "ls %d", &st) == 1) {
        printf("{");
        for (i = 0; i < disks[st].c; ++i) {
            const item *n = disks[st].n[i];
            printf("%s\"%s\": ", i ? ", " : "", n->path);
            if (n->is_dir) { printf("null"); } else { printf("\""); hex(n->data, n->len); printf("\""); }
        }
        printf("}\n");
    } else {
        printf("{\"unknown\": 1}\n");
    }
}

int main(void)
{
    while (fgets(line, sizeof(line), stdin) != NULL) {
        line[strcspn(line, "\n")] = '\0';
        if (setjmp(power) == 0) {
            run(line);
        } else {
            cut_at = -1;
            printf("{\"off\": 1}\n");
        }
        fflush(stdout);
    }
    return 0;
}
