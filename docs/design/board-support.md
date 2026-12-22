# Which boards the SDK runs on, and how a board is added

EdgeWeave runs on every ESP32 family. What differs between boards is **data and drivers**; what a chip has is written once, in
[`contract/chips.toml`](../../contract/chips.toml), and everything else is worked out from that file and the board's own profile. This page says what each chip can do, what it cannot do and
why, and what a new board has to bring.

## Three layers

| Layer | Where | Says or does |
| --- | --- | --- |
| Chip | `contract/chips.toml` | What the silicon has: cores, internal RAM, PSRAM modes, radios, Ethernet, USB, how it can reach the Hub. Compared with ESP-IDF by `tools/check_chips.py`. |
| Board | `board.toml` of the board pack | Chip, flash, PSRAM, pins, the capabilities it offers ([board-profile.md](../reference/board-profile.md)). |
| Drivers | the board pack's components | The callbacks of `node_platform` that need the board's own parts: panel, touch, sensors, audio. |

The build follows from the first two: `firmware/tools/board_build.py` writes the sdkconfig, the partition table, the capacities of `node_core`, the pin macros and the list of components.
**No tool, component or example carries a table of boards**, and a fact is never written twice: a build whose sdkconfig says something else than the profile is reported by `board_build.py check`.

## Support levels

| Level | What runs | What it needs |
| --- | --- | --- |
| `system` | Everything: the device system layer (home screen, settings, permissions, app installation, overlay, blobs) and Lua apps on the device. Includes `node`. | 2 MB of PSRAM or more |
| `app` | One app at a time on the device itself, installed from the Hub or built into the firmware; no home screen, no second app, always awake ([small-devices.md](small-devices.md)). Includes `node`. | No PSRAM. A chip with 32 KB or more for an app, and a board that asks for it: `[firmware] apps = "one"` |
| `node` | The board offers its capabilities to the Hub (screen, input, sensors, audio, firmware update, log, crash record). Apps run on the Hub and use the board as if it were local. | A link to the Hub |
| `none` | Nothing: the chip has no link this SDK has a driver for. | |

The level is computed (`contract/chips.py`, `support()`), never declared. A profile that offers something only the system layer provides, on a board that cannot run it, is refused at build time.

### Why the system layer needs PSRAM

The state of a node with a 480x800 screen is about 170 KB, the system layer adds about 40 KB and its buffers, and an app may use up to 2 MB of Lua memory. The largest internal RAM of a chip here is
768 KB (P4) and 512 KB for a chip with a radio, and the example node with Wi-Fi already has 135 to 195 KB of it in static use before the radio starts. An app needs none of this: what does not fit is the system layer. A
board without PSRAM therefore gets another host, made for one app ([small-devices.md](small-devices.md)).

## The chips

| Chip | Highest level | Links to the Hub | Cannot, and why |
| --- | --- | --- | --- |
| ESP32 | `system` with PSRAM | Wi-Fi, Ethernet, Bluetooth | No built-in USB: flashing and console need a USB-serial chip |
| ESP32-S2 | `system` with PSRAM | Wi-Fi | No Bluetooth: the radio is not in the chip |
| ESP32-S3 | `system` with PSRAM | Wi-Fi, Bluetooth | |
| ESP32-C5 | `system` with PSRAM | Wi-Fi, Bluetooth | One core; no I80, RGB or camera interface |
| ESP32-C61 | `system` with PSRAM | Wi-Fi, Bluetooth | One core. No RTC memory: the log ring survives a restart, not a deep sleep |
| ESP32-P4 | `system` with PSRAM | Ethernet | No radio in the chip. Wi-Fi through a companion chip (ESP-Hosted) has no driver here |
| ESP32-C2 | `node` | Wi-Fi, Bluetooth | No PSRAM interface; 256 KB of RAM, the tightest one; no I2S (no audio); no RTC memory |
| ESP32-C3 | `node` | Wi-Fi, Bluetooth | No PSRAM interface |
| ESP32-C6 | `node` | Wi-Fi, Bluetooth | No PSRAM interface |
| ESP32-H2 | `node` | Bluetooth, through a host's bridge | No Wi-Fi and no PSRAM interface; 4 KB of RTC memory, so half the log ring |

- A board **without PSRAM** is a `node`, whatever its chip is, or runs one app itself when its profile asks for it and the chip has the room (`app_kb` in `chips.toml`; the numbers are in [small-devices.md](small-devices.md)).
- A board with **2 MB of flash** has one slot for the firmware: no update over the air. `sys.firmware` then does not offer the methods that write.
- **Not covered:** ESP32-S31 and other chips that are not in ESP-IDF 5.5.3; Thread and Zigbee as a link to the Hub (the 802.15.4 radio of C5, C6 and H2 is recorded in the table and not used).

How far each level is verified: every chip in the table is **built and linked** at the level `node` (`make matrix`). The system layer compiles for S3, P4, C5, ESP32 and S2, and has only run on an S3.
The level `app` has run on an emulated C3 and ESP32. The boards that exist are four with an S3 and one with a C3, each with a project of its own; nothing built with the kit has run on hardware yet. How much heap is left once Wi-Fi or Bluetooth is up is to be measured on the
first board of each chip.

## What a board does not have, it does not announce

A node announces the kinds of its profile, and of every kind only the methods its firmware can carry out: `node_core` leaves out a method whose callback the platform does not fill in
([capability-gating.md](capability-gating.md)). A board without a screen has no `display.scene` in its profile, and `node_core` then needs no framebuffer. A callback that is required and missing stops the node at start with
its name in the log.

## Adding a board

1. **Profile.** Write `board.toml`. For a chip with one PSRAM mode, a flash of 4 MB or more and Wi-Fi, `chip`, `flash_mb`, `psram_mb`, the pins and the capabilities are all the build needs.
   The table `[firmware]` is for what cannot be worked out: which links to build, quad or octal PSRAM on an S3, another console, an app on the device without PSRAM.
2. **Project.** Copy `firmware/idf/kit/example/`: a `CMakeLists.txt` that names the profile and the board's own components, and an `app_main` that fills in the callbacks.
3. **Drivers.** Put them in components of the board pack and hand them to `node_platform`: `display_present`, `read_sensor`, `play_pcm`, and so on. A panel that moves for a long time after it has its picture (e-paper: 0.5 to 1 s) should give `display_present_ex` and `display_settle`: the core then sets `node_present.nowait`, the driver starts the refresh and returns, and the core asks `display_settle` how it ended; without `display_settle` every refresh is waited for and no input is handled meanwhile.
4. **Check.** `board_build.py check` for the sdkconfig, `stack_budget.py` for the callbacks, then the device.

Nothing in the SDK changes for a new board. A new **chip** is a table in `chips.toml` and a variant in `build_matrix.py`; a new **capability** is an entry in the contract, a method table in `node_core` and a callback in
`node_platform`, and boards that do not fill it in do not announce it.

### The kit

`firmware/idf/kit/` is the ESP-IDF part every board used to copy: `kit.cmake` (generates the build from the profile), `ew_node_idf` (start, links, picture store, sleep, update over the air, log, crash record) and the
example. A link, the picture store and Bluetooth are only compiled for a board that uses them. A board does not have to use the kit: the boards that exist keep their own projects, which build as before.

`stack_budget.py --check-sources` leaves the kit's folder to the kit's own `stack_budget.toml`; a board that builds the kit passes that folder by name.

## Keeping it true

| Check | What it catches |
| --- | --- |
| `make test` | A profile the chip cannot carry out, a generated build that differs from the profile, a method that is announced and not there, wrong sizes of stack frames |
| `make matrix` (needs ESP-IDF) | A chip or a variant that no longer builds, an image that does not fit its slot, a callback that does not fit its task's stack, less memory for an app than promised |
| `make emulate` (needs ESP-IDF and QEMU) | An app on an emulated C3 or ESP32 that does not start, reach the Hub, install, or leave the device working after it went wrong |
| `python3 tools/check_chips.py --idf $IDF_PATH` | A fact in `chips.toml` that ESP-IDF disagrees with |

## Apps without PSRAM

A board chooses: its apps run on the Hub (level `node`, the default), or one app runs on the device (level `app`). Why there is a host of its own for that, and what was not done: [small-devices.md](small-devices.md#the-other-ways).
