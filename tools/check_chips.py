#!/usr/bin/python3
"""check-chips: contract/chips.toml against the ESP-IDF it was written from.

    tools/check_chips.py --idf "$IDF_PATH" [--json]

Every field that ESP-IDF states (components/soc/<chip>/include/soc/soc_caps.h, soc.h, the bootloader's Kconfig, the PSRAM Kconfig) is derived from its sources and compared: a difference is an
error (exit code 1) that names the chip, the field, what the file says and what ESP-IDF says. `name`, `links` and `app_kb` are ours (a link is something the SDK ships, not a property of the silicon; the memory for an app is measured on our images), but a
link has to be possible: "wifi" and "ble" need the radio, "ethernet" the MAC. A supported target of ESP-IDF that the file does not have is a warning. Exit code 2: that is not an ESP-IDF tree.
"""
import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

from contract import chips  # noqa: E402

RADIO = (("wifi", "SOC_WIFI_SUPPORTED"), ("ble", "SOC_BLE_SUPPORTED"), ("bt_classic", "SOC_BT_CLASSIC_SUPPORTED"), ("ieee802154", "SOC_IEEE802154_SUPPORTED"))
USB = (("serial_jtag", "SOC_USB_SERIAL_JTAG_SUPPORTED"), ("otg", "SOC_USB_OTG_SUPPORTED"))
PERIPHERALS = (("i2s", "SOC_I2S_SUPPORTED"), ("sdmmc", "SOC_SDMMC_HOST_SUPPORTED"), ("i80", "SOC_LCD_I80_SUPPORTED"), ("rgb", "SOC_LCD_RGB_SUPPORTED"), ("dsi", "SOC_MIPI_DSI_SUPPORTED"),
               ("dvp", ("SOC_LCDCAM_CAM_SUPPORTED", "SOC_I2S_SUPPORTS_LCD_CAMERA")), ("csi", "SOC_MIPI_CSI_SUPPORTED"), ("touch", "SOC_TOUCH_SENSOR_SUPPORTED"), ("dac", "SOC_DAC_SUPPORTED"), ("pcnt", "SOC_PCNT_SUPPORTED"))
PSRAM_MODES = (("QUAD", "quad"), ("OCT", "octal"), ("HEX", "hex"))
LINK_NEEDS = {"wifi": ("radio", "wifi"), "ble": ("radio", "ble")}


class NotIdf(Exception):
    pass


def defines(text):
    """{macro: value text} of the `#define NAME value` lines (a commented-out define is not one)."""
    out = {}
    for line in text.splitlines():
        m = re.match(r"^\s*#\s*define\s+(\w+)\s+(.+?)\s*(?://.*|/\*.*)?$", line)
        if m:
            out[m.group(1)] = m.group(2)
    return out


def number(value):
    m = re.search(r"0x[0-9a-fA-F]+|\d+", value or "")
    return int(m.group(0), 0) if m else 0


def facts(idf, chip):
    """The fields of chips.toml as this ESP-IDF states them."""
    base = Path(idf) / "components" / "soc" / chip
    caps_h = base / "include" / "soc" / "soc_caps.h"
    if not caps_h.is_file():
        raise NotIdf("%s is not there: %s is not a chip of this ESP-IDF" % (caps_h, chip))
    caps = defines(caps_h.read_text(encoding="utf-8"))
    soc = {}
    for p in (base / "include" / "soc" / "soc.h", base / "register" / "soc" / "soc.h"):
        if p.is_file():
            soc.update(defines(p.read_text(encoding="utf-8")))
    on = lambda macro: any(number(caps.get(m)) != 0 for m in ([macro] if isinstance(macro, str) else macro))
    size_kb = lambda lo, hi: (number(soc.get(hi)) - number(soc.get(lo))) // 1024
    kspiram = Path(idf) / "components" / "esp_psram" / chip / "Kconfig.spiram"
    modes = kspiram.read_text(encoding="utf-8") if on("SOC_SPIRAM_SUPPORTED") and kspiram.is_file() else ""
    kboot = (Path(idf) / "components" / "bootloader" / "Kconfig.projbuild").read_text(encoding="utf-8")
    block = kboot.split("config BOOTLOADER_OFFSET_IN_FLASH", 1)[1].split("help", 1)[0]
    offset = 0
    for value, cond in re.findall(r"default\s+(0x[0-9a-fA-F]+)(?:\s+if\s+(.+))?", block):
        if not cond or ("IDF_TARGET_" + chip.upper()) in re.split(r"[\s|()]+", cond):
            offset = int(value, 16)
            break
    return {
        "arch": "xtensa" if (Path(idf) / "components" / "xtensa" / chip).is_dir() else "riscv",
        "cores": number(caps.get("SOC_CPU_CORES_NUM")),
        "dram_kb": size_kb("SOC_DRAM_LOW", "SOC_DRAM_HIGH"),
        "rtc_kb": size_kb("SOC_RTC_DATA_LOW", "SOC_RTC_DATA_HIGH") if on("SOC_RTC_MEM_SUPPORTED") else 0,
        "psram": [ours for kconfig, ours in PSRAM_MODES if re.search(r"config SPIRAM_MODE_%s\b" % kconfig, modes)],
        "radio": [ours for ours, macro in RADIO if on(macro)],
        "ethernet": on("SOC_EMAC_SUPPORTED"),
        "usb": [ours for ours, macro in USB if on(macro)],
        "peripherals": [ours for ours, macro in PERIPHERALS if on(macro)],
        "bootloader_offset": offset,
    }


def compare(idf):
    """(errors, warnings) of the whole table."""
    errors, warnings = [], []
    table = chips.load()
    for chip, ours in table.items():
        theirs = facts(idf, chip)
        for field, value in theirs.items():
            if ours.get(field) != value:
                errors.append({"chip": chip, "field": field, "file": ours.get(field), "idf": value})
        for link in ours["links"]:
            field, word = LINK_NEEDS.get(link, ("ethernet", None))
            if (word not in ours[field]) if word else not ours[field]:
                errors.append({"chip": chip, "field": "links", "file": link, "idf": "the chip has no %s" % (word or "Ethernet MAC")})
    constants = Path(idf) / "tools" / "idf_py_actions" / "constants.py"
    if constants.is_file():
        m = re.search(r"SUPPORTED_TARGETS\s*=\s*\[(.*?)\]", constants.read_text(encoding="utf-8"), re.S)
        for target in re.findall(r"'(\w+)'", m.group(1)) if m else []:
            if target not in table:
                warnings.append("ESP-IDF supports %s, contract/chips.toml does not have it" % target)
    return errors, warnings


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--idf", required=True, help="the ESP-IDF source tree ($IDF_PATH)")
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args(argv)
    try:
        if not (Path(a.idf) / "components" / "soc").is_dir():
            raise NotIdf("%s is not an ESP-IDF source tree" % a.idf)
        errors, warnings = compare(a.idf)
    except (NotIdf, OSError, IndexError) as e:
        print("check-chips: %s" % e, file=sys.stderr)
        return 2
    if a.json:
        print(json.dumps({"errors": errors, "warnings": warnings}, indent=1))
    else:
        for e in errors:
            print("check-chips: %(chip)s.%(field)s: the file says %(file)r, ESP-IDF says %(idf)r" % e)
        for w in warnings:
            print("check-chips: note: %s" % w)
        print("check-chips: %d chips, %d differences" % (len(chips.load()), len(errors)))
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
