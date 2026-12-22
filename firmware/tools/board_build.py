#!/usr/bin/env python3
"""board_build.py: everything a firmware build needs that follows from the board profile, so that a board writes it once (docs/design/board-support.md).

`gen_board.py --build` writes these next to board_<key>.h:
  board_<key>_hw.h            what the board has, as macros: EW_CHIP, EW_BOARD_LEVEL, EW_BOARD_PSRAM, EW_BOARD_OTA, EW_LINK_<LINK>, and every pin of [pins.*] (EW_PIN_<GROUP>_<NAME>)
  board_<key>_limits.h        the capacities of node_core (NODE_FB_MAX, NODE_RPC_MAX, ...) that hold what the board declares (and, for a board that runs an app without PSRAM, not more); every file of the build includes it first (-include)
  board_<key>_sdkconfig       the ESP-IDF options that are facts of the board: target, flash size, PSRAM, console, partition table, radio. The project's own sdkconfig.defaults comes after it and may add
  board_<key>_partitions.csv  a partition table for the flash size. A board with other needs keeps its own partitions.csv
  board_<key>_build.cmake     the same facts for CMake (firmware/idf/kit/kit.cmake reads it)

    board_build.py check <board.toml> <sdkconfig or sdkconfig.defaults>     exit code 1: the file says something else than the profile (target, flash size, PSRAM)
"""
import re
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(ROOT))

from contract import chips  # noqa: E402

FLASH_SIZES = (1, 2, 4, 8, 16, 32, 64, 128)                                  # what CONFIG_ESPTOOLPY_FLASHSIZE_<n>MB knows
PSRAM_OPTION = {"quad": "QUAD", "octal": "OCT", "hex": "HEX"}
CONSOLES = {"usb_serial_jtag": "CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y", "usb_otg": "CONFIG_ESP_CONSOLE_USB_CDC=y", "uart": "CONFIG_ESP_CONSOLE_UART_DEFAULT=y"}
OTA_MIN_FLASH_MB = 4                                                          # two slots of a node image (about 1 MB) and the data partitions do not fit in less
KB, SECTOR, APP_ALIGN = 1024, 0x1000, 0x10000
APP_SLOT_MAX = 0x400000
FBSTORE_SLOTS = 5                                                             # firmware/idf/common/ew_fbstore: SLOTS, and a header of four words in every slot
FBSTORE_HEADER = 16
GHOST_TILE, GHOST_MAX_TILES = 16, 1500                                        # firmware/node_core/node_refresh.h
# the defaults of firmware/node_core/node_core.h: a generated limit is never smaller, so a small board behaves as it did without the file
DEFAULT_RPC, DEFAULT_ELEMENTS, DEFAULT_POOL, DEFAULT_FB = 16384, 64, 2048, 131072
APP_RPC_MIN = 5120                                                            # a board that runs an app without PSRAM: a piece of 4 KB of a package or of an image, and its envelope


class Refused(Exception):
    """The profile asks for something this chip or board cannot do. The text says what and what to change."""


def chip_of(b):
    """The facts of the board's chip; Refused for a chip that is not in contract/chips.toml."""
    if not chips.known(b.get("chip")):
        raise Refused("chip = %r is not a chip the firmware can be built for (contract/chips.toml has: %s)" % (b.get("chip"), ", ".join(sorted(chips.load()))))
    return chips.load()[b["chip"]]


def firmware(b):
    return b.get("firmware") or {}


def psram_mb(b):
    """The PSRAM the firmware uses: 0 for a board whose profile says `[firmware] psram = "off"` (it is on the board and left alone)."""
    return 0 if firmware(b).get("psram") == "off" else int(b.get("psram_mb") or 0)


def psram_mode(b):
    """"quad", "octal" or "hex"; None without PSRAM. A chip with one mode needs no word from the board."""
    if not psram_mb(b):
        return None
    modes, said = chip_of(b)["psram"], firmware(b).get("psram")
    if not modes:
        raise Refused("psram_mb = %d, and an %s cannot have PSRAM" % (b["psram_mb"], chip_of(b)["name"]))
    if said is None and len(modes) > 1:
        raise Refused('an %s can have %s PSRAM: say which one this board has ([firmware] psram = "%s"), or "off" when the firmware should not use it' % (chip_of(b)["name"], " or ".join(modes), modes[0]))
    if said is not None and said not in modes:
        raise Refused("[firmware] psram = %r: an %s has %s" % (said, chip_of(b)["name"], ", ".join(modes)))
    return said or modes[0]


def links(b):
    """How this board reaches the Hub, best first. What the profile says; else Wi-Fi when the chip has it, else the first link of the chip (Ethernet needs a PHY, so a board that has both says so)."""
    c = chip_of(b)
    said = firmware(b).get("links")
    if said is None:
        return ["wifi"] if "wifi" in c["links"] else c["links"][:1]
    for x in said:
        if x not in c["links"]:
            raise Refused("[firmware] links: %s is not a link of an %s (it has: %s)" % (x, c["name"], ", ".join(c["links"])))
    return list(said)


def console(b):
    c = chip_of(b)
    said = firmware(b).get("console")
    if said is None:
        return "usb_serial_jtag" if "serial_jtag" in c["usb"] else "uart"
    if said != "uart" and said.replace("usb_", "", 1) not in c["usb"]:
        raise Refused("[firmware] console = %r: an %s does not have it" % (said, c["name"]))
    return said


def ota(b):
    """Can this board take an update over the network: two application slots."""
    return int(b.get("flash_mb") or 0) >= OTA_MIN_FLASH_MB


def one_app(b):
    """Does this board run an app itself, without PSRAM (docs/design/small-devices.md)."""
    if firmware(b).get("apps") != "one":
        return False
    s = level(b)
    if s["level"] == chips.LEVEL_NODE:
        raise Refused('[firmware] apps = "one": an %s has less than %d KB for an app next to the node; its apps run on the Hub' % (chip_of(b)["name"], chips.APP_KB_MIN))
    return s["level"] == chips.LEVEL_APP


def level(b):
    return chips.support(b["chip"], psram_mb(b), links(b), firmware(b).get("apps") == "one")


def screen(b):
    """The spec of the board's screen and the elements its system layer adds, or (None, 0)."""
    for cap in b.get("capability") or []:
        if cap.get("kind") == "display.scene":
            return cap.get("spec") or {}, int(cap.get("system_elements", 0))
    return None, 0


def check_kinds(b, system_kinds):
    """A kind that only the system layer provides (`system_kinds`), on a board that cannot run the system layer, is refused here and not found out on the device. Boards without silicon (host, none) and chips
    this SDK has no facts about have nothing to check against."""
    if not chips.is_firmware(b.get("chip")) or not chips.known(b["chip"]):
        return
    asked = [cap["kind"] for cap in b.get("capability") or [] if cap.get("kind") in system_kinds]
    if not asked:
        return
    s = level(b)
    if s["level"] != chips.LEVEL_SYSTEM:
        why = {"no_psram_chip": "an %(chip)s cannot have PSRAM", "no_psram_board": "this board gives the firmware %(psram_mb)d MB of PSRAM and it needs %(need_mb)d", "no_link": "this board has no link to the Hub"}
        raise Refused("%s: only the device system layer provides %s, and this board cannot run it (%s). Leave the capability out of the profile: an app that needs it is then told so before it is installed" % (
            b.get("id"), ", ".join(asked), "; ".join(why[c] % p for c, p in s["why"])))


# ---------------------------------------------------------------- partitions

def picture_bytes(b):
    """The bytes node_core stores as "fb" (store_bytes in node_core.c): the packed picture and the ghost ledger. 0 for a board that keeps no picture (no screen, or one that lights itself)."""
    sp, _ = screen(b)
    if sp is None or sp.get("emissive"):
        return 0
    w, h, colors = sp["width"], sp["height"], len(sp["palette"])
    bpp = 1 if colors <= 2 else 2 if colors <= 4 else 4 if colors <= 16 else 8
    cells = -(-w // GHOST_TILE) * -(-h // GHOST_TILE)
    return (w * h * bpp + 7) // 8 + (cells * 2 if sp.get("ghost_hard") and cells <= GHOST_MAX_TILES else 0)


def partitions(b):
    flash = int(b.get("flash_mb") or 0) * KB * KB
    if not flash:
        raise Refused("flash_mb is missing: the partition table follows from it")
    rows = [("nvs", "data", "nvs", 0x9000, 0x6000), ("phy_init", "data", "phy", 0xF000, 0x1000)]
    if ota(b):
        rows += [("otadata", "data", "ota", 0x10000, 0x2000), ("trial", "data", "0x41", 0x12000, 0x7000), ("debuglog", "data", "0x41", 0x19000, 0x7000)]
    first = 0x20000 if ota(b) else 0x10000
    tail = []                                                                 # from the end of the flash down
    end = flash
    if ota(b):
        end -= 0x10000
        tail.append(("coredump", "data", "coredump", end, 0x10000))
    pic = picture_bytes(b)
    if pic:
        size = FBSTORE_SLOTS * (-(-(pic + FBSTORE_HEADER) // SECTOR) * SECTOR)
        end = (end - size) // SECTOR * SECTOR
        tail.append(("fbstore", "data", "0x40", end, size))
    if one_app(b):                                                            # installed apps (firmware/ew_solo/solo_pkg.c): two halves, so that an update never touches the version that runs
        size = min(max(flash // 32, 0x10000), 0x40000)
        end = (end - size) // SECTOR * SECTOR
        tail.append(("ewapps", "data", "0x42", end, size))
    n = 2 if ota(b) else 1
    slot = min((end - first) // n // APP_ALIGN * APP_ALIGN, APP_SLOT_MAX)
    if slot < 0xC0000:
        raise Refused("%d MB of flash leaves %d KB for the firmware: not enough for a node image" % (b["flash_mb"], slot // KB))
    apps = [("ota_%d" % i, "app", "ota_%d" % i, first + i * slot, slot) for i in range(n)] if ota(b) else [("factory", "app", "factory", first, slot)]
    out = ["# Generated by firmware/tools/board_build.py from the board profile (%s, %d MB of flash). Do not edit: a board with other needs has its own partitions.csv." % (b.get("id"), b["flash_mb"]),
           "# Name, Type, SubType, Offset, Size"]
    out += ["%s, %s, %s, 0x%x, 0x%x" % r for r in rows + apps + tail[::-1]]
    return "\n".join(out) + "\n"


# ---------------------------------------------------------------- sdkconfig

def sdkconfig(b, partition_csv):
    c = chip_of(b)
    flash = int(b.get("flash_mb") or 0)
    if flash not in FLASH_SIZES:
        raise Refused("flash_mb = %d: a flash chip has %s MB" % (flash, ", ".join(map(str, FLASH_SIZES))))
    have = links(b)
    out = ["# Generated by firmware/tools/board_build.py from the board profile (%s). Do not edit: the project's own sdkconfig.defaults is read after this file." % b.get("id"),
           'CONFIG_IDF_TARGET="%s"' % b["chip"],
           "CONFIG_ESPTOOLPY_FLASHSIZE_%dMB=y" % flash,
           "CONFIG_PARTITION_TABLE_CUSTOM=y", 'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="%s"' % partition_csv, "CONFIG_PARTITION_TABLE_OFFSET=0x8000",
           CONSOLES[console(b)],
           "CONFIG_FREERTOS_HZ=1000", "CONFIG_ESP_MAIN_TASK_STACK_SIZE=12288", "CONFIG_COMPILER_OPTIMIZATION_SIZE=y", "CONFIG_BOOTLOADER_LOG_LEVEL_NONE=y"]
    if ota(b):
        out += ["CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y", "CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH=y", "CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF=y", "CONFIG_ESP_COREDUMP_CHECKSUM_CRC32=y"]
    if psram_mb(b):
        out += ["CONFIG_SPIRAM=y", "CONFIG_SPIRAM_MODE_%s=y" % PSRAM_OPTION[psram_mode(b)]]
    if "wifi" in have:
        out += ["CONFIG_ESP_WIFI_NVS_ENABLED=n"]
    if "ble" in have:                                                         # firmware/idf/common/ew_ble_gatt/SOURCE.md
        out += ["CONFIG_BT_ENABLED=y", "CONFIG_BT_NIMBLE_ENABLED=y", "CONFIG_BT_CONTROLLER_ENABLED=y", "CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU=512", "CONFIG_BT_NIMBLE_NVS_PERSIST=y",
                "CONFIG_BT_NIMBLE_LOG_LEVEL_WARNING=y", "CONFIG_BT_NIMBLE_ROLE_CENTRAL=n", "CONFIG_BT_NIMBLE_ROLE_OBSERVER=n", "CONFIG_BT_NIMBLE_MAX_CONNECTIONS=1"]
        if psram_mb(b):
            out += ["CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y"]
    if one_app(b):                                                            # the memory of the app: code out of the RAM where ESP-IDF says it is safe (api-guides/performance/ram-usage), and the buffers
        out += ["CONFIG_FREERTOS_PLACE_FUNCTIONS_INTO_FLASH=y", "CONFIG_HEAP_PLACE_FUNCTION_INTO_FLASH=y", "CONFIG_SPI_MASTER_ISR_IN_IRAM=n", "CONFIG_RINGBUF_PLACE_FUNCTIONS_INTO_FLASH=y"]
        if "wifi" in have:                                                    # of a link that carries a few KB at a time (its "minimum" rank, api-guides/wifi): slower, and still far more than a scene needs
            out += ["CONFIG_ESP_WIFI_IRAM_OPT=n", "CONFIG_ESP_WIFI_RX_IRAM_OPT=n", "CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM=4", "CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM=8", "CONFIG_ESP_WIFI_DYNAMIC_TX_BUFFER_NUM=8",
                    "CONFIG_ESP_WIFI_RX_BA_WIN=%d" % 4, "CONFIG_ESP_WIFI_SOFTAP_SUPPORT=n"]
    if "ethernet" in have:
        out += ["CONFIG_ETH_ENABLED=y", "CONFIG_ETH_USE_ESP32_EMAC=y"]
    return "\n".join(out) + "\n"


def check_sdkconfig(b, text):
    """[(what, sentence)]: where a written sdkconfig (or sdkconfig.defaults) contradicts the profile. What the file does not say is not a contradiction, except PSRAM: a board that has it and a build that does not
    turn it on is the mistake nobody sees (every large buffer lands in the internal RAM), so the profile has to say `[firmware] psram = "off"` when it is meant."""
    cfg = dict(re.findall(r"^(CONFIG_\w+)=(.*?)\s*$", text, re.M))
    out = []
    target = cfg.get("CONFIG_IDF_TARGET", "").strip('"')
    if target and target != b["chip"]:
        out.append(("target", "the profile says chip = %r, the sdkconfig builds for %r" % (b["chip"], target)))
    sizes = [int(m.group(1)) for k, v in cfg.items() if v == "y" and (m := re.fullmatch(r"CONFIG_ESPTOOLPY_FLASHSIZE_(\d+)MB", k))]
    if sizes and b.get("flash_mb") and sizes[0] != b["flash_mb"]:
        out.append(("flash", "the profile says flash_mb = %d, the sdkconfig says %d MB" % (b["flash_mb"], sizes[0])))
    on = cfg.get("CONFIG_SPIRAM") == "y"
    if on != bool(psram_mb(b)):
        out.append(("psram", "the sdkconfig turns PSRAM on and the profile has none (psram_mb)" if on
                    else 'the profile has psram_mb = %d and the sdkconfig does not turn it on (CONFIG_SPIRAM=y); when that is meant, say [firmware] psram = "off"' % b["psram_mb"]))
    elif on and firmware(b).get("psram") and cfg.get("CONFIG_SPIRAM_MODE_%s" % PSRAM_OPTION[firmware(b)["psram"]]) != "y" and any(k.startswith("CONFIG_SPIRAM_MODE_") for k in cfg):
        out.append(("psram_mode", "the profile says %s PSRAM, the sdkconfig another mode" % firmware(b)["psram"]))
    return out


# ---------------------------------------------------------------- headers

def _up(n, step):
    return -(-n // step) * step


def limits(b):
    sp, extra = screen(b)
    small = one_app(b)
    elements = _up(sp["max_elements"] + extra, 8) if small and sp else 1 if small else max(DEFAULT_ELEMENTS, _up((sp or {}).get("max_elements", 0) + extra, 8))
    fb = max(DEFAULT_FB, sp["width"] * sp["height"]) if sp else 1
    # one display.scene.show: the biggest picture or mask it can carry, and its elements (a rectangle or a line of text is well under 64 bytes of CBOR on average; a scene with longer texts is refused as a whole)
    least = APP_RPC_MIN if small else DEFAULT_RPC
    rpc = max(least, _up(max(sp.get("max_mask_bytes", 0), sp.get("max_image_bytes") or 0) + sp["max_elements"] * 64 + KB, KB)) if sp else least
    pool = DEFAULT_POOL if elements <= DEFAULT_ELEMENTS else 8192
    cells = -(-sp["width"] // GHOST_TILE) * -(-sp["height"] // GHOST_TILE) if sp and not sp.get("emissive") else 1
    ghosts = "#define NODE_GHOST_MAX_TILES %d\n" % min(cells, GHOST_MAX_TILES) if small else ""
    return ("/* Generated by firmware/tools/board_build.py from the board profile (%s): the capacities of node_core (node_core.h). Every file of a build sees this one (-include). Do not edit. */\n"
            "#ifndef EW_BOARD_LIMITS_H\n#define EW_BOARD_LIMITS_H\n\n"
            "#define NODE_FB_MAX %d\n#define NODE_RPC_MAX %d\n#define NODE_MAX_ELEMENTS %d\n#define NODE_POOL_BYTES %d\n%s\n#endif\n") % (b.get("id"), fb, rpc, elements, pool, ghosts)


def _macro(*parts):
    return "_".join(re.sub(r"\W", "_", str(p)) for p in parts).upper()


def _pins(group, table, out):
    for name, v in table.items():
        if isinstance(v, dict):
            _pins(group + (name,), v, out)
        elif isinstance(v, bool) or not isinstance(v, int):
            out.append("/* %s: %s */" % (_macro("EW_PIN", *group, name), str(v).replace("*/", "* /")))
        else:
            out.append("#define %s %d" % (_macro("EW_PIN", *group, name), v))


def hardware(b):
    s = level(b)
    out = ["/* Generated by firmware/tools/board_build.py from the board profile (%s): what this board has. Do not edit. */" % b.get("id"),
           "#ifndef EW_BOARD_HW_H", "#define EW_BOARD_HW_H", "",
           '#define EW_CHIP "%s"' % b["chip"], '#define EW_BOARD_LEVEL "%s"' % s["level"],
           "#define EW_BOARD_PSRAM %d" % (1 if psram_mb(b) else 0), "#define EW_BOARD_OTA %d" % (1 if ota(b) else 0), "#define EW_BOARD_SCREEN %d" % (1 if screen(b)[0] else 0),
           "#define EW_HAS_FBSTORE %d" % (1 if picture_bytes(b) else 0)]
    out += ["#define EW_BOARD_APP 1"] if one_app(b) else []  # only where it is asked for: every other board keeps the files it had
    out += ["#define %s 1" % _macro("EW_LINK", x) for x in links(b)]
    out.append("#define EW_LINK_ORDER %s" % ", ".join("&ew_link_" + {"ethernet": "eth"}.get(x, x) for x in links(b)))
    out += ["", "/* [pins.*]: the numbers of the profile; a part that is not on a pin of the chip (behind an expander) is a comment */"]
    _pins((), b.get("pins") or {}, out)
    return "\n".join(out + ["", "#endif", ""])


def cmake(b, key):
    c = chip_of(b)
    return ("# Generated by firmware/tools/board_build.py from the board profile (%s). Do not edit.\n"
            "set(EW_BOARD_KEY \"%s\")\nset(EW_BOARD_CHIP \"%s\")\nset(EW_BOARD_ARCH \"%s\")\nset(EW_BOARD_LEVEL \"%s\")\nset(EW_BOARD_LINKS %s)\nset(EW_BOARD_PSRAM %d)\nset(EW_BOARD_OTA %d)\n"
            "set(EW_BOARD_SCREEN %d)\nset(EW_BOARD_PICTURE %d)\n") % (b.get("id"), key, b["chip"], c["arch"], level(b)["level"], " ".join('"%s"' % x for x in links(b)), 1 if psram_mb(b) else 0, 1 if ota(b) else 0,
                                                                      1 if screen(b)[0] else 0, 1 if picture_bytes(b) else 0) + ("set(EW_BOARD_APP 1)\n" if one_app(b) else "")


def files(b, stem, key):
    """{file name: text} of everything that is generated for a board with a chip; `stem` is board_<key> with its folder."""
    csv = Path(str(stem) + "_partitions.csv")
    return {str(stem) + "_hw.h": hardware(b), str(stem) + "_limits.h": limits(b), str(csv): partitions(b), str(stem) + "_sdkconfig": sdkconfig(b, csv.resolve()), str(stem) + "_build.cmake": cmake(b, key)}


def main(argv):
    if len(argv) != 4 or argv[1] != "check":
        raise SystemExit(__doc__)
    with open(argv[2], "rb") as f:
        b = tomllib.load(f)
    try:
        chip_of(b)
        bad = check_sdkconfig(b, Path(argv[3]).read_text(encoding="utf-8"))
    except Refused as e:
        bad = [("profile", str(e))]
    for what, sentence in bad:
        print("board_build: %s: %s" % (what, sentence), file=sys.stderr)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
