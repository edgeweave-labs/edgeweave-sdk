# An app on a device without PSRAM

A chip without PSRAM (ESP32-C3, C6, H2, and any ESP32 board that left it out) can run an app itself: one at a time, with the same app folder, the same Lua libraries, the same messages and the same installation from the Hub as
a device with a system layer. This page says why that did not work before, what an app gets and does not get, which chips have the room, and how the numbers are kept true.

## Why it did not work

It was never the size of Lua. On an ESP32-C3:

| What | Bytes | |
| --- | --- | --- |
| Internal RAM the heap can use, bare ESP-IDF | 321,932 | |
| The runtime with `weave` loaded and an app that only logs | 25,216 | fits ten times |
| The same with a page of `weave.ui` | 67,904 | fits |
| The system layer (`firmware/ew_system`) before any app | more than 170,000 | its state, a 64 KB output and a 65 KB message buffer, a home screen as a second Lua heap |
| The Lua heap | 0 | `ew_runtime` only ever asked for PSRAM |

So two things were in the way: a host written for a device with many apps, and an allocator that had only one place to ask. The host of a small device is another one, `firmware/ew_solo`; the rules it shares with the system layer
(what a package is, what the messages look like, how text becomes a picture) are the same files, not copies.

## What was made smaller

| What | Saves on a C3 | How |
| --- | --- | --- |
| Built-in Lua libraries stay in flash | 5 KB for any app, 20 KB for one with `weave.ui` | Their bytecode is used where it is instead of being copied (`deps/lua/VERSION.md`) |
| The screen in pieces | the whole framebuffer less 4 KB: 12 KB at 128x128, 72 KB at 320x240 | A self-lit screen whose board gives `plat.display_rows` is drawn a few rows at a time |
| The node's buffers hold what the board declares and no more | 16 KB | `board_build.py limits()` |
| Code of ESP-IDF and of the Wi-Fi driver runs from flash | about 36 KB | Options ESP-IDF documents for this; the Wi-Fi settings are its "minimum" rank: slower, and still far more than a scene needs |

Only the first applies to every device. The others are for a board that asks for an app.

## A board asks for it

```toml
[firmware]
apps = "one"
```

The board's support level is then `app` ([board-support.md](board-support.md)). It is asked for and not given to every board, because it costs 220 to 290 KB of flash (measured on all ten chips) and the memory, and because **the device stays awake**: a deep sleep
would end the app. A battery board that wakes every ten minutes keeps its apps on the Hub, as before. The profile also names `sys.install` when the Hub may install apps; without it the device runs the app of its firmware.

The kit does the rest: `EW_APP_DIR` builds an app into the firmware, a partition `ewapps` (1/32 of the flash, 64 to 256 KB) keeps an installed one, and `app_main` adds one line (`ew_solo_idf_attach`). The partition table changes, so
a device that is already in use needs one flash over the cable; without the partition it still runs the app of its firmware.

## What an app says it needs, and what it is told

Nothing new: `app.toml` already says it.

- `[needs.<name>] kind = ...`. A capability the device does not have refuses the app before it starts, unless `optional = true`: then `weave.need` returns nil and the app does without it.
- `heap_kb`: the most Lua memory the app may use. An app that asks for more than this device can give is refused. Without it the app gets all there is.

The refusal is a sentence with the number, and it is the answer to the installation, not something found out later on the device:

| Situation | Answer |
| --- | --- |
| Needs a camera | `missing: the app needs camera.still (cam), this device cannot give it` |
| Wants 900 KB | `too_large: the app asks for 900 KB of memory, this device can give an app 154 KB` |
| The files do not fit | `too_large: the package has 300 KB, this device has room for 60 KB` |

The same sentence is on the screen, when the device has one, and in the log.

What the app then gets, in order: everything; then no optional capabilities; then no start and a reason. It never gets less memory than it declared.

## What a small device does not do

- **One app at a time.** No home screen, no second app behind it, no overlay, notifications, widgets or settings page. An installed app replaces the one of the firmware; removing it brings that one back.
- **Settings** of the app are the ones of its package. A setting that a person changes (`kind = ...`) is refused when the firmware is built.
- **Capabilities of another device** (borrowed through the Hub) are not there: an app that needs them runs on the Hub.
- `weave.store` has 2 KB (`weave.store.limit()` says so).
- `raster.text` only when the board gives a font. Without it `weave.ui` has no letters; the letters of `display.scene` are always there.

## When an app goes wrong

The node has to go on, because it is the way to replace the app.

- **Memory.** The app has a limit, measured before it starts: what is free, less what the link to the Hub will still take (40 KB for Wi-Fi, 32 for Bluetooth or Ethernet), less 12 KB nobody may touch, less the buffers of the host. Its allocator refuses before
  the floor is reached. The app gets a memory error and is started again at the next key or after a minute.
- **Stack.** The app's task has 12 KB. Lua counts nested calls, and its count of 200 needs more than 100 KB, so the runtime also checks the real end of the stack (`rt_set_stack_end`): a function that calls itself for ever gets
  `C stack overflow`.
- **Time.** A turn has an instruction limit, as everywhere. One gap is known: a search with a pathological Lua pattern counts as one instruction and can take very long.
- **Updates.** A package is written to the free half of the partition and becomes the installed app with its last write. A power cut before that leaves the old one.

## Which chips have the room

`app_kb` in [`contract/chips.toml`](../../contract/chips.toml): the largest Lua heap of one app, next to a node with the first link of the chip and a 128x128 screen drawn in pieces. For comparison, the sample app of the kit runs in 48 KB
(40 is too little) and a page of `weave.ui` in 80 (68 is the least).

| Chip | Link | Memory for an app (KB) | How known | The sample app (48 KB) | A page of `weave.ui` (80 KB) |
| --- | --- | --- | --- | --- | --- |
| ESP32-P4 | Ethernet | 272 | worked out | yes | yes |
| ESP32-C6 | Wi-Fi | 232 | worked out | yes | yes |
| ESP32-S3 | Wi-Fi | 176 | worked out | yes | yes |
| ESP32-C3 | Wi-Fi | 152 | measured | yes | yes |
| ESP32 | Wi-Fi | 128 | measured | yes | yes |
| ESP32-C5 | Wi-Fi | 120 | worked out | yes | yes |
| ESP32-H2 | Bluetooth | 96 | worked out | yes | yes |
| ESP32-S2 | Wi-Fi | 72 | worked out | yes | **no** |
| ESP32-C61 | Wi-Fi | 64 | worked out | yes | **no** |
| ESP32-C2 | Wi-Fi | 48 | worked out | yes | **no** |

Three chips are small: the ESP32-S2 and the C61 have no room for a page of `weave.ui` with some margin, and the ESP32-C2 runs the sample app with nothing to spare. An app for them draws with `display.scene` itself.
No chip is left out altogether. An ESP32-S3 with PSRAM turned off, and a P4, are in the table for completeness; with PSRAM they have the system layer.

- **Measured** means the image ran in Espressif's QEMU: the chip's real memory layout, ESP-IDF, the node, the runtime and the app, connected to a Hub over the emulator's network card.
- **Worked out** means the image was built for the chip and the rest follows from its map: the RAM behind the static data less what was measured on the other two (46 KB before the app starts, the same on both).
- **Nobody has run this on a chip yet.** The 40 KB for Wi-Fi are a reserve above Espressif's own tables, not a measurement; QEMU has no radio. The log line `ew_app: ... lowest=` of the first real device says whether it holds. The
  speed of an app is not known either.

## Keeping it true

| Check | What it catches |
| --- | --- |
| `make test` (`tests/test_solo.py`) | The host on a model of the device whose memory really ends: refusals, installation, power cuts, runaway memory and recursion |
| `make emulate` (needs ESP-IDF and QEMU) | The images for the C3 and the ESP32 start, draw, reach the Hub, take an app over the network, survive one that takes all the memory and one that recurses for ever, and refuse what does not fit |
| `make matrix` (needs ESP-IDF) | An image that leaves less memory for an app than `chips.toml` promises |

## The other ways

| Way | For | Against |
| --- | --- | --- |
| **One app, its own small host** (this page) | Works offline, same package and installation, 130 to 150 KB for the app | One app at a time |
| The system layer cut down until it fits | One host for all devices | Its state and buffers are made for several apps: what is left after cutting is a host for one app, with every existing device at risk on the way |
| The Hub runs the app and the device only shows it (level `node`) | Nothing to install, the smallest chips, sleeping boards | Nothing happens without the Hub |

The third is still what a board gets that does not ask, and what a sleeping board should use.
