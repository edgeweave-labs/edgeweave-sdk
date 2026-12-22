/* See include/ew_solo_idf.h. */
#include "ew_solo_idf.h"

#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "ew_board_hw.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "ew_app";
#define CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#define STACK_BYTES 12288
#define STACK_KEEP 4096                          /* left when Lua says "C stack overflow": the call that is running then (a message as CBOR, a line of the log) */
/* What stays free while an app runs. The allocator of the app never goes below it: the packets and the sessions of the node come out of it, and they are what is needed to replace a bad app. */
#define FLOOR 12288u
/* What the link takes from the heap after the app has started (the order of the two is not fixed: an app does not wait for the network). Measured or from the vendor's tables, see docs/design/small-devices.md. */
#if EW_LINK_WIFI
#define RESERVE_WIFI 40960u
#else
#define RESERVE_WIFI 0u
#endif
#if EW_LINK_BLE
#define RESERVE_BLE 32768u
#else
#define RESERVE_BLE 0u
#endif
#if EW_LINK_ETHERNET
#define RESERVE_ETH 32768u
#else
#define RESERVE_ETH 0u
#endif

static ew_solo *g_solo;
static TaskHandle_t g_task;
static size_t g_base, g_reserve = RESERVE_WIFI + RESERVE_BLE + RESERVE_ETH;
static const esp_partition_t *g_part;
static StackType_t *g_stack;
static StaticTask_t g_tcb;

static void *p_alloc(void *ctx, void *ptr, size_t n)
{
    size_t had;

    (void)ctx;
    if (n == 0u) {
        heap_caps_free(ptr);
        return NULL;
    }
    had = ptr != NULL ? heap_caps_get_allocated_size(ptr) : 0u;
    if (n > had && heap_caps_get_free_size(CAPS) < FLOOR + (n - had)) {
        return NULL;                             /* Lua collects its garbage and tries again; then the app gets a memory error, and the node still has room */
    }
    return heap_caps_realloc(ptr, n, CAPS);
}

/* While the link is down its memory is free, and it is not the app's: the smaller of what is free now and what is left of the start without the link. */
static size_t p_room(void *ctx)
{
    const size_t now = heap_caps_get_free_size(CAPS), later = g_base > g_reserve ? g_base - g_reserve : 0u;
    const size_t free_ = now < later ? now : later;

    (void)ctx;
    return free_ > FLOOR ? free_ - FLOOR : 0u;
}

static void p_wake(void *ctx)
{
    (void)ctx;
    if (g_task != NULL) {
        xTaskNotifyGive(g_task);
    }
}

static int p_erase(void *ctx, size_t off, size_t len) { (void)ctx; return esp_partition_erase_range(g_part, off, len) == ESP_OK ? 0 : -1; }
static int p_write(void *ctx, size_t off, const void *data, size_t len) { (void)ctx; return esp_partition_write(g_part, off, data, len) == ESP_OK ? 0 : -1; }

/* The partition for installed apps (board_build.py makes it), readable in place. NULL: this device runs the app of its firmware only. */
static const ew_solo_flash *apps_flash(void)
{
    static ew_solo_flash f;
    static esp_partition_mmap_handle_t h;
    const void *map;

    g_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x42, "ewapps");
    if (g_part == NULL || esp_partition_mmap(g_part, 0, g_part->size, ESP_PARTITION_MMAP_DATA, &map, &h) != ESP_OK) {
        return NULL;
    }
    f.map = map;
    f.size = g_part->size;
    f.erase = p_erase;
    f.write = p_write;
    return &f;
}

static void app_task(void *arg)
{
    ew_solo_info i;
    int state = -1;

    (void)arg;
    for (;;) {
        const int ms = ew_solo_step(g_solo);

        ew_solo_get(g_solo, &i);
        if (i.state != state) {
            state = i.state;
            ESP_LOGI(TAG, "%s state=%d limit=%u app_max=%u free=%u lowest=%u stack_left=%u %s", i.app, i.state, (unsigned)i.limit, (unsigned)i.app_max, (unsigned)heap_caps_get_free_size(CAPS),
                     (unsigned)heap_caps_get_minimum_free_size(CAPS), (unsigned)uxTaskGetStackHighWaterMark(NULL), i.why);
        }
        (void)ulTaskNotifyTake(pdTRUE, ms > 0 ? pdMS_TO_TICKS(ms) + 1 : 1);          /* never 0: the idle task has to run */
    }
}

static void on_ready(node *n)
{
    ew_solo_start(g_solo, n);
    g_base = heap_caps_get_free_size(CAPS);
    g_task = xTaskCreateStatic(app_task, "ew_app", STACK_BYTES, NULL, 1, g_stack, &g_tcb);
}

int ew_solo_idf_attach(ew_node_idf_cfg *cfg, node_platform *plat, const ew_solo_idf_cfg *solo)
{
    static ew_solo_cfg c;

    if (solo != NULL && solo->link_reserve != 0u) {
        g_reserve = solo->link_reserve;
    }
    g_stack = heap_caps_malloc(STACK_BYTES, CAPS);
    if (g_stack != NULL) {
        c.alloc = p_alloc;
        c.room = p_room;
        c.wake = p_wake;
        c.font_for_px = solo != NULL ? solo->font_for_px : NULL;
        c.flash = apps_flash();
        c.builtin = ew_builtin_apps_count != 0u ? &ew_builtin_apps[0] : NULL;
        c.stack_end = (const uint8_t *)g_stack + STACK_KEEP;
        g_solo = ew_solo_new(&c);
    }
    if (g_solo == NULL) {
        ESP_LOGE(TAG, "no memory for an app: the board works as a node");
        heap_caps_free(g_stack);
        return -1;
    }
    ew_solo_attach(g_solo, plat);
    cfg->stay_awake = 1;
    cfg->ready = on_ready;
    return 0;
}

ew_solo *ew_solo_idf_host(void) { return g_solo; }

void ew_solo_idf_memory(ew_solo_idf_mem *out)
{
    out->base = g_base;
    out->reserve = g_reserve;
    out->floor = FLOOR;
    out->lowest = heap_caps_get_minimum_free_size(CAPS);
    out->stack_left = g_task != NULL ? uxTaskGetStackHighWaterMark(g_task) : 0u;
}
