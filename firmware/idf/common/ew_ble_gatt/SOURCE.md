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
