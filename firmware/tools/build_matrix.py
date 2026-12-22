#!/usr/bin/env python3
"""build_matrix.py: build the example node of the kit (firmware/idf/kit/example) for every ESP32 family of contract/chips.toml, and say what each image costs.

    build_matrix.py [--out DIR] [--only NAME[,NAME]] [--jobs N] [--json FILE] [--list]

Needs ESP-IDF in the environment (IDF_PATH, and `idf.py`'s tools: `. $IDF_PATH/export.sh`). Every variant is a generated board profile, so what is checked is the whole way: profile, sdkconfig, partition table, limits,
components, link, size, the frames of the Wi-Fi and system event tasks (stack_budget.py), and the memory an app on the device itself would have. It proves that the SDK compiles, links and fits; it does not run anything.
Exit code 1: a variant did not build, does not fit, or a stack budget is exceeded."""
import argparse
import concurrent.futures as cf
import json
import os
import re
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(ROOT))

from contract import chips  # noqa: E402

BOOT_KEY = {"esp32": 0, "esp32s2": 0, "esp32s3": 0, "esp32c5": 28, "esp32p4": 35}        # the BOOT key of Espressif's own boards; GPIO9 on the others
PROFILE = '''id = "%(id)s"
name = "Example node (%(chip)s)"
chip = "%(chip)s"
flash_mb = %(flash)d
psram_mb = %(psram)d
source = "firmware/tools/build_matrix.py"
%(firmware)s
[pins.button]
boot = %(boot)d
%(pins)s
[[capability]]
id = "temperature"
kind = "sense.temperature"

[[capability]]
id = "button"
kind = "input.button"
  [capability.spec]
  label = "BOOT"

[[capability]]
id = "sleep"
kind = "node.sleep"
  [capability.spec]
  deep = %(deep)s

[[capability]]
id = "firmware"
kind = "sys.firmware"

[[capability]]
id = "log"
kind = "sys.log"
'''
SCREEN = '''
[[capability]]
id = "screen"
kind = "display.scene"
  [capability.spec]
  width = 296
  height = 128
  palette = ["white", "black"]
  font_tiers = ["small", "medium", "large"]
  max_elements = 40
  max_mask_bytes = 4736
  refresh = "slow"
  sleepy = true
'''
LIT = SCREEN.replace("296", "128").replace('["white", "black"]', '["black", "white", "red", "green"]').replace("4736", "512").replace('"slow"', '"fast"').replace("sleepy = true", "sleepy = false\n  emissive = true")
INSTALL = '''
[[capability]]
id = "install"
kind = "sys.install"
'''
CONFIG = '''/* Placeholder values: this image is built to be measured, not to be flashed. */
#define EW_WIFI_SSID "example"
#define EW_WIFI_PASSWORD "example-only"
#define EW_HUB_HOST "192.0.2.1"
#define EW_HUB_PORT 8765
#define EW_NODE_NAME "example"
#define EW_NODE_KEY_BYTES {0}
#define EW_FW_VERSION "matrix"
'''


def variants():
    """{name: (chip, flash MB, PSRAM MB, [firmware] table, screen)}: every chip as a node, and what differs from that: a screen without PSRAM, PSRAM, two links, a flash without room for an update; and, for every
    chip that has the memory, <chip>-app: an app on the device itself without PSRAM."""
    out = {c: (c, 4, 0, {}, False) for c in chips.load()}
    out.update({c + "-app": (c, 4, 0, {"apps": "one"}, True) for c, f in chips.load().items() if f["app_kb"]})
    out["esp32c3-screen"] = ("esp32c3", 4, 0, {}, True)
    out["esp32c6-wifi-ble"] = ("esp32c6", 8, 0, {"links": ["ble", "wifi"]}, True)
    out["esp32s3-psram"] = ("esp32s3", 16, 8, {"psram": "octal"}, True)
    out["esp32-ethernet"] = ("esp32", 4, 0, {"links": ["ethernet"]}, False)
    out["esp32c2-2mb"] = ("esp32c2", 2, 0, {}, False)
    return out


def profile(name, v):
    chip, flash, psram, fw, with_screen = v
    links = fw.get("links") or (["wifi"] if "wifi" in chips.load()[chip]["links"] else chips.load()[chip]["links"][:1])
    table = "".join("%s = %s\n" % (k, json.dumps(x)) for k, x in fw.items())
    eth = "[pins.eth]\nmdc = %d\nmdio = %d\nreset = -1\n" % ((31, 52) if chip == "esp32p4" else (23, 18)) if "ethernet" in links else ""
    app = fw.get("apps") == "one"
    return PROFILE % dict(id=name, chip=chip, flash=flash, psram=psram, firmware="\n[firmware]\n" + table if table else "", boot=BOOT_KEY.get(chip, 9), pins=eth,
                          deep="false" if "ethernet" in links or app else "true") + ((LIT if app else SCREEN) if with_screen else "") + (INSTALL if app else "")


def build(name, v, out):
    d, fw = Path(out) / name, v[3]
    (d / "config").mkdir(parents=True, exist_ok=True)
    prof = d / "board.toml"
    text = profile(name, v)
    if not prof.is_file() or prof.read_text(encoding="utf-8") != text:
        prof.write_text(text, encoding="utf-8")
    (d / "config" / "edgeweave_config.h").write_text(CONFIG, encoding="utf-8")
    py = os.environ.get("IDF_PYTHON_ENV_PATH")
    cmd = [os.path.join(py, "bin", "python") if py else sys.executable, os.path.join(os.environ["IDF_PATH"], "tools", "idf.py"), "-B", str(d / "build"), "-DSDKCONFIG=%s" % (d / "build" / "sdkconfig"),
           "-DEW_BOARD_PROFILE=%s" % prof, "-DEW_CONFIG_DIR=%s" % (d / "config"), "build"]
    env = {k: x for k, x in os.environ.items() if not k.startswith("EDGEWEAVE_")}
    env["IDF_TARGET"] = v[0]
    t0 = time.time()
    with open(d / "build.log", "w", encoding="utf-8") as log:
        rc = subprocess.run(cmd, cwd=ROOT / "firmware/idf/kit/example", stdout=log, stderr=subprocess.STDOUT, env=env).returncode
    row = {"name": name, "chip": v[0], "ok": rc == 0, "seconds": round(time.time() - t0), "log": str(d / "build.log")}
    text = (d / "build.log").read_text(encoding="utf-8", errors="replace")
    if rc != 0:
        row["errors"] = list(dict.fromkeys(x.strip()[:220] for x in text.splitlines() if re.search(r"error:|undefined reference|overflowed|CMake Error|Refused|gen_board:|will not fit", x)))[:8]
        return row
    m = re.search(r"binary size (0x[0-9a-f]+) bytes\. Smallest app partition is (0x[0-9a-f]+) bytes", text)
    row["image"], row["slot"] = int(m.group(1), 16), int(m.group(2), 16)
    elf = next((d / "build").glob("edgeweave_*.elf"))
    row["static_ram"] = static_ram(elf)
    row["stack"] = stack_rows(elf)
    row["ok"] = all(r["ok"] for r in row["stack"])
    if fw.get("apps"):
        row["app_kb"], said = app_room(elf, v[0], fw.get("links") or chips.load()[v[0]]["links"][:1]) // 1024, chips.load()[v[0]]["app_kb"]
        if name == v[0] + "-app" and row["app_kb"] < said:
            row["ok"] = False
            row["errors"] = ["an app can have %d KB, contract/chips.toml says %d" % (row["app_kb"], said)]
            return row
    if not row["ok"]:
        row["errors"] = ["stack of %s: %s needs %d of %d: %s" % (r["task"], r["callback"], r["need"], r["stack"], " > ".join(r["path"])) for r in row["stack"] if not r["ok"]]
    return row


def stack_rows(elf):
    r = subprocess.run([sys.executable, str(ROOT / "firmware/tools/stack_budget.py"), "--elf", str(elf), "--config", str(ROOT / "firmware/idf/kit/stack_budget.toml"), "--sdkconfig", str(elf.parent / "sdkconfig"),
                        "--json"], capture_output=True, text=True)
    if r.returncode not in (0, 1):
        raise RuntimeError("%s: %s" % (elf, r.stderr.strip()))
    return json.loads(r.stdout)["rows"]


def static_ram(elf):
    """Bytes of the internal RAM the image takes before the first allocation: every section with content or room in RAM except the flash-mapped ones, the PSRAM and the RTC memory."""
    cfg = json.loads((elf.parent / "project_description.json").read_text(encoding="utf-8"))
    r = subprocess.run([cfg["monitor_toolprefix"] + "size", "-A", str(elf)], capture_output=True, text=True, check=True)
    return sum(int(p[1]) for p in (x.split() for x in r.stdout.splitlines()) if len(p) == 3 and re.match(r"\.(iram0|dram0|noinit|tcm)", p[0]) and not re.search("dummy|heap|reserved", p[0]))


# What an image with an app takes from the heap before the app starts: the stacks of the node (12 KB) and of the app (12 KB), a band of the screen, the store, the idle, timer and event tasks, the host itself.
# Measured in the emulator (emulate_app.py): 45.5 KB on an ESP32-C3 and 45.6 KB on an ESP32.
APP_START = 46 * 1024


def app_room(elf, chip, links):
    """The largest Lua heap one app can have on the device itself, in bytes: the RAM behind the static data (the linker's _heap_start to the end of the chip's data RAM), less what starts before the app, less what
    ew_solo_idf.c keeps for the link and as a floor, less the host's own buffers and an eighth for the allocator (ew_solo.c). The memory that is not next to the rest (RTC, the ESP32's first 6 KB) is not counted."""
    cfg = json.loads((elf.parent / "project_description.json").read_text(encoding="utf-8"))
    nm = subprocess.run([cfg["monitor_toolprefix"] + "nm", str(elf)], capture_output=True, text=True, check=True).stdout
    start = max(int(x.split()[0], 16) for x in nm.splitlines() if re.fullmatch(r"\w+ \w _heap_start(_high)?", x))
    soc = "".join(p.read_text(encoding="utf-8") for p in (Path(os.environ["IDF_PATH"]) / "components/soc" / chip).rglob("soc/soc.h"))
    end = int(re.search(r"#define\s+SOC_DIRAM_DRAM_HIGH\s+(0x[0-9a-fA-F]+)", soc).group(1), 16)
    cache = re.search(r"^CONFIG_CACHE_L2_CACHE_SIZE=(\w+)", (elf.parent / "sdkconfig").read_text(encoding="utf-8"), re.M)       # the P4 cuts it from the same RAM
    host = (ROOT / "firmware/idf/kit/components/ew_solo_idf/ew_solo_idf.c").read_text(encoding="utf-8")
    keep = {"wifi": "RESERVE_WIFI", "ble": "RESERVE_BLE", "ethernet": "RESERVE_ETH"}
    kept = sum(int(re.search(r"#define %s (\d\d+)u" % keep[x], host).group(1)) for x in links) + int(re.search(r"#define FLOOR (\d+)u", host).group(1))
    work = int(re.search(r"#define EW_SOLO_WORK (\d+)u", (ROOT / "firmware/ew_solo/ew_solo.h").read_text(encoding="utf-8")).group(1))
    return max(0, (end - start - (int(cache.group(1), 0) if cache else 0) - APP_START - kept - work) // 8 * 7)


def main(argv=None):
    a = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    a.add_argument("--out", type=os.path.abspath, default=str(ROOT / "build" / "matrix"))
    a.add_argument("--only", default="")
    a.add_argument("--jobs", type=int, default=3)
    a.add_argument("--json")
    a.add_argument("--list", action="store_true")
    o = a.parse_args(argv)
    todo = variants()
    if o.only:
        unknown = [x for x in o.only.split(",") if x not in todo]
        if unknown:
            a.error("no such variant: %s (there are: %s)" % (", ".join(unknown), ", ".join(todo)))
        todo = {k: todo[k] for k in o.only.split(",")}
    if o.list:
        print("\n".join(todo))
        return 0
    if not os.environ.get("IDF_PATH"):
        a.error("IDF_PATH is not set (source ESP-IDF's export.sh)")
    with cf.ThreadPoolExecutor(o.jobs) as pool:
        rows = list(pool.map(lambda kv: build(kv[0], kv[1], o.out), todo.items()))
    for r in rows:
        if r["ok"]:
            print("ok    %-18s image %7d of %7d (%2d%%)  static internal RAM %6d  stacks %s  %s  %4d s" % (
                r["name"], r["image"], r["slot"], 100 * r["image"] // r["slot"], r["static_ram"], ", ".join("%s %d/%d" % (x["task"], x["need"], x["stack"]) for x in r["stack"]), "  app %d KB" % r["app_kb"] if "app_kb" in r else "", r["seconds"]))
        else:
            print("FAIL  %-18s %s\n      %s" % (r["name"], r["log"], "\n      ".join(r["errors"])))
    if o.json:
        Path(o.json).write_text(json.dumps(rows, indent=1), encoding="utf-8")
    return 0 if all(r["ok"] for r in rows) else 1


if __name__ == "__main__":
    sys.exit(main())
