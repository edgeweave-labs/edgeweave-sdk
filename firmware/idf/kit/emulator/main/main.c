/* An app on a chip without PSRAM, in QEMU. The board is a model: a self-lit screen that only counts rows, a key that is pressed every three seconds, a sensor that always says 21.5, an LED that is a variable. The chip, its
 * memory, its flash, ESP-IDF, the node, the runtime and the app are the real ones.
 * QEMU has a network card and no radio. So that the memory is right all the same, what the card takes less than Wi-Fi would (ew_solo_idf_memory: reserve) is taken by blocks nobody uses, once the link is up.
 * One line a second for the tool: "EMU <free> <lowest> <base> <app_max> <limit> <used> <peak> <stack left> <main stack left> <pieces of picture> <led> <state> <app>". */
#include <stdio.h>
#include <string.h>

#include "edgeweave_config.h"
#include "esp_eth.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "ew_board.h"
#include "ew_node_priv.h"
#include "ew_runtime.h"
#include "ew_solo_idf.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "spi_flash_mmap.h"
#if CONFIG_IDF_TARGET_ESP32C3
#include "hal/mmu_ll.h"
#else
bool spi_flash_check_and_flush_cache(size_t start_addr, size_t length);          /* esp_private/cache_utils.h */
#endif

esp_err_t __real_esp_partition_write(const esp_partition_t *p, size_t off, const void *src, size_t n);

#define CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#define PACKET 1600u

static ew_node_idf_cfg g_cfg = {.board = &EDGEWEAVE_BOARD, .name = EW_NODE_NAME, .fw_version = EW_FW_VERSION, .hub_host = EW_HUB_HOST, .hub_port = EW_HUB_PORT, .button_gpio = -1};     /* no key: the hub of the tool asks for none */
static EventGroupHandle_t g_up;
static unsigned g_pieces;
static int g_led;
static TaskHandle_t g_main;

#if CONFIG_IDF_TARGET_ESP32C3
/* QEMU 9.2.2 loses the timer interrupt of the emulated C3 on a busy computer: the tick stands still, with interrupts on and every task waiting. It is rare when the clock is counted by instructions (-icount with a
 * fixed step, emulate_app.py) and the idle task does not use the "wait for interrupt" instruction, and frequent without either of the two. */
void __wrap_esp_cpu_wait_for_intr(void) { }
#endif

/* What is written to the flash is not what a mapped page shows, in QEMU 9.2.2: its flash keeps the last 256 bytes to itself until another page is written, and the C3's cache copies a page only when its entry in the page table
 * changes. (On a chip the write is done when the call returns, and ESP-IDF invalidates the cache.) So that installed apps can be read here: write nothing (0xff) somewhere else, and have the page read again. */
static void flash_seen(const esp_partition_t *p, size_t off, const uint8_t *want, size_t n)
{
    static const uint8_t nothing = 0xff;
    const esp_partition_t *other = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_PHY, NULL);
    const uint8_t *v = strcmp(p->label, "ewapps") == 0 ? spi_flash_phys2cache(p->address + off, SPI_FLASH_MMAP_DATA) : NULL;
    unsigned tries;
    size_t i;

    for (tries = 0; v != NULL && tries < 200u; ++tries) {
        for (i = 0; i < n && v[i] == (want != NULL ? want[i] : 0xffu); ++i) {
        }
        if (i == n) {
            return;
        }
        (void)__real_esp_partition_write(other, 1024u + 256u * (tries & 1u), &nothing, 1);
        vTaskDelay(1);
#if CONFIG_IDF_TARGET_ESP32C3
        {
            const uint32_t id = mmu_ll_get_entry_id(0, (uint32_t)&v[i]), was = mmu_ll_read_entry(0, id);

            mmu_ll_write_entry(0, id, was ^ 1u, MMU_TARGET_FLASH0);
            __asm__ volatile("" ::: "memory");   /* the function writes a plain pointer: without this the compiler leaves the first of the two writes out */
            mmu_ll_write_entry(0, id, was, MMU_TARGET_FLASH0);
        }
#else
        (void)spi_flash_check_and_flush_cache(p->address + off, n);
#endif
    }
    if (v != NULL) {
        ESP_LOGE("emu", "the emulator does not show what was written");
    }
}

esp_err_t __wrap_esp_partition_write(const esp_partition_t *p, size_t off, const void *src, size_t n)
{
    const esp_err_t e = __real_esp_partition_write(p, off, src, n);

    flash_seen(p, off, src, n);
    return e;
}

esp_err_t __real_esp_partition_erase_range(const esp_partition_t *p, size_t off, size_t n);
esp_err_t __wrap_esp_partition_erase_range(const esp_partition_t *p, size_t off, size_t n)
{
    const esp_err_t e = __real_esp_partition_erase_range(p, off, n);

    flash_seen(p, off, NULL, n);
    return e;
}

static char g_host[16];                          /* the computer QEMU runs on is the gateway of its network */

static void on_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base; (void)id;
    snprintf(g_host, sizeof(g_host), IPSTR, IP2STR(&((const ip_event_got_ip_t *)data)->ip_info.gw));
    xEventGroupSetBits(g_up, BIT0);
}

static void card_up(void)
{
    const eth_mac_config_t mc = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t pc = ETH_PHY_DEFAULT_CONFIG();
    const esp_netif_config_t nc = ESP_NETIF_DEFAULT_ETH();
    esp_eth_handle_t eth;
    esp_eth_config_t cfg;
    esp_netif_t *netif;

    pc.autonego_timeout_ms = 100;
    g_up = xEventGroupCreate();
    ESP_ERROR_CHECK(ew_net_init());
    netif = esp_netif_new(&nc);
    cfg = (esp_eth_config_t)ETH_DEFAULT_CONFIG(esp_eth_mac_new_openeth(&mc), esp_eth_phy_new_dp83848(&pc));
    ESP_ERROR_CHECK(esp_eth_driver_install(&cfg, &eth));
    ESP_ERROR_CHECK(esp_netif_attach(netif, esp_eth_new_netif_glue(eth)));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_ip, NULL));
    ESP_ERROR_CHECK(esp_eth_start(eth));
}

/* The port of the tool's hub is another one every run: it writes it into the partition of the radio's calibration, which has no use here. */
static uint16_t hub_port(void)
{
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_PHY, NULL);
    uint8_t b[2] = {0, 0};

    return p != NULL && esp_partition_read(p, 0, b, sizeof(b)) == ESP_OK ? (uint16_t)(b[0] | b[1] << 8) : 0u;
}

static int p_connect(void *ctx)
{
    static int up;
    ew_solo_idf_mem m;
    ew_fail why;

    (void)ctx;
    if (!up) {
        size_t before, held = 0u, card;

        vTaskDelay(pdMS_TO_TICKS(1500));         /* the app has started and is quiet: what the heap loses now is the card's */
        before = heap_caps_get_free_size(CAPS);

        card_up();
        card = before - heap_caps_get_free_size(CAPS);
        ew_solo_idf_memory(&m);
        while (card + held + PACKET <= m.reserve && heap_caps_malloc(PACKET, CAPS) != NULL) {
            held += PACKET;
        }
        ESP_LOGI("emu", "the card takes %u bytes, %u held for the radio", (unsigned)card, (unsigned)held);
        up = 1;
    }
    if ((xEventGroupWaitBits(g_up, BIT0, pdFALSE, pdTRUE, pdMS_TO_TICKS(20000)) & BIT0) == 0) {
        return -1;
    }
    return ew_tcp_open(g_host, hub_port(), &why);
}

static int p_send(void *ctx, const uint8_t *b, size_t n) { (void)ctx; return ew_tcp_send(b, n); }
static int p_recv(void *ctx, uint8_t *b, size_t cap, int timeout_ms) { (void)ctx; return ew_tcp_recv(b, cap, timeout_ms); }
static void p_close(void *ctx) { (void)ctx; ew_tcp_close(); }
static uint16_t p_max_frame(void *ctx) { (void)ctx; return 0u; }
static int p_rows(void *ctx, const uint8_t *px, int width, int y, int rows) { (void)ctx; (void)px; (void)width; (void)y; (void)rows; ++g_pieces; return 0; }
static int p_led(void *ctx, const char *color, int on) { (void)ctx; (void)color; g_led = on; return 0; }

static int p_sensor(void *ctx, int which, double *value)
{
    (void)ctx;
    *value = 21.5;
    return which == NODE_SENSOR_TEMP ? 0 : -1;
}

static int p_button(void *ctx)
{
    static int64_t next = 3000000;

    (void)ctx;
    if (esp_timer_get_time() < next) {
        return 0;
    }
    next = esp_timer_get_time() + 3000000;
    return 3;
}

static void report(void *arg)
{
    static const char *const states[] = {"empty", "running", "stopped", "refused", "installing"};
    ew_solo_info i;
    ew_solo_idf_mem m;

    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        ew_solo_get(ew_solo_idf_host(), &i);
        ew_solo_idf_memory(&m);
        printf("EMU %u %u %u %u %u %u %u %u %u %u %d %s %s\n", (unsigned)heap_caps_get_free_size(CAPS), (unsigned)m.lowest, (unsigned)m.base, (unsigned)i.app_max, (unsigned)i.limit, (unsigned)i.used, (unsigned)i.peak,
               (unsigned)m.stack_left, (unsigned)uxTaskGetStackHighWaterMark(g_main), g_pieces, g_led, states[i.state], i.app[0] != '\0' ? i.app : "-");
    }
}

void app_main(void)
{
    static node_platform plat;
    ew_rt_selftest_report st;

    g_main = xTaskGetCurrentTaskHandle();
    printf("SELFTEST %d %s\n", ew_runtime_selftest(&st), st.failed != NULL ? st.failed : "-");
    ew_node_idf_start();
    ew_node_idf_platform(&g_cfg, &plat);
    plat.net_connect = p_connect;
    plat.net_send = p_send;
    plat.net_recv = p_recv;
    plat.net_close = p_close;
    plat.transport_max_frame = p_max_frame;
    plat.net_fail = NULL;
    plat.net_fail_detail = NULL;
    plat.wired_present = NULL;
    plat.wired_wait = NULL;
    plat.display_rows = p_rows;
    plat.read_sensor = p_sensor;
    plat.led_set = p_led;
    plat.poll_button = p_button;
    if (ew_solo_idf_attach(&g_cfg, &plat, NULL) == 0) {
        xTaskCreate(report, "report", 3072, NULL, 2, NULL);
    }
    ew_node_idf_run(&g_cfg, &plat);
}
