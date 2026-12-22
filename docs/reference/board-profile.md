# Board profile (model) format

A **model** describes one kind of board: its screen, buttons, sensors, pins and the capabilities it offers. One model is one TOML file,
`<id>.toml`. The platform ships the models of its simulated and host boards in `boards/`; a real board's model is the `board.toml` of its **board pack** (a repository of its own, found through the platform's `boards` setting; the model library shows it as "Board pack: <name>"); yours live in the folder of the `boards_dir` setting
(default `~/.local/share/edgeweave/boards/`, see [configuration.md](https://github.com/edgeweave-labs/edgeweave/blob/main/docs/reference/configuration.md)). In the UI and in the glossary this is a
**model**; in code and in this document it is a **board profile**.

Why TOML: it matches `app.toml` and `plugin.toml`, it allows comments (sources and open questions can sit right next to the value), and it
is hard to get wrong by hand or by an AI (JSON has no comments, YAML indentation breaks).

The machine-readable form is [`contract/board-profile.schema.json`](../../contract/board-profile.schema.json). `weave board validate <file>`,
`weave board import` and the workbench's import all use it through `contract/boardprofile.py` (standard library only, no extra package), so
what this page says and what is checked cannot drift: a test loads every shipped model through it.

```
bin/weave board validate my-board.toml     # exit code 0 = valid, 1 = problems (each one with the field path and a plain sentence)
```

## Fields

Top level. A key the table does not list is an error (typo protection), except keys that start with `x_` (your own notes and tools; the
platform ignores them).

| field | type | required | meaning | used by |
| --- | --- | --- | --- | --- |
| `id` | text, `^[a-z0-9][a-z0-9._-]*$`, up to 64 | yes | The model id. It is also the file name (`<id>.toml`) and what `weave sim`, `weave device build` and the workbench call the model. | everything |
| `name` | text, 1–80 | yes | Name shown to people. | workbench, `weave board list` |
| `chip` | text, `^[a-z0-9_-]+$` | yes | Chip family: `esp32s3`, `esp32c6`, ... `host` marks a service node that runs on the computer (it is started with the simulated devices and used as a stand-in for capabilities), `none` a made-up simulated board. | pre-install simulation check, workbench field, firmware builds |
| `flash_mb`, `psram_mb` | integer 0–4096 | no | Memory sizes in MB (0 when not applicable). A generated build takes the flash size, the partition table and the support level of the board from them ([board-support.md](../design/board-support.md)). | `firmware/tools/board_build.py`, the system layer |
| `source` | text | no | Free text: where the data comes from (document, revision). The structured form is `[sources]` below; both may exist. | people |
| `revision` | text | no | The hardware revision the data is about, for example `V1.2`. Data of different revisions is never mixed: look the revision up first, then use that revision's documents only. | people, the AI import (later) |
| `homepage` | text, starts with `http://` or `https://` | no | Product or documentation page. | workbench |
| `status` | `"draft"` or `"verified"` | no | See [Status](#status-todo-and-sources). | model library |
| `todo` | list of text | no | Field paths nobody confirmed against the official document. | model library |
| `sources` | table of tables | no | Field path -> where the value comes from. | model library |
| `conflicts` | array of tables | no | `[[conflicts]]`: fields the documents disagree on, with what every document says. The field is also in `todo`. | model library |
| `pins` | table of tables | no | Pins and on-board parts grouped by what they belong to (`[pins.epd]`, `[pins.i2c]`, ...). Values are GPIO numbers (integers; `-1` = not connected), or text for things that are not a plain GPIO (`"TCA9555 P0.3"`); one more level of table is allowed (`[pins.i2c.addr]`). | firmware generation and the tests that compare the firmware headers with this file |
| `i2c_scan` | array of tables | no | `[[i2c_scan]]` with `name`, `sda`, `scl`: I2C pin pairs the firmware scans at boot. | `firmware/tools/gen_board.py` |
| `firmware` | table | no | What the firmware build cannot work out from the chip and the memory sizes: see [`[firmware]`](#firmware). | `firmware/tools/board_build.py` |
| `device` | table | no | What `weave device` needs to build, flash and back up a real board: see [`[device]`](#device). A board without a firmware (a simulated or a host board) has none. | `weave device ...` |
| `capability` | array of tables | yes, 1 to 64 | What the board can do. The numbers of a screen have limits (`[capability."display.scene".limits]` in `contract/capabilities.toml`): each side 1 to 4096, 1,000,000 pixels together, 1 to 256 colours. | simulated devices, deploy checks, workbench |

### `[device]`

The data of one real board that belongs to the board and to nothing else: the platform has no table of boards, it reads this from the board's own profile
(a **board pack** is a repository with a `board.toml`; the platform finds it through its `boards` setting). The reader is `boardprofile.device_info(data)`.
The flash size is not repeated here: it is `flash_mb` above, and `[device]` without a positive `flash_mb` is an error. The chip is `chip`, the board id is `id`.

| field | type | required | meaning |
| --- | --- | --- | --- |
| `key` | text, `^[a-z0-9][a-z0-9_-]{0,23}$` | yes | The short name the commands use: `weave device build <key>`. Unique among the boards of a machine. |
| `mac_prefix` | text, `aa:bb:cc` (lower case) | yes | First three bytes of the chip's MAC address. Flashing and backing up refuse a port whose chip has another prefix, so one board is never overwritten by another one's image. |
| `env` | text, a file name ending in `.env` | no | The file in the secrets folder that a real build of this board reads (Wi-Fi, Hub address, node name and key). Default `edgeweave.env`. One file per board, so an image never carries another board's identity. |
| `usb_by_id` | text | no | A part of the name under `/dev/serial/by-id`, for a USB-serial chip whose name has no MAC (a CH340). Without it the board is recognised by the MAC in that name. |
| `reset_after` | `"hard_reset"`, `"soft_reset"` or `"watchdog_reset"` | no | How esptool restarts the board after flashing. Default `hard_reset`. A chip with its built-in USB that stays in the ROM download mode after a hard reset needs `watchdog_reset`. |
| `rescue` | boolean | no | `true` when the firmware has a factory partition and a rescue image (`weave device build --rescue`, `flash --rescue`, `rescue`). Default `false`. |

```toml
[device]
key        = "e1002"
mac_prefix = "68:9d:d2"
env        = "edgeweave-e1002-1.env"
usb_by_id  = "usb-1a86_USB_Serial"
```

### `[[capability]]`

| field | type | required | meaning |
| --- | --- | --- | --- |
| `id` | text, `^[A-Za-z0-9][A-Za-z0-9_.-]*$` | yes | Unique inside the board. Apps ask for a capability by kind, never by this id. |
| `kind` | text such as `display.scene` | yes | A capability kind of the contract ([`contract/capabilities.toml`](../../contract/capabilities.toml)) or of a loaded plugin. An unknown kind is an error. |
| `spec` | table | depends on the kind | The kind's own fields, written as `[capability.spec]` under the capability. Checked against the contract: an unknown field or a value of the wrong type is an error. For `display.scene` and `input.touch` every non-optional field of the contract is required, because the board file is the only place that says how big the screen is. Other kinds may leave fields out (the simulated device fills in its own defaults). |
| `system_elements` | integer 0–1024 | no | Only for `display.scene`. How many scene elements the node renders **on top of** `spec.max_elements`, for what the device's own system layer adds to the app's scene (the room of an overlay, [capability-gating.md](../design/capability-gating.md)). Apps and the Hub read only `spec.max_elements`; the node's own capacity (`NODE_MAX_ELEMENTS`, the board layer's `node_limits.h`) has to hold both. Default 0. |

A board without a screen has no `display.scene`; its node needs no framebuffer.

Example of a screen:

```toml
[[capability]]
id   = "screen"
kind = "display.scene"
  [capability.spec]
  width = 800
  height = 480
  palette = ["white", "black", "red", "yellow", "green", "blue"]
  font_tiers = ["small", "medium", "large"]
  max_elements = 40
  max_mask_bytes = 48000
  refresh = "slow"            # slow = full-page refresh (e-paper), fast = LCD
  sleepy = false
```

### `[firmware]`

What the SDK's firmware build has to be told, because neither the chip nor the memory sizes say it. Every key has a default, and most boards need no such table. What a chip has is in
[`contract/chips.toml`](../../contract/chips.toml); a value the chip of this board does not have is an error of the profile (`not_on_chip`), as is `psram_mb` on a chip that cannot have PSRAM. A board with a `[device]` table whose
`chip` is not in that file is an error too (`unknown_chip`); a board for the simulator may name any chip.

| field | type | default | meaning |
| --- | --- | --- | --- |
| `links` | list of `"wifi"`, `"ethernet"`, `"ble"` | Wi-Fi when the chip has it, else the chip's first link | How this board reaches the Hub, best first. Only these are compiled. Ethernet needs a PHY on the board, so it is only used when it is listed. |
| `psram` | `"quad"`, `"octal"`, `"hex"` or `"off"` | the one mode of the chip | Which kind of PSRAM `psram_mb` is. Needed on an ESP32-S3, which can have two kinds. `"off"`: it is on the board and the firmware does not use it. |
| `console` | `"usb_serial_jtag"`, `"usb_otg"` or `"uart"` | the built-in USB serial of the chip, else UART 0 | Where the log goes. |
| `apps` | `"one"` | none: the apps of a board without PSRAM run on the Hub | This board runs an app itself, one at a time, in its internal RAM, and stays awake for it ([small-devices.md](../design/small-devices.md)). A chip without the room for it is an error. A board with 2 MB of PSRAM or more has the system layer and needs no such key. |

```toml
[firmware]
links = ["wifi", "ble"]
psram = "octal"
```

`firmware/tools/gen_board.py board.toml <out>/board_<key>.h --build` writes the build files that follow from the profile next to the header (sdkconfig, partition table, capacities, pin macros, CMake facts), and
`firmware/tools/board_build.py check board.toml sdkconfig.defaults` says where a hand-written sdkconfig disagrees with the profile.

## Status, todo and sources

These three fields are optional, and they are how a model says how far it can be trusted.

- **`status`** is `"draft"` or `"verified"`.
  - *draft*: nobody has tried the model on a physical device, or something is still unconfirmed. It works on simulated devices.
  - *verified*: tried on a physical device and nothing is left in `todo`.
  - Rule: **`verified` needs a valid file and an empty (or missing) `todo`.** `weave board validate` reports `status` with a `verified`
    model that still has `todo` entries as an error; `weave board verify <id>` refuses to set it.
  - A file without `status`: the platform's own models and those of plugins count as *verified* (they are maintained together with the code
    and the tests that compare them with the firmware); a model anywhere else (your folder) counts as a *draft*. An explicit `status` always wins.
  - An **import is always saved as a draft** and the line `status = "draft"` is written into the file, even when the imported file says
    `verified`. Only `weave board import --trust-status` keeps `verified`, and only for a file that is valid and has no `todo`.
- **`todo`** lists the fields that are not confirmed: `todo = ["pins.epd.busy", "capability[0].spec.refresh"]`. Paths use dots for tables and
  `[n]` for array entries. A field that is missing because nobody could find it is listed too (a field is never guessed). The model library
  shows them as *to confirm*; they do not block use on simulated devices.
- **`[sources]`** says where each value comes from, one table per field path:

  ```toml
  [sources."pins.epd.busy"]
  doc = "https://files.example.com/board_v1_2_schematic.pdf"
  where = "page 7, net SCREEN_BUSY#"
  confidence = "official"
  ```

  | key | meaning |
  | --- | --- |
  | `doc` (required) | A URL, or a file name with its version. |
  | `where` | Page, section, or file and line inside the document. |
  | `confidence` | `official` (stated in the maker's own document), `tested` (measured on the real board), `inferred` (worked out from other facts), `unknown` (nobody checked). |
  | `note` | Free text for people: how an inferred value was worked out, why two documents differ. |

- **`[[conflicts]]`** lists what the documents say when they disagree. Every entry has a `field` (which must also be in `todo`: the validator
  reports it otherwise) and at least two `claims`, each with `doc`, `where` (optional) and `says`:

  ```toml
  [[conflicts]]
  field = "pins.epd.busy"
    [[conflicts.claims]]
    doc = "https://example.com/wiki/acme-epaper-2in9"
    where = "pin table"
    says = "GPIO13"
    [[conflicts.claims]]
    doc = "ACME-EPAPER-2IN9-schematic-v1.1.pdf"
    where = "page 3"
    says = "GPIO14"
  ```

  The shipped models still describe their sources in comments (`# [SCH ...]`); converting them to `[sources]` is optional and the files stay
  valid without it.

## AI generation (`weave board generate`, "Generate with AI" in the model library)

An AI agent reads the documents of a board and writes the model as a **draft** into your folder of models. You give a name and one or more
links (the maker's wiki, a product page, a PDF datasheet or schematic, the maker's GitHub page) or files; **one link is enough**: the agent
follows the links of that page to the related documents by itself. The program downloads the PDFs that the start pages link to on the same
site (the agent has no shell, and its web tool cannot read PDFs) and puts them in the agent's work folder.

The rules the agent is told, and that `boardai/post.py` checks again whatever the agent did:

1. **Revision first.** The agent finds out which hardware revision the name or link means and uses only documents of that revision. When it
   cannot tell, `revision` is left out and listed in `todo`. A revision that a source only *inferred* (for example from a file name) counts as
   not certain; the model library marks such a draft yellow ("Revision not certain").
2. **A source for every field.** Chip, memory sizes, revision, every pin, every capability and every screen / button / LED field that comes
   from the hardware has a `[sources."<field path>"]` entry (`doc`, `where`, `confidence`). The values the platform itself decides
   (`font_tiers`, `max_elements`, `max_mask_bytes`, `max_image_bytes`, `ghost_low`, `ghost_hard`, `partial_clean`) need none. A field without a source, or whose
   confidence is `unknown`, is added to `todo` by the program: its value stays, but it is *to confirm*.
3. **No guessing.** A value that no document gives is not written; its path is in `todo`.
4. **Contradictions.** Documents of the same revision that disagree are listed in `[[conflicts]]` and the field is in `todo`.

After the agent finishes, the program validates the draft (schema and contract), sets `status = "draft"` and the id (made from the name; a number is added
when the id is taken, a model of the platform is never overwritten), and draws the test screen on the model's screen with the renderer of the
simulated devices. The draft is saved at once: there is no separate "adopt" step, it can be used on simulated devices right away. A draft that is still invalid after one repair
round is **not** saved as a model; its text is kept in `<boards_dir>/.failed/` for you to look at.

The agent is the one of `config/vibe.toml` (`[agent]`, model sonnet), configured in `[board_research]`. Its permissions are narrowed in three layers (tool
allow-list, permission rules, and a hook, `boardai/guard.py`): it may search and fetch public web pages (never an internal address), read its own work folder,
and write exactly one file. There is no shell and no sub-agent. `tools/board_generate_smoke.py` runs the real agent on a public board link and compares the result,
field by field, with a model of the platform; it is a manual check, not part of the tests.

## Minimal example

```toml
id   = "my-oled"
name = "My OLED board"
chip = "none"

[[capability]]
id   = "screen"
kind = "display.scene"
  [capability.spec]
  width = 128
  height = 64
  palette = ["white", "black"]
  font_tiers = ["small", "medium", "large"]
  max_elements = 20
  max_mask_bytes = 1024
  refresh = "fast"
  sleepy = false
```

## Draft example (what an import or an AI helper writes when it could not confirm everything)

```toml
id       = "acme-epaper-2in9"
name     = "ACME ePaper 2.9"
chip     = "esp32s3"
revision = "V1.1"
homepage = "https://example.com/acme-epaper-2in9"
status   = "draft"
todo     = ["pins.epd.busy", "capability[0].spec.max_mask_bytes"]

[sources."capability[0].spec.width"]
doc = "ACME-EPAPER-2IN9-datasheet-v1.1.pdf"
where = "page 3, table 'Display'"
confidence = "official"

[pins.epd]
mosi = 11
sclk = 12
cs   = 10
dc   = 9
rst  = 8
# busy: the schematic and the vendor example disagree; waiting for a measurement

[[capability]]
id   = "screen"
kind = "display.scene"
  [capability.spec]
  width = 296
  height = 128
  palette = ["white", "black"]
  font_tiers = ["small", "medium", "large"]
  max_elements = 30
  max_mask_bytes = 4736
  refresh = "slow"
  sleepy = false
```

## Rules the schema cannot say (checked in code, `contract/boardprofile.py`)

1. Capability ids are unique inside the file.
2. Every capability `kind` exists in the contract (including loaded plugins), and `spec` fields are known to the kind and have the right type.
3. `display.scene` and `input.touch` carry every required spec field.
4. `status = "verified"` goes with an empty `todo`.
5. No entry appears twice in `todo`.
6. A `[device]` table goes with a positive `flash_mb`.
