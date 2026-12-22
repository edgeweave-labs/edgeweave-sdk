# The capability contract

Every device, every host service and every app in EdgeWeave talks about the same small set of things: a screen that can draw a scene, a
button that reports presses, a sensor that publishes a number, a host that can render text. The **capability contract** is the one file that
defines them all: [`contract/capabilities.toml`](../contract/capabilities.toml).

Together with the device-side runtime (`runtime/`, `firmware/node_core`) the contract forms the **EdgeWeave SDK**: it is what a firmware
author, an app author and the Hub all agree on. For how the pieces fit together at run time (devices, Hub, capability pool, apps) read
[the architecture overview](https://github.com/edgeweave-labs/edgeweave/blob/main/docs/architecture.md); this page is about the contract file itself: how to read it, how it turns into code, and how to
extend it.

## One file, everything else generated

`contract/capabilities.toml` is the only definition of capability kinds, methods, data points, types, enumerations and reserved topics.
No other program copies a number out of it; they all read the files that `contract/gen.py` produces:

```
make gen          # runs: python3 contract/gen.py
```

| Generated file | Contents | Read by |
| --- | --- | --- |
| `build/gen/contract_defs.py` | The whole contract as one Python dictionary (`CONTRACT`) | Hub, simulated devices, the app runner, the type checker (`contract/__init__.py`), the board and system-app generators |
| `build/gen/weave_contract.h` | `WEAVE_CONTRACT_VERSION`, one `WEAVE_TOPIC_*` constant per reserved topic, one enum per `[enums]` entry (`WEAVE_ELEM_*`, `WEAVE_TIER_*`, ...) with `*_NAMES` string tables | The scene renderer, the device-side node core, firmware |
| `build/gen/api.md` | The Lua API of every capability, as the app author sees it: types, permissions, `.spec` fields, `obj:method(args)` signatures, data points | Humans and coding agents writing apps ([write an app](https://github.com/edgeweave-labs/edgeweave/blob/main/docs/guides/write-an-app.md)) |

The output is deterministic (same input, byte-identical files) and the build regenerates it whenever `capabilities.toml`, `gen.py` or
`types.py` change. `weave doctor` reports a stale `build/gen/`. Never edit a generated file; change the contract and regenerate.

Two things are derived from the contract at build time rather than by `gen.py` itself:

- **Per-board C headers** (`build/gen/board_*.h`): `firmware/tools/gen_board.py` reads a board profile (`boards/*.toml`), checks each
  capability's `spec` against the contract, and encodes it as CBOR. Data-point names and their order come from the contract, so the Hub, the
  simulator and the firmware assign the same topics.
- **The system-app table** (`build/gen/sysapps_table.c`): `tools/embed_sysapps.py` (platform; it reads the apps) and `runtime/embed_apps.py` (SDK; the embedding format) embed the device's system apps together with a catalogue of
  each capability's data-point names and method argument names, in contract order.

Payloads on the wire are CBOR. The encoder/decoder is a small hand-written subset (RFC 8949: integers, bytes, text, arrays, maps, booleans,
null, floats; no tags, no indefinite lengths) in `contract/cbor.py` (Python) and `firmware/node_core/node_cbor.c` (C). It is not generated;
what the contract fixes is *which* value of *which* type goes where, and `contract/types.py` (class `Checker`) validates a decoded value against
that.

## Structure of the file

The file has these parts, in this order.

| Part | What it defines |
| --- | --- |
| `contract_version` | An integer. See [Versioning](#versioning). |
| `[topics]` | The reserved 16-bit topic numbers of the Message profile (see [Topics](#topics)). |
| `[permissions]` | The permission classes (seven: `read`, `control`, `capture`, `network`, `overlay`, `mic`, `camera`). |
| `[enums]` | Named lists of strings (`ElementKind`, `Tier`, `ButtonEvent`, `WakeReason`, ...). |
| `[colors]` | Named colours with their RGB value in screenshots and the simulator. Devices only know the *names*. |
| `[types.<Name>]` | Structures: field name to type. |
| `[capability."<kind>"]` | One capability kind: summary, permission, `spec`, `methods`, `data`. |

### Type syntax

| Written as | Meaning |
| --- | --- |
| `bool`, `int`, `float`, `text`, `bytes` | Scalars. `float` accepts an integer; `bool` is never an integer. |
| `any` | Any CBOR value. |
| `list<T>`, `map<T>` | Arrays and maps; map keys are always `text`. |
| `Color` | One of the names in `[colors]` (a palette is a subset of them). |
| `ElementKind`, `Tier`, ... | A name in `[enums]`: the value must be one of the strings. |
| `Scene`, `HostAction`, ... | A structure from `[types.*]`. Structures are strict: a field that is not defined is an error. |
| `T?` | Optional. Only on structure fields, `spec` fields, and `args`/`result` fields; not inside `list<>` or `map<>`. |

`gen.py` refuses to generate when a type refers to a name that does not exist, a capability uses a permission outside the classes of `[permissions]`, or
the reserved topics overlap (`make gen` fails with the list of problems).

Lua apps cannot tell `text` from `bytes`, integers from floats or an empty list from an empty map, so the checker the app runner uses is
*lenient* in exactly those four places and strict everywhere else. Hub, devices and providers use the strict checker.

### A capability kind

A kind is named `<family>.<name>` and has up to four parts:

```toml
[capability."audio.tone"]
permission = "control"                       # one of the classes in [permissions]
  [capability."audio.tone".methods.play]     # a method: someone calls it, there is a reply
  args   = { hz = "int", ms = "int" }
  result = { ok = "bool" }
```

| Part | Meaning |
| --- | --- |
| `summary`, `label` | Free text. `summary` appears in `api.md`; `label` (used by plugins) is the name shown in the workbench and in install plans. |
| `permission` | The permission class every call and every subscription of this kind is checked against. |
| `spec` | Fixed facts a node states in its capability announcement: `width`, `palette`, `max_elements`, ... Apps read them from `obj.spec` and use them to choose a layout; they never hard-code a board. A `spec` field may be optional (`int?`): a node that does not declare it simply does not have the feature. |
| `limits` | The least and the most of a `spec` field (`width = [1, 4096]`; for a list, of its entries; `pixels` is width × height). The board profile check and the Hub ask them (`Checker.limits`): a capability outside its limits is refused, the other ones of the device are not. Narrowing a limit can refuse a device that is out there, so look at every known board first. |
| `methods` | Calls: `args` in, `result` out. The order of `args` is the positional order in the Lua call. |
| `data` | Data points: the node publishes them on its own; each has a `type` and an optional `unit`. Apps subscribe with `obj:on("name", fn)`. |

**Order is part of the contract.** Data points get their topic numbers in the order the contract lists them (starting at `0x0100`, counting
across all capabilities a node declares); method arguments are positional in file order; the C enums are numbered by position in the list.
Append new things at the end; never reorder or remove.

A second pattern that is worth knowing: a method argument called `next_wake_seconds` (optional) tells a sleeping device when the caller
expects to come back, on any capability. See [Devices that sleep](https://github.com/edgeweave-labs/edgeweave/blob/main/docs/reference/sleep-cycle.md).

### Topics

BorrowLink's Message profile addresses every message with a 16-bit topic. The contract reserves the low range for the capability pool's own
traffic and leaves everything from `data_first` upward to the data points that nodes declare.

| Topic | Name | Use |
| --- | --- | --- |
| `0x0001` | `manifest` | A node's capability announcement. Queue policy `LATEST`. |
| `0x0002` | `rpc_request` | A method call. The Hub routes it and fills in the verified sender. |
| `0x0003` | `rpc_reply` | The answer. |
| `0x0004` | `directory` | The Hub publishes the whole capability pool whenever it changes (`LATEST`, so a new subscriber gets it at once). |
| `0x0005` | `auth` | Challenge-response handshake; only accepted right after a session starts, before the announcement. See [auth](https://github.com/edgeweave-labs/edgeweave/blob/main/docs/reference/auth.md). |
| `0x0100` | `data_first` | First data-point topic. Each node numbers its data points from here, in contract order. |

The payload types of the reserved topics (`Manifest`, `CapDecl`, `RpcRequest`, `RpcReply`, `Directory`, `DirNode`, `AuthHello`,
`AuthChallenge`, `AuthResponse`) are ordinary `[types.*]` entries at the end of the file.

### Permissions

Only the classes of `[permissions]` exist; each is either *automatic* or *ask first* (a Hub-wide policy, checked on every call and every subscription, for
the platform's capabilities and for a plugin's alike).

| Class | Covers |
| --- | --- |
| `read` | Reading data: sensors, buttons, the host's status |
| `control` | Controlling outputs: screens, LEDs, the speaker, actions on the host |
| `capture` | Microphone and camera |
| `network` | Borrowing a network connection |
| `overlay` | Drawing over the foreground app and looking at what is on the screen (`sys.overlay`, `sys.inspect`, `sys.capture`; device-local kinds) |
| `mic` | Recording sound (`audio.mic`, a device-local kind; `capture` stays the class of the existing microphone-and-camera wording) |
| `speaker` | Playing sound that the app holds as a blob (`audio.speaker`, a device-local kind; `audio.tone`'s short beeps stay under `control`) |
| `camera` | Taking a picture with a camera on the board (`camera.still`, a device-local kind) |

## Versioning

`contract_version` is one integer that only goes up. A plugin declares `requires_contract` as the **lowest** version it works with (`>=`): the platform
loads it when its own version is the same or higher and refuses it only when its own is lower (see
[Write a plugin](https://github.com/edgeweave-labs/edgeweave/blob/main/docs/guides/write-a-plugin.md)). The version rises when something that worked before could stop
working, and when a device may start to send something an older Hub's strict checker would refuse (see the evolution rule below): a Hub that is older than
a device then tolerates the new fields (`Manifest.contract_version` tells it), and plugins are not locked out by the rise.

| Change | Bump? |
| --- | --- |
| A new capability kind, type or enum | No: nodes that do not declare it are unaffected |
| A new method or data point on an existing kind | No: apps that do not use it are unaffected |
| A new **optional** field (`T?`) on something an app or the Hub sends (`args`, a Hub method's `result`), or a new enum value that only new senders produce | No: an old app that does not send it gets the old behaviour |
| A new **optional** field on something a **device** sends (the manifest, a `spec`, a data point such as `woke`) | Yes: bump, so that an older Hub tolerates the field (evolution rule) instead of refusing the device; a device that omits it still passes everywhere |
| Making an optional field required, changing a type, renaming or removing anything, reordering, changing what an existing value means | Yes |

Old firmware keeps working because of the first three rows: when a field is optional, *omitted* has to mean *the old behaviour*. Say so in
the field's comment. Examples already in the file: `display.scene.spec.emissive` (omitted: the screen is reflective), `ghost_hard`
(omitted or `0`: no partial refresh), `node.sleep.woke.reset` and `boot` (omitted: the firmware does not report them),
`hub.deploy.*.lang` (omitted: English), `hub.deploy.stop.nodes` (omitted: stop on every device).

### Evolution rule

An open platform meets devices and Hubs of different ages: a firmware that adds an optional field must not need every Hub to be updated first, and a mistake in a
message must still be caught. The reader (the Hub's checker, in `contract/types.py`) therefore follows one rule, called the *evolution rule*:

| What the checker sees | Result |
| --- | --- |
| A **known** field: wrong type, wrong enum value, missing required field | Rejected, always (strict) |
| An **unknown** field, and the sender declared a `contract_version` **newer** than the Hub's | Accepted; the field is ignored (not in the result); logged once per node and kind of field (`edgeweave.contract`, level INFO); not a failure |
| An unknown field, and the sender declared the **same or an older** version, or declared nothing | Rejected, as before: it is a mistake |
| No peer given (`contract.checker()`: app tests, CI, tools, anything that is not "a node sent this") | Fully strict |

How a peer declares its version: the node's **Manifest** has an optional `contract_version` (integer). Firmware sends the `WEAVE_CONTRACT_VERSION` it was built with
(from `build/gen/weave_contract.h`); a node of version 0 omits the field, so nothing changes on the wire until the first bump. The Hub reads it from the raw manifest
before checking (`contract.declared_version(raw)`), then checks everything that node sends with `contract.checker(peer=<node name>, peer_version=<declared>)`
(or `checker.for_peer(name, version)`).

What this means for a change: a new optional field on something a device sends (the Manifest, a `spec`, a data point such as `woke`) is announced by **bumping `contract_version`**
in the same change, so that an older Hub that has this rule tolerates it. The firmware does not have to know the Hub's version (the complexity stays on the Hub, not on the device
that is hardest to update). Hubs that predate this rule still need updating first, as before. The unknown field is only ignored; the runtime meets an unknown *method* the same way
(it answers "not supported", it never crashes).

Versions so far: **0** (everything before 2026-11-25), **1** (`woke.power.lat_why`, the classes of the panel refreshes of each kind of interaction; the first optional field a device sends since the rule exists), **2** (`sys.firmware.begin`'s result gets the optional `defer`, why the device does not take the pushed update now; a device sends it to the Hub). **3** (`woke.fail_log`, the reasons of the last rounds that did not connect, with the enum `FailCode`), **4** (`FailEntry.step` with the enum `FailStep` and `FailEntry.raw`: how far the round got and the raw code of the reason; `woke.power.syncs_ok` and `woke.power.ip` with the type `IpEntry`: how many sync windows reached the Hub and how long the IP took in the last few; `Manifest.ble`: the Bluetooth address the device advertises with, `AA:BB:CC:DD:EE:FF`, so that the host's Bluetooth bridge finds it without a hand-registered address, sent only by a platform whose address is fixed (`node_platform.ble_addr`); all optional), **5** (`Manifest.sdk_version`: which SDK this firmware was built against, the SDK git short hash `gen_board` reads at build time, `unknown` when unreadable; recorded by the Hub, never gated on — capabilities still come from the announced caps; optional). A new `error` prefix (`ota_cancelled:`, the owner cancelled on the device) is no field and needs no bump: an older Hub treats it as any failed chunk.

Strictness is unchanged for known fields and for app and CI checks. It was only ever there to catch mistakes: authentication is the HMAC layer's job.

## Capability kinds today

"Provider" is what typically answers the calls. Devices declare their capabilities in a board profile
([board profiles](reference/board-profile.md)); host services are the capabilities of the machine that runs the Hub
(`boards/host-services.toml`).

| Kind | What it is | Typical provider | Permission |
| --- | --- | --- | --- |
| `display.scene` | A screen: draw a declarative scene (`show`), read the framebuffer back (`snapshot`) | Device, simulated device | `control` |
| `display.backlight` | Brightness, screen on/off, idle timeout, wake for urgent notices | Device with a lit screen | `control` |
| `input.button` | A physical button (`down`, `up`, `click`, `long`) | Device | `read` |
| `input.touch` | Touch events and touch-axis calibration | Device | `read` |
| `sense.temperature`, `sense.humidity`, `sense.battery` | A published reading (battery also reports raw millivolts) | Device | `read` |
| `actuator.led` | Set an LED colour | Device | `control` |
| `audio.tone` | Play a tone | Device | `control` |
| `audio.mic` | Record with the microphone into a blob (`start`, `stop` returns the blob handle, `cancel` drops a recording that was not taken, `discard` gives a blob back, `read` streams chunks on lite nodes); `level` and `ended` data points | Device: its system layer (blobs; not announced to the Hub), or streaming on a node that has the streaming driver (announced) | `mic` |
| `audio.speaker` | Play a blob the app holds (`play`, streaming `chunk` on lite nodes, `stop`, `set_volume`); `ended` data point | Device, like `audio.mic` | `speaker` |
| `camera.still` | Take one still picture (`take` starts a shot, `done` tells it, `get` returns the JPEG blob, `cancel`, `discard` gives a blob back) | Device system layer only (not announced to the Hub) | `camera` |
| `node.sleep` | "Come back in N seconds" hints, the `woke` data point, `hold` for debugging | Device that sleeps, simulated sleepy device | `control` |
| `sys.clock` | Current date and time with its source (RTC, SNTP, host), and the `minute` event | Device, host services | `read` |
| `sys.firmware` | Running firmware version, over-the-air write, restart, rescue, and the evidence of the last crash (`last_crash` reads it without clearing, `ack_crash` clears it once the Hub has saved it; a board that keeps no crash record does not declare the two methods; likewise `trial_log` / `ack_trial_log` for the log of a trial boot that never became valid: the new image's own log, kept in flash while it is on trial, read the same way and cleared only after the Hub has saved it) | Device | `control` |
| `sys.log` | Ring buffer of the device's log, readable after a reboot | Device | `read` |
| `sys.settings` | The device's settings (the Settings app): system settings for the whole machine and per-app settings (read, write, reset to defaults, per-app permission choices, pin to home, remove, roll back), `info`, `clear_afterimage` | Device system layer only (not announced to the Hub) | `control` |
| `sys.overlay` | Draw over the foreground app (`open`, `show`, `close`); `touch`, `key` and `closed` data points; the foreground app stays loaded but paused underneath | Device system layer only (not announced to the Hub) | `overlay` |
| `sys.inspect` | What is at a point of the screen (`at`): reads the last scene of the foreground app, plus its optional `page` name | Device system layer only (not announced to the Hub) | `overlay` |
| `sys.capture` | The foreground scene as a 1-bit bitmap blob (`screen`; the system chrome is part of it, the overlay is not; `discard` gives a blob back) | Device system layer only (not announced to the Hub) | `overlay` |
| `sys.debug` | Device debug mode: `status` (on/off, on power, battery minutes left, who opened it from where and when), `enable`/`disable` with a battery-minute budget, `log`/`ack_log` paging the flash debug log (acked only after the Hub has saved it) | Device (declared to the Hub, unlike the local kinds around it) | `control` |
| `raster.text` | Render any text (including CJK) to a 1-bit mask | Host services; the device's system layer | `read` |
| `photo.library` | The next photo from a folder or a web source, converted for a given screen | Host services | `read` |
| `host.status` | CPU, memory, power, temperature, Hub uptime of the host | Host services | `read` |
| `host.actions` | A catalogue of actions an app can offer as keys, defined in a host config file ([host actions](https://github.com/edgeweave-labs/edgeweave/blob/main/docs/reference/host-actions.md)) | Host services | `control` |
| `ha.entity` | Read Home Assistant entities, subscribe to changes, daily forecast | Host services | `read` |
| `ha.control` | Call Home Assistant services on an allow-listed set of entities | Host services | `control` |
| `ai.llm` | A language-model completion | Declared, no provider ships yet | `network` |
| `sys.apps`, `sys.status`, `sys.notify`, `ui.widget`, `sys.softkeys`, `ui.chrome`, `sys.app`, `net.status`, `haptic.pulse` | The device's own system layer: app list and launcher, device facts, notification centre, home-screen widgets, an app's own labels for the two grey cover keys, the status bar and title row with the app's usable rectangle, app lifecycle and keep-awake, network state, the vibration motor (boards that have one) | Device system layer only (not announced to the Hub; widgets can also be published from a Hub app through the device) | `control`, `read`, `read`, `control`, `control`, `control`, `control`, `read`, `control` |
| `sense.motion` | One reading of the accelerometer's three axes in milli-g (`read`; boards whose chip answered at boot; no streaming, no background sampling; reading asks for no permission) | Device system layer only (not announced to the Hub) |
| `net.http` | App HTTP requests, queued and sent in the system's sync windows (the radio is never controlled by an app); permission `net` is asked per app | Device system layer (a Wi-Fi, later 4G and borrowed-link provider) | `network` |
| `net.wifi` | Choose a Wi-Fi network on the device: `scan` (nearby networks, merged by name, strongest first), `saved` (the known networks, names and last success only), `join` (a name and a password; the result is `joined`, `wrong_password`, `not_found`, `timeout`, `busy` or `failed`), `forget`. The list of known networks (at most 8, with the passwords) has one owner, the board's platform layer; a password goes in through `join` and never comes out of any method, log or telemetry | Device system layer, **system apps only** (anyone else gets `denied`); a platform without Wi-Fi does not announce it | `control` |
| `net.cellular` | 4G module settings (now only roaming: `set_roaming`); the current state, carrier and roaming status are read from `net.status` | Device system layer, **system apps only** (anyone else gets `denied`); a platform without a 4G module does not announce it | `control` |
| `sim.control` | Inject button presses, touches and sensor values; `engine` says what draws the pictures (`scene`: the platform, `firmware`: the board's own firmware in an emulator), `frame` that a picture changed by itself | Simulated devices only | `control` |
| `sys.update` | Firmware update progress and result on this device (downloading, checking, rebooting, failed, confirming, done: confirming = the new image runs but the bootloader has not been told it is good yet), cancelling while it downloads, and the one acknowledgement; the update screens read it | The device's system layer (not announced to the Hub) | `control` |
| `sys.install` | Install, update, roll back and remove apps on the device itself (SD card or internal storage): `begin`, `chunk`, `commit` take a package, `remove`, `rollback`, `status`, `list` ([apps on the device](https://github.com/edgeweave-labs/edgeweave/blob/main/docs/design/metalio-apps.md)); not firmware OTA | The device (declared to the Hub; the Hub's installer calls it) | `control` |
| `hub.control`, `hub.deploy`, `hub.devices` | The Hub's own management interface (trace, apps, install and roll back, my devices) | The Hub; not in the pool, apps cannot `need` them | `control` |
| `hub.apps` | The apps that live on devices: catalogue, install, roll back, remove | The Hub; not in the pool, but the Hub lends it: an app on a device can `need` it and is bound to it ([apps that use the Hub](https://github.com/edgeweave-labs/edgeweave/blob/main/docs/design/metalio-remote.md)) | `control` |
| `hub.firmware` | The firmware update the Hub offers this device: `offer` (is there a newer version, and where the Hub stands), `update` (now) | The Hub; not in the pool, but the Hub lends it like `hub.apps`: the update screens on a device `need` it | `control` |
| `hub.bind` | A device's system layer binds an app's needs (`bind`) and ends it (`release`); the Hub's one rule of binding, the node's own providers first | The Hub; for the device's system layer, apps cannot `need` it | `read` |
| `hub.blob` | A device's system layer sends a blob (a picture of its screen, a recording) in chunks: `begin`, `chunk`, `commit`, `abort`; the Hub holds it for that node until a forwarded call that names its handle takes it ([blob.md](design/blob.md)) | The Hub; for the device's system layer, apps cannot `need` it | `read` |

The generated [`build/gen/api.md`](#one-file-everything-else-generated) has the exact `spec` fields, methods and types of each kind.

## Extending the contract

### A plugin adds kinds without touching this file

A plugin ships its own `contract.toml` with the same syntax: types, enums and `[capability."<id>.<name>"]` entries. The platform merges it
into the contract when the plugin loads (`contract.load()`), so Hub, simulator, type checker and app runner see the new kinds like built-in
ones. A plugin cannot change topics, permission classes or colours, cannot override a name the platform defines, and must prefix every kind
with its plugin id. The full rules, the provider API and a worked layout are in [Write a plugin](https://github.com/edgeweave-labs/edgeweave/blob/main/docs/guides/write-a-plugin.md).

### Adding a capability to the platform

Do the steps in this order; each one has a test that fails when the next is missing.

1. **Contract entry.** Add the kind (or the method, data point or optional field) to `contract/capabilities.toml`. Choose the permission
   class by what a call can do, not by how harmless it looks. Keep a new field optional when old nodes or apps exist, and document what
   *omitted* means. Append; do not reorder. Illustration (not a real kind):

   ```toml
   [capability."sense.pressure"]
   permission = "read"
     [capability."sense.pressure".data.value]
     type = "float"
     unit = "hPa"
   ```
2. **Regenerate.** `make gen`. This verifies every type reference and the permission class, and refreshes `build/gen/`. Read the new section of
   `build/gen/api.md`: that is exactly what an app author will see.
3. **Validation rules.** The checker only knows types. Rules about *meaning* belong to the code that owns the capability: for `display.scene`
   that is the scene validator in `scene/weave_scene.c`, which the Hub's simulator and the firmware share; for others, the provider. Reject
   whole requests that break a rule rather than clamping, and return a machine-readable error code.
4. **Provider.** Implement it for the stand-in device of the platform's tests (`tests/fake_device/`, a `Provider` class registered for the kind) so that every app and test can run
   without hardware; add it to the board profile of the devices or host services that offer it. On a device, implement it in
   `firmware/node_core` or the board's firmware and list the methods in `firmware/tools/gen_board.py` (`FW_METHODS`).
5. **Tests.** Cover the contract entry (`tests/test_contract.py` shows the style), the validation rules, the provider, and an app that uses
   the capability.
6. **Regenerate and rebuild.** `make` rebuilds everything that depends on the generated files; run the test suite.

See also: [architecture overview](https://github.com/edgeweave-labs/edgeweave/blob/main/docs/architecture.md), [host actions](https://github.com/edgeweave-labs/edgeweave/blob/main/docs/reference/host-actions.md), [Devices that sleep](https://github.com/edgeweave-labs/edgeweave/blob/main/docs/reference/sleep-cycle.md),
[Add a device](https://github.com/edgeweave-labs/edgeweave/blob/main/docs/guides/add-a-device.md), [glossary](https://github.com/edgeweave-labs/edgeweave/blob/main/docs/reference/glossary.md).
