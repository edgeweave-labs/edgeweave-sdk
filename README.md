# EdgeWeave SDK

The shared foundation of the EdgeWeave platform and of every device that talks to it:

| Folder | What it is |
|---|---|
| `contract/` | The capability contract (`capabilities.toml`), its generator, the CBOR codec, the board-profile schema and parser |
| `link/` | The Hub-side client of BorrowLink: wire format, session, the Message profile |
| `runtime/` | The app runtime: the portable core (`rt_core`), the Linux host (`rt_linux`), the built-in Lua libraries |
| `scene/` | The scene validator and renderer (C), the fonts, the Python binding |
| `firmware/node_core/` | The portable node core every device firmware is built on |
| `firmware/idf/common/` | ESP-IDF components shared by all boards (Molt glue, framebuffer store, runtime port) |
| `firmware/idf/kit/` | The ESP-IDF project of a board, generated from its profile, and an example node that builds for every ESP32 family ([which boards, and how to add one](docs/design/board-support.md)) |
| `firmware/host/` | The Linux platform layer of the node core (used by tests and the simulator) |
| `firmware/ew_font/`, `firmware/fonts/` | Offline bitmap-font reader and its licence |
| `firmware/ew_system/` | The generic device system layer: app host, permissions, store, chrome, soft keys, power policy |
| `firmware/ew_solo/` | The host of one app on a device without PSRAM: same package, messages and installation ([what it can do and on which chips](docs/design/small-devices.md)) |
| `deps/borrowlink`, `deps/molt` | Submodules: the transport protocol and the OTA/rescue library |

Boards and products are **downstream** of the SDK and live in their own repositories
(`edgeweave-board-<id>`, `edgeweave-metalio`); each pins a version of this repository as the submodule `deps/edgeweave-sdk`.
The platform (`edgeweave`: Hub, CLI, workbench, simulator) also pins it. Nothing in this repository imports or builds against a downstream repository.

## Build and test

```sh
git clone --recurse-submodules git@github.com:edgeweave-labs/edgeweave-sdk.git
cd edgeweave-sdk
make          # contract files, scene/runtime shared libraries and host builds
make test     # the SDK's own tests; no Hub, no board, no platform needed
make check-clean
make matrix   # with ESP-IDF 5.5 in the environment: the example node for every chip
make emulate  # with ESP-IDF 5.5 and Espressif's QEMU: an app on an emulated ESP32-C3 and ESP32 without PSRAM
```

Needs `git`, `gcc`, `make`, Python 3.11+ (`/usr/bin/python3`; `make PY=python3` otherwise). Build output goes to `build/` (`make BUILD=/path` or `EDGEWEAVE_BUILD=/path` to move it).

### What `make test` does not cover

`make test` runs what needs nothing but this repository: the contract, the link, the scene validator and renderer, the portable pure functions of the system layer (key routing,
slider and pivot gestures, power policy) and the build rules. The C tests of the device system layer as a whole (`ew_system.c` with apps, settings, installs, lock screen, shutdown screen)
run the system layer against a **simulated device** (`edgeweave-metalio/tests/c/sys_host.c`, the simulated Hub and the simulator), which is a product's (`edgeweave-metalio`) and needs the platform; the SDK
has no generic host test bench yet. Those tests live with the product that drives them (`edgeweave-metalio/tests`, marked `pending` in `firmware/ew_system/BOUNDARY.toml`) until a generic bench exists and the
SDK part can be carved out of them.

## Contract versions

`contract_version` of `contract/capabilities.toml` says which contract a node or a Hub was built against.
A reader tolerates unknown optional fields only from a peer that declares a **newer** version (see [docs/capability-contract.md](docs/capability-contract.md#evolution-rule)); tests and CI stay fully strict.

## License

Apache-2.0, see [LICENSE](LICENSE). Third-party notices: `deps/lua/LICENSE`, `scene/LICENSE-font.txt`, `firmware/fonts/LICENSE-font`.
