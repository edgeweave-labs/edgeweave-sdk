/* See include/ew_node_idf.h. */
#include "ew_node_priv.h"

#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "soc/soc_caps.h"
#include "weave_contract.h"
#if EW_HAS_FBSTORE
#include "fbstore.h"
#endif

static const char *TAG = "edgeweave";
static const char *const NVS_NAMESPACE = "edgeweave";
#define START_FAILED_SLEEP_S 3600u
#define ROUND_PAUSE_MS 5000
#define BAND_BYTES 4096u                         /* a screen that is drawn in pieces: 8 rows of 480 pixels, 32 of 128 */

static const ew_link *const LINKS[] = {EW_LINK_ORDER};
static const ew_node_idf_cfg *g_cfg;
static const ew_link *g_link;                    /* the one this round uses */
static ew_fail g_fail;
static SemaphoreHandle_t g_lock;
static node g_node;
static int g_wake = NODE_WAKE_OTHER;

/* ---- the link */

static int p_connect(void *ctx)
{
    size_t i;

    (void)ctx;
    for (i = 0; i < sizeof(LINKS) / sizeof(LINKS[0]); ++i) {
        if (LINKS[i]->open(g_cfg, &g_fail) == 0) {
            g_link = LINKS[i];
            ESP_LOGI(TAG, "connected over %s", g_link->name);
            return 0;
        }
        ESP_LOGW(TAG, "%s: no way to the hub (step %d, reason %d)", LINKS[i]->name, g_fail.step, g_fail.raw);
    }
    return -1;
}

static int p_fail(void *ctx) { (void)ctx; return g_fail.code; }

static int p_fail_detail(void *ctx, int *step, int *raw)
{
    (void)ctx;
    *step = g_fail.step;
    *raw = g_fail.raw;
    return 0;
}

static int p_send(void *ctx, const uint8_t *b, size_t n) { (void)ctx; return g_link != NULL ? g_link->send(b, n) : -1; }
static int p_recv(void *ctx, uint8_t *b, size_t cap, int timeout_ms) { (void)ctx; return g_link != NULL ? g_link->recv(b, cap, timeout_ms) : -1; }
static uint16_t p_max_frame(void *ctx) { (void)ctx; return g_link != NULL && g_link->max_frame != NULL ? g_link->max_frame() : 0u; }

static void p_close(void *ctx)
{
    (void)ctx;
    if (g_link != NULL) {
        g_link->close();
        g_link = NULL;
    }
}

/* ---- the small things */

static uint32_t p_now(void *ctx) { (void)ctx; return (uint32_t)(esp_timer_get_time() / 1000); }
static int p_random(void *ctx, void *buf, size_t n) { (void)ctx; esp_fill_random(buf, n); return 0; }
static void p_log(void *ctx, const char *line) { (void)ctx; ESP_LOGI(TAG, "%s", line); }
static void p_lock(void *ctx) { (void)ctx; xSemaphoreTakeRecursive(g_lock, portMAX_DELAY); }
static void p_unlock(void *ctx) { (void)ctx; xSemaphoreGiveRecursive(g_lock); }
static int p_wake(void *ctx) { (void)ctx; return g_wake; }

static int p_get(void *ctx, const char *key, void *buf, size_t cap)
{
    nvs_handle_t h;
    size_t len = cap;
    esp_err_t e;

    (void)ctx;
#if EW_HAS_FBSTORE
    if (strcmp(key, "fb") == 0) {
        return fbstore_get(buf, cap);
    }
#endif
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return -1;
    }
    e = nvs_get_blob(h, key, buf, &len);
    nvs_close(h);
    return e == ESP_OK ? (int)len : -1;
}

static int p_put(void *ctx, const char *key, const void *buf, size_t len)
{
    nvs_handle_t h;
    esp_err_t e;

    (void)ctx;
    if (strcmp(key, "fb") == 0) {                /* the picture has a partition of its own or no place at all: never the settings, which it would fill */
#if EW_HAS_FBSTORE
        return fbstore_put(buf, len);
#else
        return -1;
#endif
    }
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        return -1;
    }
    e = nvs_set_blob(h, key, buf, len);
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    return e == ESP_OK ? 0 : -1;
}

/* ---- the key: pressed and let go is a click */

int ew_button_pressed(void) { return g_cfg != NULL && g_cfg->button_gpio >= 0 && gpio_get_level((gpio_num_t)g_cfg->button_gpio) == 0; }

static int p_button(void *ctx)
{
    static int down;
    const int pressed = ew_button_pressed();
    const int clicked = down && !pressed;

    (void)ctx;
    down = pressed;
    return clicked ? 3 : 0;
}

static void button_init(int gpio)
{
    const gpio_config_t io = {.pin_bit_mask = 1ULL << gpio, .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE, .pull_down_en = GPIO_PULLDOWN_DISABLE, .intr_type = GPIO_INTR_DISABLE};

    ESP_ERROR_CHECK_WITHOUT_ABORT(gpio_config(&io));
}

/* Every chip has one of two ways to be woken by a pin from a deep sleep: the RTC controller (ext1), or the GPIO wake-up of the C2 and C3. */
static void button_wakes(int gpio)
{
    esp_err_t e = ESP_ERR_NOT_SUPPORTED;

    if (!esp_sleep_is_valid_wakeup_gpio((gpio_num_t)gpio)) {
        ESP_LOGW(TAG, "GPIO%d cannot wake this chip from a deep sleep: only the timer does", gpio);
        return;
    }
#if SOC_PM_SUPPORT_EXT1_WAKEUP && CONFIG_IDF_TARGET_ESP32
    e = esp_sleep_enable_ext1_wakeup_io(1ULL << gpio, ESP_EXT1_WAKEUP_ALL_LOW);     /* one pin: "all low" is "it is low"; the ESP32 has no ANY_LOW */
#elif SOC_PM_SUPPORT_EXT1_WAKEUP
    e = esp_sleep_enable_ext1_wakeup_io(1ULL << gpio, ESP_EXT1_WAKEUP_ANY_LOW);
#elif SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
    e = esp_deep_sleep_enable_gpio_wakeup(1ULL << gpio, ESP_GPIO_WAKEUP_GPIO_LOW);
#endif
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "the key does not wake the node: %s", esp_err_to_name(e));
    }
}

/* ---- sleep */

static int wake_reason(void)
{
    switch (esp_sleep_get_wakeup_cause()) {
    case ESP_SLEEP_WAKEUP_TIMER:
        return NODE_WAKE_TIMER;
    case ESP_SLEEP_WAKEUP_EXT0:
    case ESP_SLEEP_WAKEUP_EXT1:
    case ESP_SLEEP_WAKEUP_GPIO:
        return NODE_WAKE_BUTTON;
    case ESP_SLEEP_WAKEUP_UNDEFINED:
        return NODE_WAKE_FIRST_BOOT;             /* power on or restart: not out of a sleep */
    default:
        return NODE_WAKE_OTHER;
    }
}

static void p_sleep(void *ctx, uint32_t seconds)
{
    (void)ctx;
    if (g_cfg->stay_awake) {                     /* a node on mains power: the pause between two rounds */
        vTaskDelay(pdMS_TO_TICKS(ROUND_PAUSE_MS));
        return;
    }
    ESP_LOGI(TAG, "sleeping %u s", (unsigned)seconds);
    if (g_cfg->button_gpio >= 0) {
        button_wakes(g_cfg->button_gpio);
    }
    if (g_cfg->before_sleep != NULL) {
        g_cfg->before_sleep(seconds);
    }
    esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000ULL);
    esp_deep_sleep_start();
}

static void p_wait(void *ctx, uint32_t ms)
{
    (void)ctx;
    vTaskDelay(pdMS_TO_TICKS(ms) + 1u);
}

/* ---- the node */

#if !EW_HAS_FBSTORE
/* Earlier firmware wrote the picture of a screen that lights itself into the settings partition (128x128 in four colours is a sixth of it). Give the room back, once. */
static void drop_old_picture(void)
{
    nvs_handle_t h;

    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (nvs_erase_key(h, "fb") == ESP_OK) {
        (void)nvs_erase_key(h, "fbmark");
        (void)nvs_commit(h);
        ESP_LOGI(TAG, "the picture an earlier firmware kept in the settings partition is gone");
    }
    nvs_close(h);
}
#endif

void ew_node_idf_start(void)
{
    esp_err_t e;

    ew_node_compat_start();                      /* before anything logs */
    g_wake = wake_reason();
    e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {      /* the partition cannot be read by this version: start with an empty one (what node_core keeps there is rebuilt) */
        ESP_LOGW(TAG, "the store is not readable (%s), it starts empty", esp_err_to_name(e));
        ESP_ERROR_CHECK_WITHOUT_ABORT(nvs_flash_erase());
        e = nvs_flash_init();
    }
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "no store: %s", esp_err_to_name(e));
    }
#if !EW_HAS_FBSTORE
    drop_old_picture();
#endif
}

void ew_node_idf_platform(const ew_node_idf_cfg *cfg, node_platform *plat)
{
    g_cfg = cfg;
    if (g_lock == NULL) {
        g_lock = xSemaphoreCreateRecursiveMutex();
    }
    memset(plat, 0, sizeof(*plat));
    ew_node_compat_attach(plat);
    ew_crash_attach(plat);
    plat->net_connect = p_connect;
    plat->net_fail = p_fail;
    plat->net_fail_detail = p_fail_detail;
    plat->net_send = p_send;
    plat->net_recv = p_recv;
    plat->net_close = p_close;
    plat->transport_max_frame = p_max_frame;
    plat->now_ms = p_now;
    plat->random = p_random;
    plat->store_get = p_get;
    plat->store_put = p_put;
    plat->wake_reason = p_wake;
    plat->deep_sleep = p_sleep;
    plat->wait_ms = p_wait;
    plat->log = p_log;
    plat->lock = p_lock;
    plat->unlock = p_unlock;
    if (cfg->button_gpio >= 0) {
        button_init(cfg->button_gpio);
        plat->poll_button = p_button;
    }
#if SOC_USB_SERIAL_JTAG_SUPPORTED
    plat->wired_present = ew_wired_present;
    plat->wired_wait = ew_wired_wait;
#endif
}

/* The framebuffer with the room for the picture of the panel; without that room a smaller one (every refresh is then a full one, node_core says so in the log). */
static uint8_t *take_framebuffer(const node_board *b, const node_platform *plat, size_t *size)
{
    const size_t want = node_fb_needed(b), least = (size_t)b->scene.width * (size_t)b->scene.height;
    uint8_t *fb = NULL;

    *size = 0u;
    if (want == 0u) {
        return NULL;                             /* no screen */
    }
#if EW_BOARD_PSRAM
    fb = heap_caps_malloc(want, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    if (b->emissive && plat->display_rows != NULL && least > BAND_BYTES) {
        const size_t rows = BAND_BYTES / b->scene.width;

        *size = (rows != 0u ? rows : 1u) * b->scene.width;
        return heap_caps_malloc(*size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
#endif
    (void)plat;
    if (fb == NULL) {
        fb = heap_caps_malloc(want, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    *size = want;
    if (fb == NULL) {
        fb = heap_caps_malloc(least, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        *size = least;
    }
    return fb;
}

void ew_node_idf_run(const ew_node_idf_cfg *cfg, const node_platform *plat)
{
    node_config c;
    size_t fb_size = 0u;
    uint8_t *fb = take_framebuffer(cfg->board, plat, &fb_size);

    node_config_defaults(&c);
    c.board = cfg->board;
    c.name = cfg->name;
    c.key = cfg->key;
    c.key_len = cfg->key_len;
    c.fw_version = cfg->fw_version;
    c.deep = !cfg->stay_awake;
    c.awake_forever = cfg->stay_awake;
    ESP_LOGI(TAG, "board=%s chip=%s level=%s free_internal=%u largest=%u", cfg->board->board, EW_CHIP, EW_BOARD_LEVEL, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    if (node_init(&g_node, &c, plat, fb, fb_size) != 0) {
        ESP_LOGE(TAG, "the node does not start: no memory for the framebuffer (%u bytes) or a callback is missing", (unsigned)node_fb_needed(cfg->board));
        ew_node_compat_give_up(plat, "the node does not start");
        esp_sleep_enable_timer_wakeup((uint64_t)START_FAILED_SLEEP_S * 1000000ULL);
        esp_deep_sleep_start();
    }
    if (cfg->ready != NULL) {
        cfg->ready(&g_node);
    }
    for (;;) {
        if (node_run_cycle(&g_node) != 0) {      /* the platform failed (not the network: that is a round with a longer sleep) */
            vTaskDelay(pdMS_TO_TICKS(ROUND_PAUSE_MS));
        }
    }
}
