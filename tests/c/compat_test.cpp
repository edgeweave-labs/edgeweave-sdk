/*
 * compat-test: the real ew_compat.cpp (node_core's platform on top of Molt) with a Molt and an ESP-IDF made here. One command per run, one JSON line (tests/test_compat.py):
 *   give_up <trial 0|1|2> <plat: none|bare|own>     ew_compat_give_up on an image that is on trial (1), is not (0), or whose state cannot be read (2); without a platform, with one that has no restart, or with one of its own
 *   confirm <trial 0|1|2> <works 0|1>               node_core tells the bootloader that the image is good (plat.ota_mark_valid): what the platform answers, when that can be written and when it cannot
 */
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "ew_compat.cpp"        /* the whole component in this translation unit */

namespace {
int trial;                      /* 0 valid, 1 pending verify, 2 cannot be read */
bool can_write = true;          /* the boot record can be written */
int restarts, own_restarts;
std::string log_text;
void own_restart(void *) { ++own_restarts; }
}  // namespace

/* ---- ESP-IDF */
void stub_log(const char *fmt, ...) {
  char line[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  log_text += line;
}
void esp_restart() { ++restarts; }

/* ---- Molt */
namespace ota {
Session::~Session() = default;
esp_err_t PushUpdate::begin(std::size_t) { return ESP_OK; }
esp_err_t PushUpdate::write(const uint8_t *, std::size_t) { return ESP_OK; }
esp_err_t PushUpdate::finish() { return ESP_OK; }
void PushUpdate::abort() {}
void PushUpdate::confirm() { if (trial == 1 && can_write) { trial = 0; } }
void PushUpdate::report_boot() {}
PushUpdate::Status PushUpdate::status() {
  Status s;
  s.pending = trial == 1;       /* a state that cannot be read is not pending (ota_push.cpp) */
  return s;
}
esp_err_t boot_factory() { return ESP_OK; }
}  // namespace ota
namespace remote_log {
bool install_persistent(molt_logring_persist *, std::uint8_t *, std::size_t) { return true; }
bool read(bool, uint32_t, uint32_t, uint32_t, char *, std::size_t, molt_logline *, uint32_t, molt_logread *) { return false; }
uint32_t boot_count() { return 1; }
}  // namespace remote_log
namespace reset_reason { const char *name() { return "software"; } }

int main(int argc, char **argv) {
  if (argc == 4 && strcmp(argv[1], "give_up") == 0) {
    node_platform plat;
    memset(&plat, 0, sizeof(plat));
    trial = atoi(argv[2]);
    if (strcmp(argv[3], "own") == 0) { plat.restart = own_restart; }
    const bool on = ew_compat_on_trial();
    ew_compat_give_up(strcmp(argv[3], "none") == 0 ? nullptr : &plat, "no memory");
    printf("{\"on_trial\": %s, \"restarts\": %d, \"own\": %d, \"log\": \"%s\"}\n", on ? "true" : "false", restarts, own_restarts, log_text.c_str());
    return 0;
  }
  if (argc == 4 && strcmp(argv[1], "confirm") == 0) {
    node_platform plat;
    memset(&plat, 0, sizeof(plat));
    trial = atoi(argv[2]);
    can_write = atoi(argv[3]) != 0;
    ew_compat_attach(&plat);
    const int rc = plat.ota_mark_valid(plat.ctx);
    printf("{\"rc\": %d, \"on_trial\": %s}\n", rc, ew_compat_on_trial() ? "true" : "false");
    return 0;
  }
  return 2;
}
