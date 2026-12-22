/* ew_solo: the host of one app on a device whose chip has no PSRAM (docs/design/small-devices.md). Portable C, no platform header.
 *
 * The device system layer (firmware/ew_system) keeps a home screen, many apps, overlays, notifications and 64 KB buffers: with one Lua heap that is far more than an ESP32-C3 has. This host runs exactly one app and gives
 * it the same contract: the same runtime and libraries (runtime/), the same package (app.cbor and Lua files), the same messages (ew_system/app_msg.c), the same sys.install for the Hub, weave.store, and the capabilities of
 * this board. What it does not have it says before the app starts, in a sentence: an app that needs a capability this device lacks, or more memory than it can give, is not started, and the Hub is told so when it installs it.
 *
 * Two tasks: the node's (node_run_cycle; ew_solo_attach puts this host into its platform table) and the app's (ew_solo_step in a loop). */
#ifndef EW_SOLO_H
#define EW_SOLO_H

#include <stddef.h>
#include <stdint.h>

#include "ew_apps.h"
#include "ew_font.h"
#include "node_core.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ew_solo ew_solo;

#ifndef EW_SOLO_STORE_MAX
#define EW_SOLO_STORE_MAX 2048u          /* weave.store of the app (CBOR); the app reads the number with weave.store.limit() */
#endif
#ifndef EW_SOLO_WORK
#define EW_SOLO_WORK 8192u               /* kept free for the host itself next to the app: the message on its way, the arguments of a call, a line of text as a picture */
#endif
#define EW_SOLO_RETRY_MS 60000u          /* an app that stopped with an error starts again after this long, or at once at the next key or touch */

/* The flash that keeps installed apps: two equal halves, so that an update never touches the version that runs. `map` is the same bytes, readable at any time: Lua files are compiled from there and never copied. */
typedef struct {
    void *ctx;
    const uint8_t *map;
    size_t size;
    int (*erase)(void *ctx, size_t off, size_t len);                             /* off and len in whole sectors of EW_SOLO_SECTOR; 0 = done */
    int (*write)(void *ctx, size_t off, const void *data, size_t len);
} ew_solo_flash;
#define EW_SOLO_SECTOR 4096u

typedef struct {
    void *ctx;
    void *(*alloc)(void *ctx, void *ptr, size_t n);                              /* realloc; n = 0 releases */
    size_t (*room)(void *ctx);                                                   /* the bytes that can be allocated now without taking what the rest of the device needs to work */
    const ew_font *(*font_for_px)(void *ctx, int px);                            /* raster.text; NULL = this device has no font, and no raster.text */
    const ew_solo_flash *flash;                                                  /* NULL = the app is the one in the firmware, nothing can be installed */
    const ew_app_pkg *builtin;                                                   /* the app in the firmware (runtime/embed_apps.py); NULL = none. An installed app comes first */
    uint64_t instr_limit;                                                        /* per turn; 0 = RT_DEFAULT_INSTR_LIMIT */
    const void *stack_end;                                                       /* the lowest address the stack of the app's task may reach while the app runs: its real end plus a few KB for the last call; NULL = not checked */
    void (*wake)(void *ctx);                                                     /* any task: the app's task should call ew_solo_step now; NULL = it comes by itself often enough */
} ew_solo_cfg;

/* One host per device. NULL: no memory. */
ew_solo *ew_solo_new(const ew_solo_cfg *cfg);
/* Before node_init: takes the inputs (the app's task reads them; the node gets them from here and goes on publishing them to the Hub), sys.install, the readings of the sensors and the say in who draws. */
void ew_solo_attach(ew_solo *s, node_platform *plat);
/* After node_init. */
void ew_solo_start(ew_solo *s, node *n);
/* One round of the app's task. Returns how long it may sleep before the next, in milliseconds. */
int ew_solo_step(ew_solo *s);

/* What is going on, for the log and for tests. */
enum { EW_SOLO_EMPTY = 0, EW_SOLO_RUNNING, EW_SOLO_STOPPED, EW_SOLO_REFUSED, EW_SOLO_INSTALLING };
typedef struct {
    int state;
    char app[28];                        /* the app this is about; "" = none */
    char why[128];                       /* STOPPED: the error; REFUSED: what the app needs and the device lacks */
    size_t app_max;                      /* the largest Lua heap an app can have on this device, measured before the app starts */
    size_t limit, used, peak;            /* of the running app */
} ew_solo_info;
void ew_solo_get(ew_solo *s, ew_solo_info *out);
void ew_solo_free(ew_solo *s);

#ifdef __cplusplus
}
#endif
#endif
