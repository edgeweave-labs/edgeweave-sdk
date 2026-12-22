/* ew_compat (node_core to Molt) is C++; the rest of this component is C. A board whose flash has no second slot takes no update: the callbacks are taken out, so the node does not announce it. */
#include "ew_compat.h"
#include "ew_node_priv.h"

void ew_node_compat_start(void) { ew_compat_init(); }

void ew_node_compat_give_up(const node_platform *plat, const char *why) { ew_compat_give_up(plat, why); }

void ew_node_compat_attach(node_platform *plat) {
  ew_compat_attach(plat);
  plat->ota_boot_factory = nullptr;   // a generated partition table has no rescue image; a board that has one sets it again
#if !EW_BOARD_OTA
  plat->ota_begin = nullptr;
  plat->ota_write = nullptr;
  plat->ota_finish = nullptr;
  plat->ota_abort = nullptr;
  plat->ota_info = nullptr;
  plat->ota_mark_valid = nullptr;
  plat->ota_gate = nullptr;
  plat->ota_ask = nullptr;
#endif
}
