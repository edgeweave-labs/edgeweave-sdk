# Firmware

The layers, and what may depend on what, are described in [docs/design/firmware-layers.md](../docs/design/firmware-layers.md). How a board is
added is in [docs/design/board-support.md](../docs/design/board-support.md).

| Folder | What it is |
|---|---|
| `node_core/` | The portable core of a node. It does not know Molt or ESP-IDF |
| `ew_system/`, `ew_solo/` | The device system layer, and the host of one app on a device without PSRAM |
| `ew_font/`, `fonts/` | Reader of the offline bitmap font, and its [description and license](fonts/README.md) |
| `host/` | The node core on Linux, for tests |
| `idf/common/ew_ble_gatt/` | BorrowLink over Bluetooth LE (NimBLE) |
| `idf/common/ew_compat/` | Connects the hooks of the node core to Molt; contains no logic of its own |
| `idf/common/ew_fbstore/` | Keeps the picture of the panel in flash, in turn over several slots |
| `idf/common/ew_runtime/` | The Lua runtime on ESP-IDF |
| `idf/kit/` | The project a board starts from, with an example |
| `tools/` | Generators and checks that run at build time |

Pins, partition tables and drivers of a board live in the board's own repository.

## Checks at build time

Tests on a PC have no small task stacks and no heap that runs out, so three things are checked on the linked image:

- **Stacks of callbacks** (`tools/stack_budget.py`). A callback called by an ESP-IDF service (event loop, esp_timer, NimBLE) runs on the small
  stack of that service. A board lists its callbacks in `idf/stack_budget.toml`; the tool adds up the deepest path from the disassembly and fails
  the build when it does not fit. `--check-sources` refuses a callback that is registered in the source but not listed.
- **Internal RAM when Bluetooth starts** (`tools/ram_budget.py`). NimBLE aborts the device when it gets no memory. A product states in
  `idf/ram_budget.toml` how much internal RAM is left at that moment and where the number comes from; the tool compares it with the need, computed
  from `ew_ble_budget.h`. A number that was not measured must say `estimate`. The component checks the same at run time and refuses to start.
- **Size and partitions** (`tools/board_build.py`), from the profile of the board.

## Evidence of a failed trial boot

After an update, a new image runs on trial until it is confirmed. During that time the log of the boot is also kept in flash, so that a failure without a
crash (no Wi-Fi, no Hub, power loss, timeout) still leaves evidence after the device has gone back to the old image. The format and the wear of the
flash are described in `ew_system/ew_triallog.h`. The Hub reads it with `sys.firmware.trial_log` and clears it with `ack_trial_log`. A board without
this feature does not announce the two methods.
