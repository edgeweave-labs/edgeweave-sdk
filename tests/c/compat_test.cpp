/*
 * compat-test: the real ew_compat.cpp (node_core's platform on top of Molt) with a Molt and an ESP-IDF made here. One command per run, one JSON line (tests/test_compat.py):
 *   boot <nvs: ok|full|newer|broken>                ew_compat_init: what it does in which order, with a flash store that starts, that has to be made empty first, or that does not start
 *   give_up <trial 0|1|2> <plat: none|bare|own> <old 0|1>   ew_compat_give_up on an image that is on trial (1), is not (0), or whose state cannot be read (2); without a platform, with one that has no restart, or with the
 *                                                   one of ew_compat_attach wrapped as the trial log wraps it; with an image to go back to or without
 *   restart                                         node_core's restart (plat.restart) of an image on trial
 *   confirm <trial 0|1|2> <works 0|1>               node_core tells the bootloader that the image is good (plat.ota_mark_valid): what the platform answers, when that can be written and when it cannot
 *   info <went_back 0|1> <rejected 0|1>             plat.ota_info: what the platform says of the last update
 */
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "ew_compat.cpp"        /* the whole component in this translation unit */
#include "ew_nvs.cpp"

namespace {
int trial;                      /* 0 valid, 1 pending verify, 2 cannot be read */
bool can_write = true;          /* the boot record can be written */
bool have_old = true;           /* there is an image to go back to */
bool nvs_up, nvs_blocked;       /* the store runs; it does not start before it has been erased */
esp_err_t nvs_error = ESP_OK;
molt::ota::LastUpdate last;
std::string log_text, did;      /* what happened, in order */
void note(const char *what) { did += did.empty() ? "" : " "; did += what; }
void (*wrapped)(void *);
void own_restart(void *ctx) { note("log-written"); wrapped(ctx); }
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
void esp_restart() { note("restart"); }
const char *esp_err_to_name(esp_err_t) { return "ESP_ERR"; }
esp_err_t nvs_flash_init() {
  note("nvs");
  if (nvs_error != ESP_OK && nvs_blocked) { return nvs_error; }
  nvs_up = true;
  return ESP_OK;
}
esp_err_t nvs_flash_erase() { note("erase"); nvs_blocked = nvs_error == ESP_FAIL; return ESP_OK; }

/* ---- Molt */
namespace molt::ota {
Session::~Session() = default;
esp_err_t PushUpdate::begin(std::size_t) { return ESP_OK; }
esp_err_t PushUpdate::write(const uint8_t *, std::size_t) { return ESP_OK; }
esp_err_t PushUpdate::finish() { return ESP_OK; }
void PushUpdate::abort() {}
esp_err_t PushUpdate::confirm() {
  if (trial != 0 && !can_write) { return ESP_FAIL; }
  trial = trial == 1 ? 0 : trial;
  return ESP_OK;
}
void PushUpdate::report_boot() { note(nvs_up ? "report" : "report-blind"); }      /* blind: it cannot read what became of the last update, and says that there was nothing */
PushUpdate::Status PushUpdate::status() {
  Status s;
  s.pending = trial == 1;       /* a state that cannot be read is not pending (ota_push.cpp) */
  s.last_update = last;
  return s;
}
bool pending_verify(bool &readable) { readable = trial != 2; return trial == 1; }
void rollback_and_reboot() { note(have_old ? "verdict" : "nowhere-to-go"); }
esp_err_t boot_factory() { return ESP_OK; }
}  // namespace molt::ota
namespace molt::remote_log {
bool install_persistent(molt_logring_persist *, std::uint8_t *, std::size_t) { note("log"); return true; }
bool read(bool, uint32_t, uint32_t, uint32_t, char *, std::size_t, molt_logline *, uint32_t, molt_logread *) { return false; }
uint32_t boot_count() { return 1; }
}  // namespace molt::remote_log
namespace molt::reset_reason { const char *name() { return "software"; } }

int main(int argc, char **argv) {
  if (argc == 3 && strcmp(argv[1], "boot") == 0) {
    nvs_error = strcmp(argv[2], "full") == 0 ? ESP_ERR_NVS_NO_FREE_PAGES : strcmp(argv[2], "newer") == 0 ? ESP_ERR_NVS_NEW_VERSION_FOUND : strcmp(argv[2], "broken") == 0 ? ESP_FAIL : ESP_OK;
    nvs_blocked = nvs_error != ESP_OK;
    ew_compat_init();
    printf("{\"did\": \"%s\", \"log\": \"%s\"}\n", did.c_str(), log_text.c_str());
    return 0;
  }
  if ((argc == 5 && strcmp(argv[1], "give_up") == 0) || (argc == 2 && strcmp(argv[1], "restart") == 0)) {
    const bool ordinary = argc == 2, own = ordinary || strcmp(argv[3], "own") == 0;
    node_platform plat;
    memset(&plat, 0, sizeof(plat));
    trial = ordinary ? 1 : atoi(argv[2]);
    have_old = ordinary || atoi(argv[4]) != 0;
    if (own) {
      ew_compat_attach(&plat);
      wrapped = plat.restart;
      plat.restart = own_restart;
    }
    const bool on = ew_compat_on_trial();
    if (ordinary) {
      plat.restart(plat.ctx);
    } else {
      ew_compat_give_up(strcmp(argv[3], "none") == 0 ? nullptr : &plat, "no memory");
    }
    if (own) { note("|"); plat.restart(plat.ctx); }      /* a restart later on is an ordinary one again */
    printf("{\"on_trial\": %s, \"did\": \"%s\", \"log\": \"%s\"}\n", on ? "true" : "false", did.c_str(), log_text.c_str());
    return 0;
  }
  if (argc == 4 && strcmp(argv[1], "info") == 0) {
    node_platform plat;
    char slot[16], image[16];
    int pending = -1, rejected = -1;
    memset(&plat, 0, sizeof(plat));
    last.went_back = atoi(argv[2]) != 0;
    last.rejected = atoi(argv[3]) != 0;
    ew_compat_attach(&plat);
    plat.ota_info(plat.ctx, slot, sizeof(slot), &pending, image, sizeof(image), &rejected);
    printf("{\"pending\": %d, \"rejected\": %d}\n", pending, rejected);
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
