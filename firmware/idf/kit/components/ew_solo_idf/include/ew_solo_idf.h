/* One app on the device itself, for a board whose chip has no PSRAM (docs/design/small-devices.md): the ESP-IDF side of firmware/ew_solo. The profile says `[firmware] apps = "one"`; app_main adds one line:
 *
 *     ew_node_idf_start();
 *     ew_node_idf_platform(&cfg, &plat);
 *     plat.display_rows = my_panel_rows;         // the callbacks of the board, as for any node
 *     ew_solo_idf_attach(&cfg, &plat, NULL);     // last: it takes the inputs and the screen for the app
 *     ew_node_idf_run(&cfg, &plat);
 *
 * The app is the one built into the firmware (EW_APP_DIR, see kit.cmake) or the one the Hub installed, which comes first. The device stays awake: an app that runs here is lost by a deep sleep, so a board that sleeps between
 * rounds keeps its apps on the Hub. */
#ifndef EW_SOLO_IDF_H
#define EW_SOLO_IDF_H

#include "ew_node_idf.h"
#include "ew_solo.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const ew_font *(*font_for_px)(void *ctx, int px);     /* raster.text for an app: the fonts of the board; NULL = none (an app that needs it is told so) */
    size_t link_reserve;                                  /* bytes the link to the Hub takes when it is up; 0 = the default for the links of this board */
} ew_solo_idf_cfg;

/* 0 on success. -1 (logged): the board works as a node without an app. */
int ew_solo_idf_attach(ew_node_idf_cfg *cfg, node_platform *plat, const ew_solo_idf_cfg *solo);
/* The host, for its state (ew_solo_get); NULL before ew_solo_idf_attach. */
ew_solo *ew_solo_idf_host(void);

typedef struct {
    size_t base;                                          /* free when the app's task started, before the link to the Hub was up */
    size_t reserve, floor;                                /* what is kept for the link, and for everything else */
    size_t lowest;                                        /* the least that was free since the start of the device */
    size_t stack_left;                                    /* of the app's task, at its deepest */
} ew_solo_idf_mem;
void ew_solo_idf_memory(ew_solo_idf_mem *out);

#ifdef __cplusplus
}
#endif
#endif
