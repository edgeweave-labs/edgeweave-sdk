"""The chips the firmware can be built for (contract/chips.toml) and what a board on one of them can run.

    chips.load()["esp32c6"]["psram"]      # [] : the chip cannot have PSRAM
    chips.support("esp32c6", psram_mb=0)  # {"level": "node", "why": [...], "links": ["wifi", "ble"]}

Standard library only. Nothing here knows a board, ESP-IDF or the platform: a board profile says which chip and how much memory, this module says what follows from it.
The rules and the reasons are written for people in docs/design/board-support.md.
"""
import tomllib
from pathlib import Path

SRC = Path(__file__).resolve().parent / "chips.toml"
NOT_FIRMWARE = ("host", "none")          # `chip` of a service node on the computer and of a made-up simulated board: no silicon to check

# The support levels, highest first. A level includes everything below it.
LEVEL_SYSTEM = "system"                  # the device system layer: Lua apps run on the device, home screen, permissions, install, overlay, blobs
LEVEL_NODE = "node"                      # node_core: the device lends its screen, keys, sensors and sound; the apps run on the Hub
LEVEL_NONE = "none"                      # no way to reach the Hub with what the SDK ships
LEVELS = (LEVEL_SYSTEM, LEVEL_NODE, LEVEL_NONE)

SYSTEM_PSRAM_MB = 2                      # the system layer's state, the framebuffers and one 2 MB Lua heap do not fit in any chip's internal RAM (docs/design/board-support.md has the numbers)

_cache = None


def load():
    """{chip id: facts} of contract/chips.toml. Do not change the returned dictionaries."""
    global _cache
    if _cache is None:
        with open(SRC, "rb") as f:
            _cache = tomllib.load(f)["chip"]
    return _cache


def known(chip):
    return chip in load()


def is_firmware(chip):
    """False for the two words that are not silicon (`host`, `none`)."""
    return chip not in NOT_FIRMWARE


def support(chip, psram_mb=0, links=None):
    """What a board on this chip can run: {"level", "links", "why"}. `why` lists (code, params) for everything the board cannot have, so that a tool can say it in the user's language:
         no_psram_chip          the chip has no external RAM interface: the system layer is out of reach whatever the board adds
         no_psram_board         the chip could have PSRAM, this board has none (or less than the system layer needs)
         no_link                nothing the SDK ships connects this board to the Hub
       `links`: the links this board has wired (a chip with an Ethernet MAC but no PHY has no Ethernet); None = every link of the chip."""
    c = load()[chip]
    have = [x for x in c["links"] if links is None or x in links]
    why = []
    if not c["psram"]:
        why.append(("no_psram_chip", {"chip": c["name"]}))
    elif psram_mb < SYSTEM_PSRAM_MB:
        why.append(("no_psram_board", {"chip": c["name"], "need_mb": SYSTEM_PSRAM_MB, "psram_mb": psram_mb}))
    level = LEVEL_NODE if why else LEVEL_SYSTEM
    if not have:
        why.append(("no_link", {"chip": c["name"]}))
        level = LEVEL_NONE
    return {"level": level, "links": have, "why": why}
