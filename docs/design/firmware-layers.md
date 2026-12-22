# Firmware layering and the external libraries

EdgeWeave's own code only carries the semantics that are specific to EdgeWeave. Everything generic lives in two external libraries, each with its own repository, tests and rules.
**Dependencies only point downward, and the external libraries do not know EdgeWeave.**

```
 +- Host (Hub side, the platform) -----------------------------------------------------------+
 |  Hub / CLI / apps: hub/, cli/, apps          <- capability semantics are in                |
 |      | uses                                     contract/capabilities.toml                 |
 |      v                                          (sys.firmware, sys.log: methods and types) |
 |  link/  (the Python implementation of BorrowLink, tested with the golden vectors of        |
 |          deps/borrowlink/docs/PROTOCOL.md)                                                 |
 +------+---------------------------------------------------------------------------------+
        | BorrowLink wire format (TCP stream binding / BLE GATT); no semantics at this layer
 +------+- Device side (the platform's firmware) ---------------------------------------------+
 |  board layer  firmware/idf/<board>/   pins, partition table, drivers, per-board differences |
 |      | ew_compat_init(), ew_compat_attach(&plat)                                           |
 |      v                                                                                     |
 |  glue layer  firmware/idf/common/ew_compat/   only wires node_core's hooks to the Molt API  |
 |      | implements the node_platform table             | calls Molt's public API            |
 |      v                                                |                                    |
 |  node_core  firmware/node_core   portable core:       |                                    |
 |  declaration, RPC (including the sys.firmware and     |                                    |
 |  sys.log protocol surface), authentication, sleep     |                                    |
 |  cycle; does not know Molt                            |                                    |
 |      | uses bl_driver (the connection layer)          |                                    |
 +------+------------------------------------------------+------------------------------------+
        v                                                v
 +-----------------------------+        +----------------------------------------------+
 | BorrowLink (deps/borrowlink) |        | Molt (deps/molt)                             |
 | transport and codecs:        |        | everything about OTA, and other reusable      |
 | session, frame, Message      |        | device features (the remote log ring buffer   |
 | profile, stream binding,     |        | and its ESP_LOG hook)                         |
 | BLE GATT                     |        | generic; does not know EdgeWeave              |
 +-----------------------------+        +----------------------------------------------+
   (the two libraries do not know each other, and neither knows any layer above)
```

The board layer of a new board is mostly shared: `firmware/idf/kit/` generates the build from the board profile and brings the links, the picture store, sleep and the crash record; the board pack adds its drivers
([board-support.md](board-support.md)).

The Linux platform layer `firmware/host` sits at the same level as the glue layer: it is also an implementation of node_core's platform, and it may include Molt's pure-C parts so they can be tested.

## What each layer does

| Layer | Responsible for | Must not | How to change it |
|---|---|---|---|
| **Molt** | Every detail of OTA: slot choice, header checks, erasing, writing, verifying, switching the boot partition, rollback and mark-valid, the refusal rules of a pushed update (`ota::PushUpdate`), and other reusable device features. The remote log ring buffer (`molt/logring.h`) and the `esp_log_set_vprintf` hook (`molt/remote_log.hpp`) are here too. | Know EdgeWeave: node_core, BorrowLink, the Hub, capability names, board names, EdgeWeave headers or serialisation. Keep parameters or extension points that nobody uses. | In its own repository, in small commits. Pure logic should be host-runnable C or C++ with Molt's own host tests (`tests/host/run.sh`); parts that need the ESP-IDF must build in `examples/component-smoke`; the README is updated with the change. The platform then only moves the `deps/molt` submodule pointer and never copies code. |
| **BorrowLink** | Transport and codecs: sessions (HELLO, ACCEPT, seq, RESET), frames, the Message profile, the stream binding, the BLE GATT carriage, and generic transport features (generic fragmentation of large data, backpressure). | Know EdgeWeave's capabilities, the Hub, boards or Molt; know what OTA or logs mean (a firmware chunk or a log sequence number is semantics, not transport). | Only in the upstream repository. The wire format is defined only in its `docs/PROTOCOL.md`; a change to it comes with golden-vector tests, and both the Python implementation (`link/`) and the C driver are checked against the same vectors. The platform then only moves the `deps/borrowlink` pointer. Do not change it when you do not have to. |
| **Glue layer** `ew_compat` | Map node_core's hooks (`ota_begin/write/finish/abort/info/mark_valid`, `restart`, `log_tail`) to the Molt API, one hook one call; at boot, in this order: install Molt's log hook, start the flash store (NVS), let Molt report the boot. | Contain any OTA or log logic; call `esp_ota_*`, `esp_partition_*` or similar ESP-IDF APIs directly; add decisions, retries or state. | In the platform repository, only the mapping. Logic always goes back to Molt. |
| **Board layer** | Pins, partition table (`partitions.csv`), drivers, per-board settings. | Touch OTA or Molt; set `plat.ota_*` or `plat.log_tail`; call `esp_ota_*`, `ota::` or `remote_log::`. A board only calls the two glue-layer functions. | In the platform repository; follow the `board-bringup` skill. |
| **node_core** | The portable core: send and receive through BorrowLink's `bl_driver`, authentication, capability declaration, the RPC protocol surface (the encoding of `sys.firmware` and `sys.log`), `display.scene`, the sleep cycle. | Know Molt: no Molt header, no `ota::`, `molt_` or `remote_log::`. No ring buffers or file writing. No wire formats of its own. | In the platform repository; the contract is only in `contract/capabilities.toml`. |
| **Hub / CLI** | The capability pool, RPC routing, permissions, version comparison and the *semantics* of pushing firmware (which board gets which image, chunk size, timeouts, resume, log cursors), and `weave`. | Put semantics into BorrowLink or Molt. | In the platform repository. |

## The trial state

A newly installed image runs *pending verify*: the bootloader goes back to the old image at the next restart until somebody marks the new one valid. The owners:

| What | Owner | Why |
|---|---|---|
| Whether the image is valid, and the rollback itself | Molt and the bootloader | `ota_mark_valid`, the restart that rolls back |
| When to mark it valid | node_core | The one condition is "the Hub accepted this image's announcement" (the first successful round), and node_core is the only place that talks to the Hub |
| When to give up and go back | node_core, with one number from the board (`node_config.trial_windows`) | An image that neither crashes nor restarts would stay on trial for ever; the evidence ("the network was there and this image could not use it") is node_core's rounds, so the decision is too |
| The log of the trial boot | The board layer (`ew_trial_log.hpp`, `ew_triallog.c`) | Evidence belongs to the device until the Hub has stored it; the planned restart goes through the same `plat.restart` wrapper, so the reason is in the log it leaves |

The rule is evidence, not time. A failed round is **evidence** when the network was there and the image could not use it: the round got as far as joining a known access point that the scan saw (and the password was not the
reason: that is the environment's, the old image fails the same), getting an IP, the session, the authentication or the announcement. It is **not** evidence when nothing was in range (the scan), when the host was not reachable (off,
refused, no answer), when the link dropped later, or when the step is not known. Evidence is counted in **windows**, not rounds (`plat.net_window` says which window a round is in; without it every round is its own window), and
`trial_windows` windows send the image back by a planned restart (it flushes the picture and the trial log first, and waits while the owner is using the device, `plat.trial_busy`, asking again at the next failed round).
The numbers of the old rule (3 failed rounds and 30 minutes of uptime) are gone, and the clock that counted sleep (`plat.uptime_ms`) with them: rounds of nothing (the radio was off) and minutes of an environment that was not
there sent a good image back an hour after it was pushed. The default is 0 = never: a board opts in with a number and writes the reason for it next to it.

**On trial there is no sleep that ends with a restart.** Waking from a deep sleep is a restart, and the bootloader answers a restart of an unproven image with the old one, whatever the reason. So:

- *A node that sleeps between two rounds* (`node_config.deep`) stays awake while its image is on trial and tries again every `backoff_base_s`, until the Hub has accepted it or `trial_windows` said that it cannot. Being awake costs the battery, so the trial ends after `trial_awake_s` seconds (600 by default) with a planned restart that says why. This is the one place where time decides: such a board has no cheaper way to keep the image alive. The platform gives `plat.wait_ms` for the pauses; without it there are three rounds, one after the other.
- *A device that stays on* has light sleep, which keeps the RAM. Its power policy gets `ew_power_input.trial` (from `node_on_trial`) and never answers with a deep sleep then: where one is due (a low battery, or hours of lock) the clock on the lock screen is paused as usual and the device sleeps from one sync window to the next, without the minute wakes. Each window is one more chance, and when the image is valid the deep sleep follows at once.
- *The battery wins.* The shutdown at the voltage that damages the cell (`ew_power_low_battery`) does not ask about the trial. The image goes back then, and the Hub pushes it again.

**An image that cannot start has to say so.** A new image that stops where there is no memory for the node, or where the node does not start, neither crashes nor restarts, so the bootloader never takes it back. The board layer calls `ew_compat_give_up(plat, why)` at those places: on trial it restarts, planned, into the image before it; a valid image stays where it is, because the restart would only bring the same image to the same end. `ew_compat_on_trial()` is the question alone, and needs no node. It is asked where the start has failed, not by a timer or a watchdog. The kit's start does it already.

**Going back is not the same as being unfit.** The bootloader takes an image on trial back at any restart; what differs is whether the same version is worth another try. Molt remembers that (in NVS):

| Why it goes back | How | What it counts as |
|---|---|---|
| The image itself is at fault: it cannot start, it cannot draw, a check of its own failed | `ew_compat_give_up` (Molt's `rollback_and_reboot`) | A verdict: this version is not taken again |
| It crashes, or the power goes | The bootloader, at the restart | One trial of three: the third in a row counts as a verdict |
| The network or the Hub was not there or would not have it (`trial_windows`, `trial_awake_s`), or the owner chose the old image | node_core, `plat.restart` | One trial of three |

So node_core never gives the verdict: what it knows is about the network and the owner, and both may be different tomorrow. With nothing to go back to, `ew_compat_give_up` returns and the image stays, so that the device can be flashed.
`sys.firmware.status` `rejected` says that the last update went back, for whatever reason. That the same version need not be sent again is another fact (`last_update.rejected` in Molt), and has no field of its own yet.

The owner can decide too: while the new image has not been to the Hub the system layer offers `sys.update.accept` (keep it: `node_trial_accept` marks it valid) and `sys.update.revert` (go back: `node_trial_revert` restarts at once).

**Why it went back is the last line it writes.** Before its planned restart (the evidence rule or the owner's answer) node_core logs `trial: back why=<word> ...` (`NODE_TRIAL_BACK_TAG`); the board layer's trial log keeps it with the rest of the trial boot, and the image that the bootloader goes back to reads it at its first round (`node_trial_back`, which scans the unacknowledged log page by page and takes the last such line). The word is one of two (the design has no third, `docs/design/metalio-trial-unlock.md` in the product): `ap` when the last counted evidence was a join or an IP that did not come (the network was there), `host` for everything else, which includes the owner's own answer when nothing had been counted (the image had not been to the host). The system layer keeps the word in its update record (`sys.update.state` `back`, once per trial log id, so a log that the Hub has not acknowledged yet is not taken twice) until a system app has shown it and calls `back_seen`. A crash or a power loss writes no such line: nothing to say, and nothing is guessed.

## The connection has one owner

Whether the network may be touched now belongs to the platform's radio (on a battery board: the power loop, which opens the radio for a sync window and closes it again). node_core asks once at the start of every round (`plat.net_gate`) and follows the answer:

| The platform says | node_core does |
|---|---|
| 0 (the radio is off on purpose) | Nothing: no round, no connection attempt, no failure counted (`failures`, `woke.fail_log`, the trial image's failed rounds), no back-off, no picture. The caller asks again. A round of this kind does not exist; it is not a failed one |
| 1 | Runs the round. From here on a failure is a real one: the radio was on and the round tried |

The platform wakes node_core when the radio comes up (`wired_wait` answers 1), so the round starts at once and not after the rest of node_core's own waiting time. node_core's own retry timer (`standby_checkin_s`, backed off by `backoff_*`) is still there for a radio that stays on (the device in use): it can start a round only through the gate. Before this there was a second owner (node_core retried by itself every 30 s whether the radio was on or not): a device that slept two hours with the radio off came back with dozens of "could not connect" that nothing had tried, and a good trial image was sent back for them. `tests/test_node_gate.py` pins it.

## Borrowing capabilities from the Hub

An app on the device may use capabilities of other nodes and of the Hub ([apps that use the Hub](https://github.com/edgeweave-labs/edgeweave/blob/main/docs/design/metalio-remote.md)). The layers split it like this:

| Layer | Does | Does not |
|---|---|---|
| **node_core** | Encodes the `RpcRequest` (with the app's identity) and `SUBSCRIBE`, keeps the table of calls waiting for an answer (`NODE_REMOTE_PENDING`), hands answers and data points to the platform (`remote_done`, `remote_data`), reports when the session is usable (`hub_link`) | Know which app, which permission, why; bind; keep any buffer of its own for it |
| **System layer** (`firmware/ew_system/remote.c`) | Asks the Hub to bind (`hub.bind`), queues the app's calls and subscriptions for node_core, delivers answers on the ui task, offline and found | Run a binding rule of its own; format anything for the wire |
| **Board layer** | Wires the four hooks to the system layer (`system_main.cpp`) | Anything else; the Wi-Fi and the socket stay where they were |
| **Hub** | The rule of binding and the per-app permission check (`hub/binding.py`, `hub/devbind.py`) | |

The wire format is not changed here: `RpcRequest` gains one optional field in `contract/capabilities.toml`, and BorrowLink's `SUBSCRIBE` is used as it is.

## Borrowing the host's network

A device with no network of its own sends its `net.http` requests through the host over BorrowLink's HTTP profile (PROTOCOL.md section 9) and the host makes them. The layers split it like this:

| Layer | Does | Does not |
|---|---|---|
| **BorrowLink** (`deps/borrowlink`) | The HTTP profile's codec and streaming receive parser (`bl_http_rx`, either direction), the driver's `on_data` hook for non-Message profiles, `bl_http_client` (send a request, read a response, limits checked before anything is buffered), the golden vectors | Know who may borrow, the Hub, apps or permissions; authenticate (PROTOCOL.md 5.1: on GATT the bond does) |
| **GATT carriage** (`firmware/idf/common/ew_ble_gatt`, ESP-IDF only) | The NimBLE GATT server of PROTOCOL.md section 6: bonding, one value one frame, the stream binding's records on top, advertising on request | Run a session, know a board (the board gives `ew_ble_cfg`), touch OTA. It is not in BorrowLink because it is ESP-IDF code and the library's core stays free of platform headers |
| **System layer** (`firmware/ew_system`) | `net_route.c`: the order Wi-Fi, 4G, borrowed, in one pure function used for what `net.status` reports and for where a request goes; `borrow_net.c`: one request as one to three HTTP sessions over a link the platform gives (`ew_borrow_link`), the proof of [borrow-http-auth.md](../reference/borrow-http-auth.md), the answer in the same `ew_http_resp` and the same error codes as the Wi-Fi route; the status bar's picture | Open a radio, own the link, know a board |
| **Board layer** | The link: bring the GATT link up when a request or a sync window needs it, hand it to the one session that owns it (node_core's or a borrowed request's, never both), and the device's name, node_id and key | Format or sign anything, decide the order of the networks |
| **Hub** (the platform) | The HTTP executor behind the LAN listener: verify the proof, check the node's policy and the app's permission, apply the same ceilings as the Wi-Fi route, make the request, answer | Put HTTP semantics into the BLE bridge, which only moves bytes |

The wire format is not changed: the proof is carried in a standard `Proxy-Authorization` header of the request and the challenge in the `407` answer, so BorrowLink needs no extension.

## Where does a new feature go

Ask in this order.

1. Do its algorithm, state and ESP-IDF calls make sense in another project too? **Yes: it goes into Molt** (device side).
2. Is it a generic transport or codec ability (needed whatever protocol runs on top)? **Yes: it goes into BorrowLink** (upstream repository, `docs/PROTOCOL.md`, golden vectors).
3. Are its names, fields, sequence numbers, version comparison and "which board needs what" meaningful only for EdgeWeave? **Yes: it stays here.** The contract goes into
   `contract/capabilities.toml`, the protocol surface into node_core, the host-side semantics into `hub/`. When node_core needs the generic part it only gets one more hook in
   `node_platform`, typed with node_core's own types and not with an external library's.
4. The glue layer gets one line that maps the hook to the Molt API. The board layer does not change.

## An example: the remote log

The ring buffer, sequence numbers, overflow, colour-code stripping and the `esp_log_set_vprintf` hook are in Molt. The RPC encoding of `sys.log.tail` is in node_core. The cursor and
`weave device log` are in the Hub and the CLI. The `log_tail` hook calling `remote_log::read` is in the glue layer. A board only calls `ew_compat_init()` first thing in `app_main`; it does not start NVS itself (`ew_compat_init` does, because the boot report reads it).
The ring buffer is kept in RTC memory that survives reboots and deep sleep (`remote_log::install_persistent`, with the memory declared by the glue layer), so the tail of the previous
boot can be read after a restart; the boot separator line carries the boot count and the reason. The reason and count of a boot reach `node.sleep`'s `woke` data point through the `boot_info` hook
(optional fields `reset` and `boot`).

OTA works the same way: writing slots and verifying are all in Molt's `ota::Session` and `ota::PushUpdate`; chunk size and resume are in the Hub; the glue layer forwards; boards differ only in `partitions.csv`.
Uploading a large image over BLE did not need a BorrowLink change: how large a chunk is is a decision of the semantic layer (it follows the peer's `max_rx` from HELLO), and splitting
a frame is BorrowLink's session business anyway.

## How the rules are enforced

`tests/test_firmware_layers.py` pins the rules with source guards: board and glue layers must not contain `esp_ota_*`; the sources of Molt and BorrowLink must not mention EdgeWeave,
node_core, the Hub or capability names; node_core must not mention Molt; and this document must exist with its rules. A failing guard means something was put in the wrong layer, not that the guard is too strict.
Known historical exceptions: BorrowLink's `docs/`, `examples/` and `tests/interop` do mention EdgeWeave (they are demonstrations and interoperability tests, not the library itself), so the guard only scans the
library's own sources (`include/`, `src/`, `profiles/`, `adapters/`).

## The system layer: what is generic and what is one device's

`firmware/ew_system` is the portable system layer above node_core (app host, foreground switching, key routing, providers, chrome, the lock state machine, the power policy as a pure function, the gestures).
It is split in two, and `firmware/ew_system/BOUNDARY.toml` lists every file as `sdk` (generic, goes to the `edgeweave-sdk` repository) or `metalio` (one device's, goes to the downstream repository).

- **The SDK files carry no fact about a device.** Everything that differs between devices is one const `ew_shell` (`ew_shell.h`): the physical keys (how many, the role table, which key is the system's HOME and the assistant, the soft key keys and where their labels sit, the rescue key and its seconds),
  the lock screen layout (clock block, slider), the numbers of the power policy (`ew_power_profile`: standby, sync, deep sleep, battery, CPU frequency) and the default device title.
  The board layer prepares it and hands it over in `ew_sysplat.shell` (`ew_system_new` refuses to start without one). The mechanisms only read it; they have no key names, no panel coordinates and no battery numbers of their own.
- **The device side holds the shell and what is drawn at its factory key positions**: `firmware/ew_system/metalio/` (`metalio_shell.[ch]` with the key names and the numbers, `shutdown_screen.[ch]`), compiled by the board's own `main` component, never by the shared `ew_system_idf` component. The board layer (`firmware/idf/metalio`), the system apps (`firmware/sysapps`) and the device tests go with it.
- **Enforcement.** `tests/test_sdk_boundary.py` checks that `BOUNDARY.toml` lists every file under `firmware/ew_system` exactly once and that every listed path exists, and scans every `sdk` file for the device's name, its key and slider constants, factory markers and panel geometry used as layout; a failure means a fact was put on the wrong side.
  `tests/test_ew_shell.py` drives the mechanisms with a shell that is not the shipped one, so a number left behind in a mechanism shows up as a wrong answer.

## Capabilities the board declares decide what is compiled

The system layer does not compile every provider for every board: a board that declares a capability in its profile gets the provider for it, a board that does not gets nothing of it (no code, no method table entry, no string). The rule, the files and the test are in
[capability-gating.md](capability-gating.md). The first users are `sys.overlay`, `sys.inspect` and `sys.capture` (`overlay.c`, `inspect.c`, `capture.c`).

`sys.overlay` runs a second app in its own Lua state next to the paused foreground app. It does not copy the app host: the fields of one running app (`EW_SESSION_FIELDS` in `ew_sys_priv.h`) are the overlay's while it is open and the foreground app's block is parked, and the code that
composes, inspects or captures puts the foreground block back for a moment. What stays the system's and is never copied: the input queue, notices, widgets, the app catalogue, settings. Which app owns the side key, its long press mode, the key that closes an overlay and the overlay's heap and element
limits are shell data (`ew_keys.assistant_app`, `assistant_long_mode`, `overlay_close_pkey`, `ew_shell.overlay`); no system-layer file names an app.

Big data (a picture of the screen, a recording from `audio.mic`) is a **blob**: it lives in PSRAM (`blob.c`) and the app holds a handle. The upload to the Hub and the rest of the rules are in [blob.md](blob.md).
A permission question raised by an overlay asks every class the app's needs will use at once (`perm.c`), and the answer brings back the app that was under the overlay and opens the overlay again (`overlay.c`).
