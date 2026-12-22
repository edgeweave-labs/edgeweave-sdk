/* What firmware/idf/common/ew_ble_gatt/ew_ble_gatt.cpp uses of ESP-IDF, FreeRTOS and NimBLE, for a test on the host (tests/c/ble_gatt_test.cpp has the bodies). Every header the source includes is this one
 * (the Makefile makes a file of each name). Only what the source touches is here, with the shape and the numbers of ESP-IDF v5.5.2 where the source depends on them. */
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

/* ---- logging, time, heap */
#define ESP_LOGI(tag, ...) stub_log(__VA_ARGS__)
#define ESP_LOGW(tag, ...) stub_log(__VA_ARGS__)
#define ESP_LOGE(tag, ...) stub_log(__VA_ARGS__)
void stub_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int64_t esp_timer_get_time();
#define MALLOC_CAP_INTERNAL 1u
#define MALLOC_CAP_SPIRAM 2u
#define MALLOC_CAP_8BIT 4u
size_t heap_caps_get_free_size(unsigned caps);

/* ---- the build's NimBLE options (the defaults of ESP-IDF) */
#define CONFIG_BT_NIMBLE_MSYS_1_BLOCK_COUNT 12
#define CONFIG_BT_NIMBLE_MSYS_1_BLOCK_SIZE 256
#define CONFIG_BT_NIMBLE_MSYS_2_BLOCK_COUNT 24
#define CONFIG_BT_NIMBLE_MSYS_2_BLOCK_SIZE 320
#define CONFIG_BT_NIMBLE_TRANSPORT_ACL_FROM_LL_COUNT 24
#define CONFIG_BT_NIMBLE_TRANSPORT_ACL_SIZE 255
#define CONFIG_BT_NIMBLE_TRANSPORT_EVT_COUNT 30
#define CONFIG_BT_NIMBLE_TRANSPORT_EVT_SIZE 70
#define CONFIG_BT_NIMBLE_TRANSPORT_EVT_DISCARD_COUNT 8
#define CONFIG_BT_NIMBLE_MAX_BONDS 3

/* ---- NVS */
typedef int esp_err_t;
typedef int nvs_handle_t;
#define ESP_OK 0
#define ESP_ERR_NVS_NOT_FOUND 0x1102
#define NVS_READONLY 0
inline esp_err_t nvs_open(const char *, int, nvs_handle_t *) { return ESP_ERR_NVS_NOT_FOUND; }
inline esp_err_t nvs_get_blob(nvs_handle_t, const char *, void *, size_t *) { return ESP_ERR_NVS_NOT_FOUND; }
inline void nvs_close(nvs_handle_t) {}

/* ---- FreeRTOS */
struct stub_queue;
struct stub_sem;
typedef stub_queue *QueueHandle_t;
typedef stub_sem *SemaphoreHandle_t;
typedef int BaseType_t;
typedef uint32_t TickType_t;
#define pdTRUE 1
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define portMAX_DELAY 0xffffffffu
QueueHandle_t xQueueCreate(int depth, size_t item);
inline QueueHandle_t xQueueCreateWithCaps(int depth, size_t item, unsigned) { return xQueueCreate(depth, item); }
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait);
BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait);
BaseType_t xQueueReset(QueueHandle_t q);
SemaphoreHandle_t xSemaphoreCreateMutex();
SemaphoreHandle_t xSemaphoreCreateBinary();
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t wait);
BaseType_t xSemaphoreGive(SemaphoreHandle_t s);
void vTaskDelay(TickType_t ticks);

/* ---- NimBLE: identifiers */
typedef struct { uint8_t type; } ble_uuid_t;
typedef struct { ble_uuid_t u; uint8_t value[16]; } ble_uuid128_t;
#define BLE_UUID128_INIT(...) {{128}, {__VA_ARGS__}}

/* ---- NimBLE: buffers */
struct os_mbuf { uint16_t len; uint8_t data[600]; };
#define OS_MBUF_PKTLEN(om) ((om)->len)
struct os_mbuf *ble_hs_mbuf_from_flat(const void *p, uint16_t n);
int ble_hs_mbuf_to_flat(const struct os_mbuf *om, void *p, uint16_t cap, uint16_t *n);

/* ---- NimBLE: GAP */
#define BLE_HS_ENOTCONN 7
#define BLE_HS_EDONE 14
#define BLE_HS_FOREVER 0x7fffffff
#define BLE_ERR_REM_USER_CONN_TERM 0x13
#define BLE_OWN_ADDR_PUBLIC 0
#define BLE_GAP_CONN_MODE_UND 2
#define BLE_GAP_DISC_MODE_GEN 2
#define BLE_HS_ADV_F_DISC_GEN 2
#define BLE_HS_ADV_F_BREDR_UNSUP 4
#define BLE_HS_ADV_TX_PWR_LVL_AUTO (-128)
enum { BLE_GAP_EVENT_CONNECT = 0, BLE_GAP_EVENT_DISCONNECT = 1, BLE_GAP_EVENT_NOTIFY_TX = 13, BLE_GAP_EVENT_SUBSCRIBE = 14 };
struct ble_gap_event {
  uint8_t type;
  struct { int status; uint16_t conn_handle; } connect;
  struct { int reason; } disconnect;
  struct { uint16_t conn_handle, attr_handle; uint8_t cur_indicate; } subscribe;
  struct { int status; uint16_t conn_handle, attr_handle; uint8_t indication; } notify_tx;
};
typedef int ble_gap_event_fn(struct ble_gap_event *event, void *arg);
struct ble_gap_conn_desc { struct { unsigned encrypted : 1; } sec_state; };
struct ble_gap_upd_params { uint16_t itvl_min, itvl_max, latency, supervision_timeout, min_ce_len, max_ce_len; };
struct ble_gap_adv_params { uint8_t conn_mode, disc_mode; uint16_t itvl_min, itvl_max; };
struct ble_hs_adv_fields { uint8_t flags; ble_uuid128_t *uuids128; uint8_t num_uuids128; unsigned uuids128_is_complete : 1; int8_t tx_pwr_lvl; unsigned tx_pwr_lvl_is_present : 1; };
int ble_gap_conn_find(uint16_t handle, struct ble_gap_conn_desc *desc);
int ble_gap_update_params(uint16_t handle, const struct ble_gap_upd_params *p);
int ble_gap_terminate(uint16_t handle, uint8_t reason);
int ble_gap_adv_active();
int ble_gap_adv_set_fields(const struct ble_hs_adv_fields *f);
int ble_gap_adv_start(uint8_t own, const void *direct, int32_t ms, const struct ble_gap_adv_params *p, ble_gap_event_fn *cb, void *arg);
int ble_gap_adv_stop();
uint16_t ble_att_mtu(uint16_t handle);

/* ---- NimBLE: GATT */
#define BLE_ATT_ERR_INSUFFICIENT_AUTHEN 0x05
#define BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN 0x0d
#define BLE_ATT_ERR_UNLIKELY 0x0e
#define BLE_ATT_ERR_INSUFFICIENT_RES 0x11
#define BLE_GATT_ACCESS_OP_WRITE_CHR 1
#define BLE_GATT_CHR_F_WRITE_NO_RSP 0x0004
#define BLE_GATT_CHR_F_WRITE 0x0008
#define BLE_GATT_CHR_F_INDICATE 0x0020
#define BLE_GATT_SVC_TYPE_PRIMARY 1
struct ble_gatt_access_ctxt { uint8_t op; struct os_mbuf *om; };
typedef int ble_gatt_access_fn(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg);
struct ble_gatt_chr_def { const ble_uuid_t *uuid; ble_gatt_access_fn *access_cb; void *arg; uint16_t flags; uint8_t min_key_size; uint16_t *val_handle; };
struct ble_gatt_svc_def { uint8_t type; const ble_uuid_t *uuid; const struct ble_gatt_chr_def *characteristics; };
int ble_gatts_count_cfg(const struct ble_gatt_svc_def *defs);
int ble_gatts_add_svcs(const struct ble_gatt_svc_def *defs);
int ble_gatts_indicate_custom(uint16_t handle, uint16_t attr, struct os_mbuf *om);

/* ---- NimBLE: the host */
#define BLE_SM_IO_CAP_NO_IO 3
#define BLE_SM_PAIR_KEY_DIST_ENC 1
#define BLE_STORE_OBJ_TYPE_OUR_SEC 1
struct ble_hs_cfg_t {
  void (*reset_cb)(int reason);
  void (*sync_cb)();
  int (*store_status_cb)(void *event, void *arg);
  uint8_t sm_io_cap, sm_bonding, sm_mitm, sm_sc, sm_our_key_dist, sm_their_key_dist;
};
extern struct ble_hs_cfg_t ble_hs_cfg;
inline int ble_store_util_status_rr(void *, void *) { return 0; }
inline int ble_store_util_count(int, int *n) { *n = 0; return 0; }
inline int ble_hs_id_infer_auto(int, uint8_t *type) { *type = 0; return 0; }
inline int ble_hs_synced() { return 1; }
inline void ble_svc_gap_init() {}
inline void ble_svc_gatt_init() {}
inline int ble_svc_gap_device_name_set(const char *) { return 0; }
inline int nimble_port_init() { return ESP_OK; }
inline int nimble_port_deinit() { return ESP_OK; }
inline int nimble_port_stop() { return 0; }
inline void nimble_port_run() {}
inline void nimble_port_freertos_deinit() {}
inline void nimble_port_freertos_init(void (*)(void *)) {}

/* The copies are places where another task may run too, and lengths that no caller means are the end of the test */
void *stub_memcpy(void *d, const void *s, size_t n);
void *stub_memmove(void *d, const void *s, size_t n);
#define memcpy stub_memcpy
#define memmove stub_memmove
