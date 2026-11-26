# Source

The GATT server was written by hand for the lcd349 board pack (2026-11-19, hardware-tested there) and moved here, unchanged in behaviour, when a second board (Metalio) needed it (2026-11-26).
Nothing was copied from another project. Where each fact comes from:

- GATT layout (service UUID `8767BAC8-7F7D-4DFA-AAE2-F24E1785091E`, Control `2558681A-40D2-4932-90BC-1DD18B5871EC`, Reliable Data `B809C14E-36ED-4D47-8DF7-6DA79E181B19`, one value is one
  frame, the characteristic decides the channel): BorrowLink `docs/PROTOCOL.md` sections 6 to 8. `tests/test_ble_gatt_source.py` compares the little-endian bytes in the source with the protocol text.
- NimBLE API (server, indicate, bonding, ATT_MTU, start and stop of the port): ESP-IDF v5.5.2's own `components/bt` (`host/nimble` and `porting/nimble`); no managed component.
- Encryption: the characteristics require `min_key_size` 16 and NimBLE bonding (No IO, Just Works, `sm_sc` on, keys in NVS: `CONFIG_BT_NIMBLE_NVS_PERSIST`). An unencrypted write is refused, BlueZ then encrypts and retries.
- MTU: ATT allows up to 527 (`BLE_ATT_MTU_MAX`), the board asks for 512 (`CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU`); the session announces `max_rx = ATT_MTU - 6` (`ew_ble_max_frame`).
- Only one indication can be in flight (a NimBLE limit): the others wait in a queue and the next one goes when the confirmation (`NOTIFY_TX`) arrives; a large scene is cut into small frames, slow but not broken.

Deliberate choices (v1), unchanged from the board pack:

- Control and Reliable Data only; the Realtime characteristic is not opened.
- One connection, one session; a disconnect starts everything again.

What is new in the shared component (only these are not hardware-tested yet; the rest ran on the lcd349):

- `ew_ble_cfg`: the device name, the advertising interval, the connection interval asked for, and whether it advertises as soon as the host stack is synced (`advertise_at_start`) are the board's parameters; the
  defaults are the lcd349's values (20 to 40 ms advertising, 7.5 to 15 ms connection, 4 s supervision).
- `ew_ble_deinit()` and a second `ew_ble_init()`: a board that opens BLE only for a window stops NimBLE and the controller afterwards (no advertising, no connection, the RAM back) and starts them again at the next window.
  The sequence is the one of ESP-IDF's documentation (`nimble_port_stop`, `nimble_port_freertos_deinit`, `nimble_port_deinit`), then a fresh `nimble_port_init` with the service table added again. Not run on a real chip.

Memory (2026-11-27, after the Metalio v0.2.31 abort in `ble_gatts_start`; nothing of it is hardware-tested yet):

- NimBLE's host takes memory with `bt_osi_mem_malloc` (ESP-IDF v5.5.2 `components/bt/porting/mem/bt_osi_mem.c`), which ends in `assert(mem != NULL)`; an assert cannot be caught. So `ew_ble_init()` checks the heap
  first (`ew_ble_budget.h`) and answers false with `EW_BLE_ERR_NO_MEMORY` when the need is not there. The need is the host's pools, computed from the build's NimBLE options (`CONFIG_BT_NIMBLE_MSYS_*`,
  `CONFIG_BT_NIMBLE_TRANSPORT_*`), and where `CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_*` puts them. The controller's heap (internal, DMA-capable: `BLE_CONTROLLER_MALLOC_CAPS` in `controller/esp32c3/bt.c`, which the ESP32-S3
  shares) and NimBLE's events, mutexes, semaphores and callouts (`bt_osi_mem_malloc_internal` in `porting/npl/freertos/src/npl_os_freertos.c`) are internal whatever the mode. Three numbers are estimates
  (`EW_BLE_CTRL_INTERNAL`, `EW_BLE_NPL_INTERNAL`, `EW_BLE_KEEP_INTERNAL`, `EW_BLE_HOST_TABLES`): the first on-device run logs `ble started: internal A -> B free (took N)` and they are replaced by it.
- `CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL` (host in PSRAM) can be chosen when `SPIRAM_USE_MALLOC` or `SPIRAM_USE_CAPS_ALLOC` is on (`components/bt/host/nimble/Kconfig.in`). A board with PSRAM and a busy internal
  heap should; the lcd349 keeps the default (internal) and is unchanged.
- `ew_ble_cfg.queues_external`: the two frame queues (24 + 8 frames, about 17 KB) from PSRAM (`xQueueCreateWithCaps`), when asked and there is PSRAM; the default is the internal heap as before.
- `ew_ble_bond_count()` works with NimBLE stopped: it counts the keys `our_sec_1` to `our_sec_<MAX_BONDS>` in the NVS namespace `nimble_bond` (`host/store/config/src/ble_store_nvs.c` of ESP-IDF v5.5.2), read-only;
  while NimBLE runs it is NimBLE's own count. This is NimBLE's storage format (an implementation detail of ESP-IDF), so a board logs when the two disagree. Starting the stack just to count the pairing is what made
  v0.2.31 start BLE at every boot.
