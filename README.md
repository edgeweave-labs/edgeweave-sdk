# EdgeWeave SDK

EdgeWeave lets small devices share what they can do. A device tells a **Hub** which capabilities it has, such as a screen, buttons, a
microphone or a temperature sensor. An app written in Lua then uses them, on the device or on the Hub, wherever they are.

This SDK is what the devices, the apps and the Hub have in common: the capability contract, the portable firmware core, the screen
renderer, the app runtime and the ESP-IDF components. The Hub, the command line and the workbench are in the
[EdgeWeave platform](https://github.com/edgeweave-labs/edgeweave). The platform has its own license, which does not allow commercial use.

You need a physical board to run and debug a device; the tests on a PC only cover the parts that do not depend on one.

## Status

There is no release yet and interfaces still change, so pin a commit.

- **PC**: everything `make test` runs, on Linux. Other systems have not been tried.
- **Hardware**: the device system layer runs on ESP32-S3 boards. Every other ESP32 family is built and linked, not tried on hardware.
  [Which boards, and what each chip can and cannot do](docs/design/board-support.md).

## Quick start on a PC

You need Linux, `git`, `gcc`, `g++`, `make`, Python 3.11 or newer and Pillow. On Debian or Ubuntu:

```sh
sudo apt install git
git clone --recurse-submodules https://github.com/edgeweave-labs/edgeweave-sdk.git
cd edgeweave-sdk
sudo tools/outsider-deps.sh   # the system packages above, from one list
make          # generated contract files, the renderer and the app runtime
make test     # no Hub, no board and no platform needed
```

The Makefile uses `/usr/bin/python3`; choose another one with `make PY=python3`. Build output goes to `build/`.

A scene is a list of things to draw. It is checked first and refused as a whole when anything is wrong, for example text that leaves the screen.
Save this in the repository as `hello.py`:

```python
# hello.py: draw a screen with the renderer a device uses, and print its pixels
from scene.binding import lib

screen = {"width": 60, "height": 16, "palette": ["white", "black"], "font_tiers": ["small"],
          "max_elements": 8, "max_mask_bytes": 0, "refresh": "fast", "sleepy": False}
scene = {"background": "white",
         "elements": [{"kind": "text", "x": 9, "y": 2, "text": "Hello!", "tier": "small", "color": "black"}]}

result, pixels = lib().render(screen, scene)
print(result.code)
for y in range(screen["height"]):
    row = pixels[y * screen["width"]:(y + 1) * screen["width"]]
    print("".join("#" if p else "." for p in row))
```

```sh
PYTHONPATH=. python3 hello.py
```

## Quick start on a board

With ESP-IDF v5.5 activated in the shell, this builds a node that offers a button and a temperature sensor to the Hub, for one chip or for
all ten families:

```sh
python3 firmware/tools/build_matrix.py --list
python3 firmware/tools/build_matrix.py --only esp32c3
make matrix
```

The project it builds is `firmware/idf/kit/example`. To make your own board, write a [board profile](docs/reference/board-profile.md) and
follow [how a board is added](docs/design/board-support.md).

## Layout

| Folder | What it is |
|---|---|
| `contract/` | The capability contract (`capabilities.toml`), its generator, the CBOR codec, the board-profile schema, the table of chips |
| `link/` | The Hub side of [BorrowLink](https://github.com/edgeweave-labs/borrowlink), in Python |
| `runtime/` | The Lua app runtime: portable core, Linux host, built-in libraries |
| `scene/` | The scene validator and renderer in C, its font and the Python binding |
| `firmware/node_core/` | The portable node core every firmware is built on |
| `firmware/ew_system/` | The device system layer: app host, permissions, settings, power, Wi-Fi |
| `firmware/ew_solo/` | The host for one app on a device [without PSRAM](docs/design/small-devices.md) |
| `firmware/idf/common/`, `firmware/idf/kit/` | ESP-IDF components for all boards, and the project a board starts from |
| `firmware/host/` | The node core on Linux, for tests |
| `deps/borrowlink`, `deps/molt` | Submodules: the transport protocol, and [firmware update and rescue](https://github.com/edgeweave-labs/molt) |
| `deps/lua` | Lua 5.4.8 with two small changes ([VERSION.md](deps/lua/VERSION.md)) |

Start reading with [the capability contract](docs/capability-contract.md) and [the firmware layers](docs/design/firmware-layers.md).

Boards and products live in their own repositories and pin a version of this one as the submodule `deps/edgeweave-sdk`. Nothing here
depends on them. `make test` therefore does not test the device system layer as a whole: those tests belong to
the product that uses it. `firmware/ew_system/BOUNDARY.toml` lists the tests that are still there.

## Contributing and security

See [CONTRIBUTING.md](CONTRIBUTING.md) and [SECURITY.md](SECURITY.md). Many code comments are still in Chinese; new ones are written in
English.

## License

Apache-2.0, see [LICENSE](LICENSE). Lua and the fonts keep their own licenses, listed in [THIRD-PARTY-NOTICES.txt](THIRD-PARTY-NOTICES.txt).
