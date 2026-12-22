// The BorrowLink GATT carriage (PROTOCOL.md section 6): NimBLE GATT server. See include/ew_ble_gatt.h for the contract; SOURCE.md for where this came from.
//
// The board is the peripheral and the GATT server; the host runs `weave ble-bridge` as the central. The service and characteristic UUIDs are the ones of PROTOCOL.md section 6 (the
// canonical strings are in the comments, the bytes below are little endian; tests/test_ble_gatt_source.py compares them with the protocol text).
// One characteristic value is exactly one BorrowLink frame (seq 2, opcode 1, payload); the channel is decided by the characteristic (Control = 0, Reliable = 1), the channel number of the stream
// binding. So node_core does not change: this file only strips and adds the stream binding's channel and length (the mirror image of the host's bridge).
//
// Security: the characteristics require encryption (min_key_size 16) and NimBLE bonding (Just Works, no IO; the keys in NVS). The bond is made once with bluetoothctl; reconnects encrypt by themselves.
// A write without encryption is answered INSUFFICIENT_AUTHENTICATION (the central, BlueZ, encrypts and retries). Indications are only sent on an encrypted link.
//
// Threads: NimBLE runs its own task; the callbacks only put frames in a queue and record state. The real sending and receiving is done in the application's task (ew_ble_send_stream, ew_ble_recv_stream
// and their pump). What describes the link (g_conn, the subscriptions, g_link_gen) and the two queues change together, under g_lock: the callbacks of the link's life (connect, disconnect, subscribe) take it,
// and whoever sends or receives does it in the same hold in which it looked at the link. g_staging and g_session_gen are the application's task's alone.
// The one callback that must never take g_lock is NOTIFY_TX (see there). The others may: NimBLE calls them without its own lock, and nobody holds g_lock while waiting.
//
// A session belongs to the link it began on (g_session_gen, set by its first send or receive). NimBLE's task sees at once that a central went and another one came; the application finds out at its next
// call. That call fails, and so does every one after it until ew_ble_reset_stream ends the session: what was agreed on with the first central (the session, the proof of the key) never meets the second,
// also when there was no moment without a connection. tests/test_ble_gatt.py runs the change at every place where it can come in. RELIABLE only (Control + Reliable Data); the Realtime characteristic is not opened.
#include "ew_ble_gatt.h"

#include <cstdio>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "ew_ble_budget.h"
#include "nvs.h"
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_att.h"
#include "host/ble_gap.h"
#include "host/ble_hs_adv.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/ble_hs_mbuf.h"
#include "host/ble_sm.h"
#include "host/ble_store.h"

// ble_store_config_init 沒有公開標頭（範例也是這樣前向宣告的）：NVS 存 bond。
extern "C" void ble_store_config_init(void);
#include "host/ble_uuid.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

namespace {

// PROTOCOL.md §6（canonical 字串寫在註解，底下是小端序位元組）：
static const ble_uuid128_t kSvcUuid =
    BLE_UUID128_INIT(0x1e, 0x09, 0x85, 0x17, 0x4e, 0xf2, 0xe2, 0xaa, 0xfa, 0x4d, 0x7d, 0x7f, 0xc8, 0xba, 0x67, 0x87);
static const ble_uuid128_t kCtrlUuid =
    BLE_UUID128_INIT(0xec, 0x71, 0x58, 0x8b, 0xd1, 0x1d, 0xbc, 0x90, 0x32, 0x49, 0xd2, 0x40, 0x1a, 0x68, 0x58, 0x25);
static const ble_uuid128_t kRelUuid =
    BLE_UUID128_INIT(0x19, 0x1b, 0x18, 0x9e, 0xa7, 0x6d, 0xf7, 0x8d, 0x47, 0x4d, 0xed, 0x36, 0x4e, 0xc1, 0x09, 0xb8);

constexpr const char *kTag = "ew_ble";
constexpr uint16_t kNoConn = 0xffff;
constexpr size_t kMaxFrame = EW_BLE_RECORD_MAX - 3;  // ATT 上限 512 的餘裕；實際以連線 MTU 為準
// 接收佇列要裝得下 Hub 一次送來的量：一塊 OTA 是 8 個 frame（hub/firmware.py FRAMES_PER_CHUNK），app 的 show 再 3–4 個，
// 主迴圈忙的時候（flash 寫入、畫面渲染、送出佇列塞車）這些會一起堆在這裡。8 格時 2026-11-19 的 OTA 兩次都溢位掉 frame
// （write-without-response 沒有任何錯誤回報），Reliable session 看到 seq 斷號就 RESET。每格 ~530 bytes，24 格約 12.7 KB。
// 送出佇列維持 8：它只裝本機自己的訊息，滿了 ble_send_stream 會等。
constexpr int kRxQueueDepth = 24;
constexpr int kTxQueueDepth = 8;
constexpr uint16_t kDefaultAdvMin = 0x20;    // 20 ms
constexpr uint16_t kDefaultAdvMax = 0x40;    // 40 ms
constexpr uint16_t kDefaultConnMin = 6;      // 7.5 ms
constexpr uint16_t kDefaultConnMax = 12;     // 15 ms
constexpr uint16_t kDefaultSupervision = 400;  // 4 s

struct Frame {
  uint8_t channel;
  uint16_t len;
  uint8_t bytes[kMaxFrame];
};

ew_ble_mem g_mem = {};          // the numbers of the last start (ew_ble_mem_report)
ew_ble_cfg g_cfg = {};          // what the board asked for (a copy; the name string is the board's and must stay valid)
bool g_up = false;              // NimBLE is running
volatile bool g_host_left_run = true;  // the host task is out of nimble_port_run and is deleting itself (NimBLE task writes, ew_ble_deinit reads)
volatile uint16_t g_conn = kNoConn;
bool g_sub_ctrl = false;
bool g_sub_rel = false;
volatile bool g_indicate_busy = false;  // NimBLE task 與主迴圈都會碰：只做單純讀寫，不拿鎖
bool g_adv_wanted = false;
                                 // 想不想被連：ensure_adv／開機設 true，shutdown 設 false；斷線後照它決定要不要重開廣播
volatile uint32_t g_link_gen = 0;  // 每次 central 連上就加一：分辨「是不是一條新的 link」；0＝還沒有人連過
uint32_t g_session_gen = 0;      // 應用端這個 session 用的是哪一條 link（g_link_gen）；0＝還沒開始
uint16_t g_ctrl_val = 0;
uint16_t g_rel_val = 0;
volatile uint32_t g_rx_lost = 0;      // 接收佇列滿了、被拒收的 frame 累計（只增不減；NimBLE task 寫、node task 讀）
volatile uint32_t g_rx_lost_logged = 0;
volatile uint32_t g_last_rx_ms = 0;   // 最近一次收到 frame 的時間（ble_flush_stale 判斷「安靜了」用）

uint32_t now_ms() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

QueueHandle_t g_rx = nullptr;    // Frame（central 寫進來的）
QueueHandle_t g_tx = nullptr;    // Frame（要 indicate 出去的）
SemaphoreHandle_t g_lock = nullptr;
// NimBLE task → 主迴圈的「有事了」訊號（indication 被確認、收到一幀）。回呼裡只能 give 它，不能碰 g_lock（見 NOTIFY_TX）。
SemaphoreHandle_t g_wake = nullptr;

uint8_t g_staging[2048];         // net_send 進來的 stream 碎片暫存
size_t g_staging_len = 0;

// ---- 小工具（呼叫端自己保證有鎖，或只在單一 task 用） ---------------------

uint16_t handle_of(uint8_t channel) { return channel == 0 ? g_ctrl_val : g_rel_val; }

bool link_encrypted(uint16_t conn) {
  if (conn == kNoConn) {
    return false;
  }
  struct ble_gap_conn_desc desc;
  if (ble_gap_conn_find(conn, &desc) != 0) {
    return false;
  }
  return desc.sec_state.encrypted != 0;
}

bool link_encrypted_locked() { return link_encrypted(g_conn); }

// The link of the running session is still there. The first call of a session takes the link that is there now.
bool session_link_locked() {
  if (g_conn == kNoConn) {
    return false;
  }
  if (g_session_gen == 0) {
    g_session_gen = g_link_gen;
  }
  return g_session_gen == g_link_gen;
}

// The application's side of a session is over: half a record is dropped and the next call takes whatever link there is then.
void end_session() {
  g_staging_len = 0;
  g_session_gen = 0;
}

void pump_tx_locked() {
  if (g_indicate_busy || g_conn == kNoConn) {
    return;
  }
  if (!g_sub_ctrl && !g_sub_rel) {
    return;
  }
  Frame f;
  if (xQueueReceive(g_tx, &f, 0) != pdTRUE) {
    return;
  }
  if (!link_encrypted_locked()) {
    ESP_LOGW(kTag, "link not encrypted, drop %u bytes", (unsigned)f.len);
    return;
  }
  struct os_mbuf *om = ble_hs_mbuf_from_flat(f.bytes, f.len);
  if (om == nullptr) {
    return;
  }
  // busy 要在送出前就立起來：確認（NOTIFY_TX＋EDONE）可能在這個呼叫回來之前就由 NimBLE task 處理掉，
  // 送完才設 true 會蓋掉「已確認」，之後永遠不再送。
  g_indicate_busy = true;
  int rc = ble_gatts_indicate_custom(g_conn, handle_of(f.channel), om);
  if (rc != 0) {
    g_indicate_busy = false;
    ESP_LOGW(kTag, "indicate failed: %d", rc);
  }
}

// ---- NimBLE 回呼（跑在 NimBLE task） ---------------------------------------

void readvertise_if_wanted();

// 每幀 indication 都要等對方確認，一來一回至少一個連線間隔：BlueZ 預設 30–50ms，
// 讀回一張 110KB 的畫面（約 220 幀）就超過 Hub 10 秒的 RPC 逾時。請 central 改 7.5–15ms；
// 對方不答應也沒關係（只是慢），所以失敗只記 log。
void request_fast_interval(uint16_t conn) {
  struct ble_gap_upd_params p = {};
  p.itvl_min = g_cfg.conn_itvl_min != 0 ? g_cfg.conn_itvl_min : kDefaultConnMin;        // ×1.25ms（預設 7.5ms）
  p.itvl_max = g_cfg.conn_itvl_max != 0 ? g_cfg.conn_itvl_max : kDefaultConnMax;        // 預設 15ms
  p.latency = 0;
  p.supervision_timeout = g_cfg.conn_supervision != 0 ? g_cfg.conn_supervision : kDefaultSupervision;  // ×10ms（預設 4 秒）
  p.min_ce_len = 0;
  p.max_ce_len = 0;
  int rc = ble_gap_update_params(conn, &p);
  if (rc != 0) {
    ESP_LOGW(kTag, "conn param update request: %d", rc);
  }
}

int gap_event(struct ble_gap_event *event, void *) {
  switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
      if (event->connect.status == 0) {
        xSemaphoreTake(g_lock, portMAX_DELAY);
        g_conn = event->connect.conn_handle;
        g_link_gen = g_link_gen + 1 != 0 ? g_link_gen + 1 : 1;
        xSemaphoreGive(g_lock);
        ESP_LOGI(kTag, "central connected");
        request_fast_interval(event->connect.conn_handle);
      } else {
        readvertise_if_wanted();
      }
      return 0;
    case BLE_GAP_EVENT_DISCONNECT:
      xSemaphoreTake(g_lock, portMAX_DELAY);
      g_conn = kNoConn;
      g_sub_ctrl = g_sub_rel = false;
      g_indicate_busy = false;
      xQueueReset(g_rx);
      xQueueReset(g_tx);
      xSemaphoreGive(g_lock);
      xSemaphoreGive(g_wake);                   // whoever waits for a frame or for room does not wait for the rest of its time
      ESP_LOGI(kTag, "disconnected, reason=%d", event->disconnect.reason);
      readvertise_if_wanted();
      return 0;
    case BLE_GAP_EVENT_SUBSCRIBE:
      xSemaphoreTake(g_lock, portMAX_DELAY);
      if (event->subscribe.attr_handle == g_ctrl_val) {
        g_sub_ctrl = event->subscribe.cur_indicate != 0;
      } else if (event->subscribe.attr_handle == g_rel_val) {
        g_sub_rel = event->subscribe.cur_indicate != 0;
      }
      xSemaphoreGive(g_lock);
      return 0;
    case BLE_GAP_EVENT_NOTIFY_TX:
      // 這裡絕對不能拿 g_lock：ble_gatts_indicate_custom 會在「呼叫它的 task」裡同步發一次 NOTIFY_TX
      // （status 0＝已嘗試送出），而 pump_tx_locked 呼叫它時正握著 g_lock——FreeRTOS mutex 不可重入，
      // 在這裡再拿就是自己鎖死自己，整個主迴圈停住、一行 log 都沒有（2026-11-19 真機）。
      // 下一幀由主迴圈（ble_recv_stream／ble_send_stream 每輪都會 pump）接著送。
      if (event->notify_tx.indication) {
        if (event->notify_tx.status != 0) {
          g_indicate_busy = false;  // BLE_HS_EDONE＝對方確認了；其他非 0＝失敗／逾時：都可以送下一幀
          xSemaphoreGive(g_wake);   // 叫醒主迴圈馬上送下一幀（不用等 20ms 輪詢）
        }
      }
      return 0;
    default:
      return 0;
  }
}

int gatt_access(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg) {
  (void)conn_handle;
  if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
    return BLE_ATT_ERR_UNLIKELY;
  }
  // 沒加密就拒收：central（BlueZ 有 bond）會自己加密重試。
  if (!link_encrypted(conn_handle)) {
    return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
  }
  uint8_t channel = static_cast<uint8_t>(reinterpret_cast<intptr_t>(arg));
  uint16_t total = OS_MBUF_PKTLEN(ctxt->om);
  if (total == 0 || total > sizeof(Frame::bytes)) {
    return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
  }
  Frame f = {};
  f.channel = channel;
  f.len = total;
  uint16_t got = 0;
  int rc = ble_hs_mbuf_to_flat(ctxt->om, f.bytes, sizeof(f.bytes), &got);
  if (rc != 0 || got != total) {
    return BLE_ATT_ERR_UNLIKELY;
  }
  if (xQueueSend(g_rx, &f, 0) != pdTRUE) {
    // 滿了：Write With Response 的對方（bridge）收到這個錯誤會等一下重送同一個 frame；write-without-response 的對方
    // 就是掉了。不管哪種都要留下證據：累計次數＋第一次與之後每 100 次印一行，遠端 log 一眼看得出是不是溢位。
    uint32_t lost = ++g_rx_lost;
    if (lost == 1 || lost - g_rx_lost_logged >= 100) {
      g_rx_lost_logged = lost;
      ESP_LOGW(kTag, "rx queue full (%d frames): refused a frame, %u refused so far", kRxQueueDepth, (unsigned)lost);
    }
    return BLE_ATT_ERR_INSUFFICIENT_RES;
  }
  g_last_rx_ms = now_ms();
  xSemaphoreGive(g_wake);
  return 0;
}

void advertise();

void readvertise_if_wanted() {
  // 連上時 NimBLE 會自己停廣播；斷線（或連線沒建成）後不重開的話，待命中的板子就再也連不上（2026-11-19 真機）。
  if (g_adv_wanted && g_conn == kNoConn && !ble_gap_adv_active()) {
    advertise();
  }
}

void advertise() {
  g_adv_wanted = true;
  struct ble_hs_adv_fields fields = {};
  fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
  fields.uuids128 = const_cast<ble_uuid128_t *>(&kSvcUuid);
  fields.num_uuids128 = 1;
  fields.uuids128_is_complete = 1;
  fields.tx_pwr_lvl_is_present = 1;
  fields.tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO;
  // ADV_IND 可連線（central 看到 service UUID 會來連）；device name 放 scan response，省廣播位元組。
  int rc = ble_gap_adv_set_fields(&fields);
  struct ble_gap_adv_params adv_params = {};
  adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
  adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
  adv_params.itvl_min = g_cfg.adv_itvl_min != 0 ? g_cfg.adv_itvl_min : kDefaultAdvMin;
  adv_params.itvl_max = g_cfg.adv_itvl_max != 0 ? g_cfg.adv_itvl_max : kDefaultAdvMax;
  rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, nullptr, BLE_HS_FOREVER, &adv_params, gap_event, nullptr);
  if (rc != 0) {
    ESP_LOGE(kTag, "adv start: %d", rc);
  }
}

void on_sync() {
  uint8_t addr_type = 0;
  int rc = ble_hs_id_infer_auto(0, &addr_type);
  if (rc == 0) {
    if (g_cfg.advertise_at_start || g_adv_wanted) {
      advertise();
    }
  } else {
    ESP_LOGE(kTag, "no ble address: %d", rc);
  }
}

// GATT 服務表（PROTOCOL.md §6）。val_handle 是輸出參數：add_svcs 時填入
// 上面宣告的 g_ctrl_val／g_rel_val，之後訂閱與 indicate 都靠它們認是哪個 characteristic。
const struct ble_gatt_chr_def gatt_svr_chrs[] = {
    {
        .uuid = reinterpret_cast<const ble_uuid_t *>(&kCtrlUuid),
        .access_cb = gatt_access,
        .arg = reinterpret_cast<void *>(0),
        // WRITE_NO_RSP 是給 BlueZ fd 式 IO 用的：它的 AcquireWrite 只認
        // write-without-response（見 BlueZ gatt-api 文件），沒有就 NotSupported。
        // 線上格式不變（Indicate＋Write 照契約），只是多一種寫法。
        .flags = BLE_GATT_CHR_F_INDICATE | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
        .min_key_size = 16,
        .val_handle = &g_ctrl_val,
    },
    {
        .uuid = reinterpret_cast<const ble_uuid_t *>(&kRelUuid),
        .access_cb = gatt_access,
        .arg = reinterpret_cast<void *>(1),
        .flags = BLE_GATT_CHR_F_INDICATE | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
        .min_key_size = 16,
        .val_handle = &g_rel_val,
    },
    {
        0, /* No more characteristics in this service. */
    },
};

const struct ble_gatt_svc_def gatt_svr_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = reinterpret_cast<const ble_uuid_t *>(&kSvcUuid),
        .characteristics = gatt_svr_chrs,
    },
    {
        0, /* No more services. */
    },
};

void on_reset(int reason) { ESP_LOGW(kTag, "nimble reset: %d", reason); }

void host_task(void *) {
  ESP_LOGI(kTag, "nimble host up");
  nimble_port_run();                            // returns only after nimble_port_stop
  g_host_left_run = true;
  nimble_port_freertos_deinit();                // the one place that deletes this task (esp_nimble_disable -> vTaskDelete of its own handle); it does not return
}

// The host's pools, from the build's own NimBLE options: the plan (ew_ble_budget.h) moves with them.
ew_ble_pools pools_of_build() {
  ew_ble_pools p = {};
  p.msys1_count = CONFIG_BT_NIMBLE_MSYS_1_BLOCK_COUNT;
  p.msys1_size = CONFIG_BT_NIMBLE_MSYS_1_BLOCK_SIZE;
  p.msys2_count = CONFIG_BT_NIMBLE_MSYS_2_BLOCK_COUNT;
  p.msys2_size = CONFIG_BT_NIMBLE_MSYS_2_BLOCK_SIZE;
  p.acl_count = CONFIG_BT_NIMBLE_TRANSPORT_ACL_FROM_LL_COUNT;
  p.acl_size = CONFIG_BT_NIMBLE_TRANSPORT_ACL_SIZE;
  p.evt_count = CONFIG_BT_NIMBLE_TRANSPORT_EVT_COUNT;
  p.evt_size = CONFIG_BT_NIMBLE_TRANSPORT_EVT_SIZE;
  p.evt_discard_count = CONFIG_BT_NIMBLE_TRANSPORT_EVT_DISCARD_COUNT;
  return p;
}

#ifdef CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL
constexpr int kHostExternal = 1;
#else
constexpr int kHostExternal = 0;
#endif

size_t free_internal() { return heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); }
size_t free_external() { return heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }

bool fail(int error, const char *why) {
  g_mem.error = error;
  ESP_LOGE(kTag, "ble not started: %s", why);
  return false;
}

// The two frame queues, made once and kept over ew_ble_deinit. From PSRAM when the board asks and there is some, else from the internal heap.
QueueHandle_t make_queue(int depth, size_t item, bool external) {
  if (external && free_external() > 0) {
    QueueHandle_t q = xQueueCreateWithCaps(depth, item, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (q != nullptr) {
      return q;
    }
  }
  return xQueueCreate(depth, item);
}

// The bonds in the NVS (NimBLE's store: namespace nimble_bond, one blob per bond, our_sec_1 ... our_sec_N). A namespace that is not there is no bond; anything else that cannot be read is unknown.
int bonds_in_nvs() {
  nvs_handle_t h;
  esp_err_t e = nvs_open("nimble_bond", NVS_READONLY, &h);
  if (e == ESP_ERR_NVS_NOT_FOUND) {
    return 0;
  }
  if (e != ESP_OK) {
    return -1;
  }
  int n = 0;
  for (int i = 1; i <= CONFIG_BT_NIMBLE_MAX_BONDS; ++i) {
    char key[16];
    snprintf(key, sizeof(key), "our_sec_%d", i);
    size_t len = 0;
    e = nvs_get_blob(h, key, nullptr, &len);
    if (e == ESP_OK) {
      ++n;
    } else if (e != ESP_ERR_NVS_NOT_FOUND) {
      n = -1;
      break;
    }
  }
  nvs_close(h);
  return n;
}

}  // namespace

extern "C" {

bool ew_ble_init(const ew_ble_cfg *cfg) {
  if (g_up) {
    return true;
  }
  g_mem = {};
  if (cfg == nullptr || cfg->device_name == nullptr) {
    return fail(EW_BLE_ERR_ARGS, "no name");
  }
  if (cfg->role != EW_BLE_ROLE_PERIPHERAL) {
    ESP_LOGE(kTag, "role %d is not supported (peripheral only)", cfg->role);
    g_mem.error = EW_BLE_ERR_ARGS;
    return false;
  }
  g_cfg = *cfg;
  // Before anything is started: does the heap have what the stack needs? NimBLE's host aborts the whole device on an allocation that fails (assert in bt_osi_mem_malloc), and an assert cannot be caught,
  // so the answer has to come first. The need is the build's own pools (ew_ble_budget.h) and where the allocation mode puts them.
  const ew_ble_pools pools = pools_of_build();
  const ew_ble_need need = ew_ble_need_calc(&pools, kHostExternal, g_cfg.keep_internal);
  g_mem.need_internal = need.need_internal;
  g_mem.need_external = need.need_external;
  g_mem.host_pool_bytes = need.host;
  g_mem.host_external = kHostExternal;
  g_mem.free_internal_before = free_internal();
  g_mem.free_external_before = free_external();
  if (g_rx == nullptr) {                       // the queues take their memory first (they stay over ew_ble_deinit), so they count against the same heap
    const size_t q_bytes = sizeof(Frame) * static_cast<size_t>(kRxQueueDepth + kTxQueueDepth);
    if (g_cfg.queues_external ? g_mem.free_external_before < q_bytes + need.need_external : g_mem.free_internal_before < q_bytes + need.need_internal) {
      ESP_LOGE(kTag, "need %u internal + %u external bytes, free %u + %u", static_cast<unsigned>(need.need_internal), static_cast<unsigned>(need.need_external),
               static_cast<unsigned>(g_mem.free_internal_before), static_cast<unsigned>(g_mem.free_external_before));
      return fail(EW_BLE_ERR_NO_MEMORY, "the frame queues do not fit");
    }
  }
  if (!ew_ble_need_met(&need, g_mem.free_internal_before, g_mem.free_external_before)) {
    ESP_LOGE(kTag, "need %u internal + %u external bytes, free %u + %u", static_cast<unsigned>(need.need_internal), static_cast<unsigned>(need.need_external),
             static_cast<unsigned>(g_mem.free_internal_before), static_cast<unsigned>(g_mem.free_external_before));
    return fail(EW_BLE_ERR_NO_MEMORY, "not enough memory");
  }
  if (g_rx == nullptr) {                       // the queues and the mutex are made once and kept over ew_ble_deinit
    g_rx = make_queue(kRxQueueDepth, sizeof(Frame), g_cfg.queues_external != 0);
    g_tx = make_queue(kTxQueueDepth, sizeof(Frame), g_cfg.queues_external != 0);
    g_lock = xSemaphoreCreateMutex();
    g_wake = xSemaphoreCreateBinary();
    if (g_rx == nullptr || g_tx == nullptr || g_lock == nullptr || g_wake == nullptr) {
      return fail(EW_BLE_ERR_NO_MEMORY, "the frame queues were not made");
    }
  }
  xQueueReset(g_rx);
  xQueueReset(g_tx);
  g_conn = kNoConn;
  g_sub_ctrl = g_sub_rel = false;
  g_indicate_busy = false;
  end_session();
  g_adv_wanted = false;
  if (nimble_port_init() != ESP_OK) {          // the controller's own allocations fail with an error, not an abort: nothing is left running
    return fail(EW_BLE_ERR_STACK, "nimble_port_init failed");
  }
  ble_hs_cfg.reset_cb = on_reset;
  ble_hs_cfg.sync_cb = on_sync;
  ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;  // Just Works; the pairing steps are in the platform's docs/reference/ble-bridge.md
  ble_hs_cfg.sm_bonding = 1;
  ble_hs_cfg.sm_mitm = 0;
  ble_hs_cfg.sm_sc = 1;
  ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC;
  ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC;
  ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
  ble_store_config_init();  // void: a failure is said in the log and does not stop the start
  ble_svc_gap_init();
  ble_svc_gatt_init();
  int rc = ble_gatts_count_cfg(gatt_svr_svcs);
  if (rc != 0) {
    ESP_LOGE(kTag, "gatts count: %d", rc);
    nimble_port_deinit();
    return fail(EW_BLE_ERR_STACK, "gatts count");
  }
  rc = ble_gatts_add_svcs(gatt_svr_svcs);
  if (rc != 0) {
    ESP_LOGE(kTag, "gatts add: %d", rc);
    nimble_port_deinit();
    return fail(EW_BLE_ERR_STACK, "gatts add");
  }
  rc = ble_svc_gap_device_name_set(g_cfg.device_name);
  if (rc != 0) {
    ESP_LOGE(kTag, "gap name: %d", rc);
    nimble_port_deinit();
    return fail(EW_BLE_ERR_STACK, "gap name");
  }
  g_up = true;
  g_host_left_run = false;
  nimble_port_freertos_init(host_task);
  const size_t fi = free_internal(), fe = free_external();
  g_mem.used_internal = g_mem.free_internal_before > fi ? g_mem.free_internal_before - fi : 0;
  g_mem.used_external = g_mem.free_external_before > fe ? g_mem.free_external_before - fe : 0;
  ESP_LOGI(kTag, "ble started: internal %u -> %u free (took %u), psram %u -> %u (took %u), need %u + %u", static_cast<unsigned>(g_mem.free_internal_before), static_cast<unsigned>(fi),
           static_cast<unsigned>(g_mem.used_internal), static_cast<unsigned>(g_mem.free_external_before), static_cast<unsigned>(fe), static_cast<unsigned>(g_mem.used_external),
           static_cast<unsigned>(need.need_internal), static_cast<unsigned>(need.need_external));
  return true;
}

int ew_ble_last_error(void) { return g_mem.error; }

void ew_ble_mem_report(ew_ble_mem *out) {
  if (out != nullptr) {
    *out = g_mem;
  }
}

void ew_ble_deinit(void) {
  if (!g_up) {
    return;
  }
  g_adv_wanted = false;
  ble_gap_adv_stop();
  if (g_conn != kNoConn) {
    ble_gap_terminate(g_conn, BLE_ERR_REM_USER_CONN_TERM);
    for (int waited = 0; g_conn != kNoConn && waited < 500; waited += 10) {   // the disconnect event clears g_conn (NimBLE task)
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  }
  int rc = nimble_port_stop();                  // waits for the host task to leave nimble_port_run
  if (rc != 0) {
    ESP_LOGW(kTag, "nimble_port_stop: %d", rc);
  }
  if (rc != 0 && !g_host_left_run) {             // the stop never started, so the host task is still inside nimble_port_run and will not delete itself: delete it here, once
    nimble_port_freertos_deinit();
  }                                             // otherwise the host task deletes itself; a second vTaskDelete of its dead handle reads a freed TCB (LoadProhibited at 0x4)
  nimble_port_deinit();
  g_up = false;
  g_conn = kNoConn;
  g_sub_ctrl = g_sub_rel = false;
  g_indicate_busy = false;
  ESP_LOGI(kTag, "ble stopped");
}

// ---- 對 node 平台層的介面（跑在 node task） --------------------------------

int ew_ble_bond_count(void) {
  int n = 0;
  if (g_up) {
    return ble_store_util_count(BLE_STORE_OBJ_TYPE_OUR_SEC, &n) == 0 ? n : -1;   // NimBLE's own count while it runs (a pairing made in this window shows at once)
  }
  return bonds_in_nvs();                                                           // stopped: the stored pairing, read without starting the radio
}

bool ew_ble_wait_link(int timeout_ms) {
  int waited = 0;
  while (waited < timeout_ms) {
    xSemaphoreTake(g_lock, portMAX_DELAY);
    bool ok = g_conn != kNoConn && g_sub_ctrl && g_sub_rel;
    xSemaphoreGive(g_lock);
    if (ok) {
      return true;
    }
    vTaskDelay(pdMS_TO_TICKS(50));
    waited += 50;
  }
  return false;
}

// 送一個 frame 進送出佇列；塞車就等一下再塞（放開 mutex 讓 NimBLE 的確認回來清出空間，最多等 2 秒）。0＝進去了，-1＝link 沒了、換人了或真的塞爆（呼叫端當作傳輸錯誤，核心會 RESET／重試）。
// 看 link 和放進佇列在同一次持鎖裡：放進去的一定是這個 session 的 link，link 沒了佇列由 DISCONNECT 清掉。
static int queue_frame(const Frame &f) {
  for (int waited_ms = 0;; waited_ms += 20) {
    xSemaphoreTake(g_lock, portMAX_DELAY);
    const bool mine = session_link_locked();
    bool in = false;
    if (mine) {
      if (waited_ms > 0) {
        pump_tx_locked();  // 回呼不推（會死鎖），這裡不推的話佇列永遠清不出來，大的回覆（例如讀回畫面）一定逾時
      }
      in = xQueueSend(g_tx, &f, 0) == pdTRUE;
    }
    xSemaphoreGive(g_lock);
    if (!mine || in) {
      return mine ? 0 : -1;
    }
    if (waited_ms >= 2000) {
      return -1;
    }
    xSemaphoreTake(g_wake, pdMS_TO_TICKS(20));  // 等確認回來，最多 20ms
  }
}

int ew_ble_send_stream(const uint8_t *bytes, size_t n) {
  // stream 碎片在這裡組回完整 frame（channel 1 byte＋len 2 bytes big-endian＋內容）。
  if (g_staging_len + n > sizeof(g_staging)) {
    g_staging_len = 0;  // 塞不下就丟掉重來（不該發生：Hub 照 max_rx 切）。
    return -1;
  }
  memcpy(g_staging + g_staging_len, bytes, n);
  g_staging_len += n;
  while (g_staging_len >= 3) {
    uint8_t channel = g_staging[0];
    size_t flen = (static_cast<size_t>(g_staging[1]) << 8) | g_staging[2];
    if (flen > sizeof(Frame::bytes) || channel > 1) {
      g_staging_len = 0;  // v1 只有 Control(0)／Reliable(1)
      return -1;
    }
    if (g_staging_len < 3u + flen) {
      break;  // 還沒收齊，等下一批
    }
    Frame f = {};
    f.channel = channel;
    f.len = static_cast<uint16_t>(flen);
    memcpy(f.bytes, g_staging + 3, flen);
    memmove(g_staging, g_staging + 3 + flen, g_staging_len - 3 - flen);
    g_staging_len -= 3 + flen;
    if (queue_frame(f) != 0) {
      return -1;
    }
  }
  xSemaphoreTake(g_lock, portMAX_DELAY);
  const bool mine = session_link_locked();
  if (mine) {
    pump_tx_locked();
  }
  xSemaphoreGive(g_lock);
  return mine ? 0 : -1;
}

int ew_ble_recv_stream(uint8_t *buf, size_t cap, int timeout_ms) {
  // 收一個完整 frame（帶 channel＋len）。0＝逾時，<0＝斷線，或已經不是這個 session 的那條 link。
  Frame f;
  int waited = 0;
  for (;;) {
    xSemaphoreTake(g_lock, portMAX_DELAY);
    const bool mine = session_link_locked();
    const bool got = mine && xQueueReceive(g_rx, &f, 0) == pdTRUE;     // 看 link 和拿 frame 在同一次持鎖裡：拿到的一定是這條 link 上收的
    if (mine && !got) {
      pump_tx_locked();  // 讀的空檔也推一把發送（單 task 兩邊都要動）
    }
    xSemaphoreGive(g_lock);
    if (!mine) {
      return -1;
    }
    if (got) {
      if (3u + f.len > cap) {
        ESP_LOGE(kTag, "a frame of %u bytes does not fit the caller's %u: the session ends", (unsigned)f.len + 3u, (unsigned)cap);
        return -1;  // 呼叫端給的空間連一個 frame 都裝不下：這個 frame 已經拿出來了，session 接不下去
      }
      buf[0] = f.channel;
      buf[1] = static_cast<uint8_t>(f.len >> 8);
      buf[2] = static_cast<uint8_t>(f.len & 0xff);
      memcpy(buf + 3, f.bytes, f.len);
      return static_cast<int>(3u + f.len);
    }
    if (timeout_ms >= 0 && waited >= timeout_ms) {
      return 0;
    }
    xSemaphoreTake(g_wake, pdMS_TO_TICKS(20));  // 確認回來或收到一幀就醒，否則最多 20ms
    waited += 20;
  }
}

bool ew_ble_connected() { return g_conn != kNoConn; }

uint32_t ew_ble_link_gen() { return g_link_gen; }

bool ew_ble_link_ready() {
  xSemaphoreTake(g_lock, portMAX_DELAY);
  bool ok = g_conn != kNoConn && g_sub_ctrl && g_sub_rel;
  xSemaphoreGive(g_lock);
  return ok;
}

void ew_ble_shutdown() {
  g_adv_wanted = false;
  ble_gap_adv_stop();
}

void ew_ble_ensure_adv() {
  // Already advertising (or connected): do not restart it (a restart logs an error each time). Stopped: start, so the bridge can always connect.
  // Before the host stack is synced (just after ew_ble_init) only the wish is recorded: on_sync starts the advertising.
  g_adv_wanted = true;
  if (g_up && ble_hs_synced() && g_conn == kNoConn && !ble_gap_adv_active()) {
    advertise();
  }
}

void ew_ble_reset_stream() { end_session(); }

uint32_t ew_ble_rx_lost() { return g_rx_lost; }

// 新 session 開始前，把上一個 session 留下來的 frame 清掉：同一條 link 上節點放棄一個 session 時 Hub 那頭可能還有
// 回覆在路上（ACCEPT、app 的 show……），晚到的 frame 落進下一個 session，節點在 HELLO_SENT 收到別人的 frame 就 RESET，
// RESET 又讓 Hub 再多送一輪，變成每 130 ms 一次的連鎖（2026-11-19 真機，九千多輪）。
// 做法：一直丟到「連續 quiet_ms 沒有新 frame」為止（在途的都落地了），最多等 max_ms。回傳丟掉幾個 frame。
int ew_ble_flush_stale(int quiet_ms, int max_ms) {
  int dropped = 0;
  end_session();
  const uint32_t gen = g_link_gen;             // only what came over this link: the first frames of another central are the next session's
  const uint32_t start = now_ms();
  uint32_t quiet_from = start;
  for (;;) {
    Frame f;
    bool got = false;
    xSemaphoreTake(g_lock, portMAX_DELAY);
    const bool same = g_conn != kNoConn && g_link_gen == gen;
    while (same && xQueueReceive(g_rx, &f, 0) == pdTRUE) {
      ++dropped;
      got = true;
    }
    xSemaphoreGive(g_lock);
    const uint32_t t = now_ms();
    if (got) {
      quiet_from = t;
    } else if (g_last_rx_ms != 0 && static_cast<int32_t>(g_last_rx_ms - quiet_from) > 0) {
      quiet_from = g_last_rx_ms;   // 剛有 frame 進來又被我們拿走之前的空檔：安靜從最後一個 frame 起算
    }
    if (static_cast<int>(t - quiet_from) >= quiet_ms || static_cast<int>(t - start) >= max_ms || !same) {
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  return dropped;
}

uint16_t ew_ble_max_frame() {
  const uint16_t conn = g_conn;
  if (conn == kNoConn) {
    return 0;
  }
  uint16_t mtu = ble_att_mtu(conn);
  if (mtu < 3u + 3u + 14u) {  // ATT 頭＋frame 頭＋契約最小 payload
    return 0;
  }
  uint16_t cap = mtu - 6;
  return cap > 512 ? 512 : cap;
}

}  // extern "C"
