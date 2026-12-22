/*
 * ble-gatt-test: the real ew_ble_gatt.cpp between two tasks, on a small FreeRTOS and NimBLE made here (idf_stub.h). The application's task runs sessions one after the other, the way a board does
 * (ew_link_ble.c): wait for a link, send records, receive records, ew_ble_reset_stream. NimBLE's task runs the link: central A is connected; at one moment A goes away and central B connects (with
 * the connection handle A had, as NimBLE gives them out), subscribes and writes.
 *
 * That moment is the N-th place at which NimBLE's task can come in between (every call of FreeRTOS, NimBLE or a copy that the application's task makes), and the program does it for every N: a child process
 * each, one JSON line each (tests/test_ble_gatt.py). So nothing here depends on timing. A task that waits for the mutex waits; one that takes a mutex it holds is the end of the child.
 *   ble-gatt-test swap|drop
 *     swap   as above
 *     drop   A goes away and nobody comes
 * A line: {"n":N, "hit":1 when the moment was reached, "end":"ok" or what broke, "sent":["A:1.0", ...] (link : session . number of the record), "got":[...], "done": the session that got all its records through}
 */
#include <cstdarg>
#include <cstdlib>
#include <deque>
#include <string>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>
#include <vector>

#include "ew_ble_gatt.cpp"        /* the whole component in this translation unit, so nothing of it is changed for the test */
#undef memcpy
#undef memmove

namespace {

constexpr uint16_t kHandle = 1;                /* both centrals: a handle is used again */
constexpr int kRecords = 12;                   /* more than the send queue holds, so the application also waits inside a send */
constexpr int kFromPeer = 3;

struct Link { char name = 0; bool up = false; bool encrypted = false; } link_now;
bool swap_wanted, dropped;                     /* the scenario; the moment came */
bool full_frames;                              /* the central writes values as large as the link carries */
int moment, points;
ucontext_t app_ctx, nim_ctx;
bool in_nimble, nimble_waits, nimble_runs;
std::deque<char> confirms;                     /* indications the central has not confirmed yet (its name) */
ble_gap_event_fn *gap_cb;
const ble_gatt_chr_def *chrs;
bool advertising;
int64_t clock_us = 1000000;
std::vector<std::string> sent, got;
std::string broke;

void die(const std::string &why) {
  if (broke.empty()) { broke = why; }
  printf("\"end\":\"%s\"", broke.c_str());
  printf("}\n");
  fflush(stdout);
  _exit(0);
}

/* NimBLE's task: runs until it has nothing to do or waits for the mutex */
void to_nimble() {
  in_nimble = true;
  swapcontext(&app_ctx, &nim_ctx);
  in_nimble = false;
}
void to_app() { swapcontext(&nim_ctx, &app_ctx); }

/* A place in the application's task at which another task may run */
void point() {
  if (in_nimble || !nimble_runs) { return; }
  if (points++ == moment) {
    dropped = true;
    to_nimble();
  }
}

/* The application's task has nothing to do for a while */
void idle(uint32_t ms) {
  clock_us += static_cast<int64_t>(ms) * 1000;
  if (!in_nimble && nimble_runs) { to_nimble(); }
}

}  // namespace

struct stub_queue { size_t item; size_t depth; std::deque<std::string> q; };
struct stub_sem { bool mutex; bool free_; bool by_nimble; };

ble_hs_cfg_t ble_hs_cfg;
extern "C" void ble_store_config_init(void) {}

void stub_log(const char *fmt, ...) { (void)fmt; }
int64_t esp_timer_get_time() { return clock_us; }
size_t heap_caps_get_free_size(unsigned) { return 8u << 20; }

QueueHandle_t xQueueCreate(int depth, size_t item) { return new stub_queue{item, static_cast<size_t>(depth), {}}; }
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t) {
  point();
  if (q->q.size() >= q->depth) { return 0; }
  q->q.emplace_back(static_cast<const char *>(item), q->item);
  return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t) {
  point();
  if (q->q.empty()) { return 0; }
  std::memcpy(item, q->q.front().data(), q->item);
  q->q.pop_front();
  return pdTRUE;
}
BaseType_t xQueueReset(QueueHandle_t q) { point(); q->q.clear(); return pdTRUE; }

SemaphoreHandle_t xSemaphoreCreateMutex() { return new stub_sem{true, true, false}; }
SemaphoreHandle_t xSemaphoreCreateBinary() { return new stub_sem{false, false, false}; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t wait) {
  point();
  if (s->mutex) {
    while (!s->free_) {
      if (s->by_nimble == in_nimble) { die("a task waits for the mutex it holds"); }
      if (!in_nimble) { die("the application waits for a mutex that NimBLE's task keeps while it sleeps"); }
      nimble_waits = true;
      to_app();
    }
    s->free_ = false;
    s->by_nimble = in_nimble;
    return pdTRUE;
  }
  if (!s->free_ && wait > 0) { idle(wait); }
  const bool ok = s->free_;
  s->free_ = false;
  return ok ? pdTRUE : 0;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t s) {
  if (s->mutex && (s->free_ || s->by_nimble != in_nimble)) { die("a task gives a mutex it does not hold"); }
  s->free_ = true;
  if (s->mutex && !in_nimble && nimble_waits) { nimble_waits = false; to_nimble(); }      /* it has the higher priority */
  point();
  return pdTRUE;
}
void vTaskDelay(TickType_t ticks) { idle(ticks); }

void *stub_memcpy(void *d, const void *s, size_t n) { point(); if (n > 4096) { die("a copy of a length below zero"); } return std::memcpy(d, s, n); }
void *stub_memmove(void *d, const void *s, size_t n) { if (n > 4096) { die("a move of a length below zero"); } void *r = std::memmove(d, s, n); point(); return r; }

struct os_mbuf *ble_hs_mbuf_from_flat(const void *p, uint16_t n) { static os_mbuf m; m.len = n; std::memcpy(m.data, p, n); point(); return &m; }
int ble_hs_mbuf_to_flat(const struct os_mbuf *om, void *p, uint16_t cap, uint16_t *n) { if (om->len > cap) { return 1; } std::memcpy(p, om->data, om->len); *n = om->len; return 0; }

int ble_gap_conn_find(uint16_t handle, struct ble_gap_conn_desc *desc) {
  point();
  if (!link_now.up || handle != kHandle) { return BLE_HS_ENOTCONN; }
  desc->sec_state.encrypted = link_now.encrypted;
  return 0;
}
int ble_gap_update_params(uint16_t, const struct ble_gap_upd_params *) { return 0; }
int ble_gap_terminate(uint16_t, uint8_t) { return 0; }
int ble_gap_adv_active() { return advertising; }
int ble_gap_adv_set_fields(const struct ble_hs_adv_fields *) { return 0; }
int ble_gap_adv_start(uint8_t, const void *, int32_t, const struct ble_gap_adv_params *, ble_gap_event_fn *cb, void *) { gap_cb = cb; advertising = true; return 0; }
int ble_gap_adv_stop() { advertising = false; return 0; }
uint16_t ble_att_mtu(uint16_t handle) { return link_now.up && handle == kHandle ? 512 : 0; }

int ble_gatts_count_cfg(const struct ble_gatt_svc_def *) { return 0; }
int ble_gatts_add_svcs(const struct ble_gatt_svc_def *defs) {
  chrs = defs[0].characteristics;
  *chrs[0].val_handle = 10;
  *chrs[1].val_handle = 12;
  return 0;
}
int ble_gatts_indicate_custom(uint16_t handle, uint16_t attr, struct os_mbuf *om) {
  point();
  if (!link_now.up || handle != kHandle) { return BLE_HS_ENOTCONN; }
  sent.push_back(std::string(1, link_now.name) + ":" + std::string(reinterpret_cast<char *>(om->data), om->len));
  confirms.push_back(link_now.name);
  ble_gap_event e = {};
  e.type = BLE_GAP_EVENT_NOTIFY_TX;                          /* in the caller's task, before the call returns */
  e.notify_tx.conn_handle = handle; e.notify_tx.attr_handle = attr; e.notify_tx.indication = 1; e.notify_tx.status = 0;
  gap_cb(&e, nullptr);
  return 0;
}

namespace {

void write_from_central(int k) {
  os_mbuf m = {};
  std::string text = std::string(1, link_now.name) + "." + std::to_string(k);
  if (full_frames) { text.resize(static_cast<size_t>(ble_att_mtu(kHandle)) - 3u - (k == 0 ? 1u : 0u), '.'); }
  m.len = static_cast<uint16_t>(text.size());
  std::memcpy(m.data, text.data(), text.size());
  ble_gatt_access_ctxt c = {BLE_GATT_ACCESS_OP_WRITE_CHR, &m};
  if (chrs[1].access_cb(kHandle, 12, &c, chrs[1].arg) != 0) { die("a write was refused"); }
}

void connect(char name) {
  ble_gap_event e = {};
  link_now.name = name; link_now.up = true; link_now.encrypted = true;
  advertising = false;
  e.type = BLE_GAP_EVENT_CONNECT; e.connect.status = 0; e.connect.conn_handle = kHandle;
  gap_cb(&e, nullptr);
  for (uint16_t attr : {10, 12}) {
    ble_gap_event s = {};
    s.type = BLE_GAP_EVENT_SUBSCRIBE; s.subscribe.conn_handle = kHandle; s.subscribe.attr_handle = attr; s.subscribe.cur_indicate = 1;
    gap_cb(&s, nullptr);
  }
  for (int k = 0; k < kFromPeer; ++k) { write_from_central(k); }
}

void disconnect() {
  ble_gap_event e = {};
  link_now.up = false;
  confirms.clear();
  e.type = BLE_GAP_EVENT_DISCONNECT; e.disconnect.reason = 0x213;
  gap_cb(&e, nullptr);
}

void nimble_task() {
  bool gone = false;
  ble_hs_cfg.sync_cb();
  connect('A');
  for (;;) {
    if (dropped && !gone) {
      gone = true;
      disconnect();
      if (swap_wanted) {
        if (!advertising) { die("nobody can connect any more"); }
        connect('B');
      }
    } else if (!confirms.empty()) {
      confirms.pop_front();
      ble_gap_event e = {};
      e.type = BLE_GAP_EVENT_NOTIFY_TX;
      e.notify_tx.conn_handle = kHandle; e.notify_tx.indication = 1; e.notify_tx.status = BLE_HS_EDONE;
      gap_cb(&e, nullptr);
    } else {
      to_app();
    }
  }
}

/* One session of the application; true when all of it went through */
bool session(int number) {
  static uint32_t used_gen;
  std::string stream;
  int records = 0;

  if (!ew_ble_wait_link(200)) { return false; }
  std::vector<uint8_t> in(ew_ble_max_frame() + 6u);        /* what ew_ble_gatt.h asks for: not one byte more, so that a sanitizer or a refusal would tell */
  if (used_gen == ew_ble_link_gen()) { (void)ew_ble_flush_stale(20, 60); }
  used_gen = ew_ble_link_gen();
  for (int k = 0; k < kRecords; ++k) {
    const std::string text = std::to_string(number) + "." + std::to_string(k);
    stream += std::string({1, 0, static_cast<char>(text.size())}) + text;
  }
  for (size_t at = 0; at < stream.size();) {               /* cut anywhere: half a record waits for the next call */
    const size_t n = at == 0 ? 4 : stream.size() - at < 25 ? stream.size() - at : 25;
    if (ew_ble_send_stream(reinterpret_cast<const uint8_t *>(stream.data()) + at, n) != 0) { return false; }
    at += n;
  }
  for (int tries = 0; tries < 10 && records < kFromPeer; ++tries) {
    const int r = ew_ble_recv_stream(in.data(), in.size(), 60);
    if (r < 0) { return false; }
    if (r > 0) {
      if (r < 3 || in[0] != 1 || (in[1] << 8 | in[2]) != r - 3) { die("a record that is none"); }
      got.push_back(std::to_string(number) + ":" + std::string(reinterpret_cast<char *>(in.data()) + 3, static_cast<size_t>(r - 3)));
      ++records;
    }
  }
  return records == kFromPeer && ew_ble_recv_stream(in.data(), in.size(), 200) == 0;      /* and what still waits to be sent goes out */
}

void print_list(const char *name, const std::vector<std::string> &v) {
  printf("\"%s\":[", name);
  for (size_t i = 0; i < v.size(); ++i) { printf("%s\"%s\"", i ? "," : "", v[i].c_str()); }
  printf("],");
}

void child(int n) {
  static char stack[1 << 18];
  ew_ble_cfg cfg = {};
  int done = 0;

  moment = n;
  cfg.device_name = "test";
  cfg.advertise_at_start = 1;
  printf("{\"n\":%d,", n);
  if (!ew_ble_init(&cfg)) { die("init"); }
  getcontext(&nim_ctx);
  nim_ctx.uc_stack.ss_sp = stack;
  nim_ctx.uc_stack.ss_size = sizeof(stack);
  nim_ctx.uc_link = nullptr;
  makecontext(&nim_ctx, nimble_task, 0);
  nimble_runs = true;
  to_nimble();
  for (int s = 1; s <= 4 && done == 0; ++s) {
    if (session(s) && !sent.empty() && sent.back()[0] == link_now.name) { done = s; }      /* one that got through to A just before A went does not count: the next one has to */
    ew_ble_reset_stream();
    if (!swap_wanted && dropped && !link_now.up && s == 2) { break; }
  }
  printf("\"hit\":%d,\"done\":%d,", dropped, done);
  print_list("sent", sent);
  print_list("got", got);
  die("ok");
}

}  // namespace

int main(int argc, char **argv) {
  swap_wanted = argc > 1 && strcmp(argv[1], "swap") == 0;
  full_frames = argc > 1 && strcmp(argv[1], "full") == 0;
  if (!swap_wanted && !full_frames && (argc < 2 || strcmp(argv[1], "drop") != 0)) { fprintf(stderr, "usage: %s swap|drop|full\n", argv[0]); return 2; }
  for (int n = 0; n < 2000; ++n) {
    int fd[2], status = 0;
    char buf[16384];
    size_t len = 0;
    fflush(stdout);
    if (pipe(fd) != 0) { return 4; }
    const pid_t pid = fork();
    if (pid == 0) { dup2(fd[1], 1); close(fd[0]); alarm(20); child(n); }
    close(fd[1]);
    for (ssize_t r; len + 1 < sizeof(buf) && (r = read(fd[0], buf + len, sizeof(buf) - 1 - len)) > 0;) { len += static_cast<size_t>(r); }
    buf[len] = '\0';
    close(fd[0]);
    waitpid(pid, &status, 0);
    if (status != 0) { printf("{\"n\":%d,\"hit\":1,\"end\":\"the process ended with %d\",\"done\":0,\"sent\":[],\"got\":[]}\n", n, status); continue; }
    fputs(buf, stdout);
    if (strstr(buf, "\"hit\":0") != nullptr) { break; }              /* the moment lies behind the last session: that was all of them */
  }
  return 0;
}
