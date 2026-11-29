#!/usr/bin/env python3
"""ram_budget.py: does the internal RAM have room for the BLE stack when it starts? Checked at build time, on the build's own sdkconfig and the linked image.

Why this exists (Metalio v0.2.31, 2026-11-27): NimBLE's host takes its memory with bt_osi_mem_malloc, which ends in assert(mem != NULL). With CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_INTERNAL every pool of the
host comes out of the internal RAM, and on a board whose internal RAM is busy (Wi-Fi, lwIP, the system layer, the screen) the first allocation that failed (ble_gatts_start) aborted the whole device.
No test on the host sees it: the simulator has no heap that runs out. And the firmware itself can only refuse when it knows the need (component ew_ble_gatt checks it before it starts), so the
numbers have to be right in the first place: this tool is the other half, it fails the build when the need that the sdkconfig implies does not fit what the product says the heap has.

How it works. The need is the one of the component (firmware/idf/common/ew_ble_gatt/include/ew_ble_budget.h: the host's pools from the NimBLE options of the sdkconfig, where the allocation mode puts them,
the controller's and NimBLE's own internal objects, the room that must stay free): this tool compiles a few lines of C against that header and runs them, so there is one formula and the header owns it.
The availability is the product's statement (the configuration below), not a guess of this tool: the highest internal free RAM at the moment BLE can start, with where the number comes from. A statement
that nobody has measured is marked "estimate" and the tool says so every time it runs. The image gives the static part (IRAM, DRAM data and bss, how much of the internal RAM the firmware already holds
before the heap starts) for the report; it is not part of the verdict.

Configuration (TOML), owned by the product:

    [ble]
    internal_free_kb = 80                  # internal RAM free at the moment BLE starts, worst case (a window that opens while Wi-Fi and the screen are up)
    source = "estimate: ..."               # where the number comes from; starts with "measured" once a board has been read (the log line `ble started: internal A -> B free` of ew_ble_gatt)
    keep_kb = 0                            # extra room to keep free after the start (0 = the component's EW_BLE_KEEP_INTERNAL)
    floor_kb = 60                          # the lowest the internal heap may fall to with everything running (the plan: 60 KB), only reported

Other things of the product that hold internal RAM (a modem's tasks and receive ring, an audio path, a camera) are declared one by one, so that their sum is not a surprise at the first merge:

    [[consumer]]
    name = "cell"                          # who
    kb = 8                                 # whole kilobytes, rounded up: the internal RAM it holds while it holds it
    when = "standing"                      # "standing" (from the boot on) or "in-use" (only while something uses it)
    with_ble = "always"                    # "always": it can hold its RAM when BLE starts, so the tool takes it off what BLE finds. "never": code makes the two exclusive (below)
    excluded_by = "idf/main/x.cpp:fn"      # only with "never": the file and the function that really keep the two from happening together (not a convention); the file has to exist and name the function,
                                           # and a test of the product has to run it. A consumer that stands from the boot on cannot be "never"
    source = "estimate: ..."               # how the number was got; "measured..." once a board has been read

The verdict: the "always" consumers' kb come off internal_free_kb before the BLE need is compared with it, and each consumer is listed. Reported next to it: the lowest water mark with EVERY consumer there at
once (internal_free_kb minus all of them, "never" ones included, the BLE stack itself aside: that is the verdict's part) against floor_kb. A product without [[consumer]] behaves as before.
The exit code is 0 when the need fits, 1 when it does not, 2 when the input is not usable (a consumer that is not written as above included)."""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

try:
    import tomllib
except ImportError:  # pragma: no cover: Python < 3.11
    tomllib = None

HERE = Path(__file__).resolve().parent
BUDGET_H = HERE.parent / "idf" / "common" / "ew_ble_gatt" / "include"

POOL_KEYS = [
    ("msys1_count", "CONFIG_BT_NIMBLE_MSYS_1_BLOCK_COUNT"), ("msys1_size", "CONFIG_BT_NIMBLE_MSYS_1_BLOCK_SIZE"),
    ("msys2_count", "CONFIG_BT_NIMBLE_MSYS_2_BLOCK_COUNT"), ("msys2_size", "CONFIG_BT_NIMBLE_MSYS_2_BLOCK_SIZE"),
    ("acl_count", "CONFIG_BT_NIMBLE_TRANSPORT_ACL_FROM_LL_COUNT"), ("acl_size", "CONFIG_BT_NIMBLE_TRANSPORT_ACL_SIZE"),
    ("evt_count", "CONFIG_BT_NIMBLE_TRANSPORT_EVT_COUNT"), ("evt_size", "CONFIG_BT_NIMBLE_TRANSPORT_EVT_SIZE"),
    ("evt_discard_count", "CONFIG_BT_NIMBLE_TRANSPORT_EVT_DISCARD_COUNT"),
]
SECTIONS = (".iram0.vectors", ".iram0.text", ".dram0.data", ".dram0.bss")


class Unusable(Exception):
    pass


def read_sdkconfig(path):
    cfg = {}
    for line in Path(path).read_text(encoding="utf-8", errors="replace").splitlines():
        m = re.match(r"^(CONFIG_[A-Za-z0-9_]+)=(.*)$", line.strip())
        if m:
            cfg[m.group(1)] = m.group(2).strip('"')
    return cfg


CONSUMER_KEYS = {"name", "kb", "when", "with_ble", "excluded_by", "source"}


def read_consumers(conf, root):
    """[[consumer]] tables, checked: nothing is guessed, a table that is not complete is a refusal (Unusable)."""
    raw = conf.get("consumer", [])
    if not isinstance(raw, list) or any(not isinstance(c, dict) for c in raw):
        raise Unusable("[[consumer]] has to be an array of tables")
    out, names = [], set()
    for i, c in enumerate(raw):
        where = "[[consumer]] #%d" % (i + 1)
        extra = sorted(set(c) - CONSUMER_KEYS)
        if extra:
            raise Unusable("%s: unknown key %s (known: %s)" % (where, ", ".join(extra), ", ".join(sorted(CONSUMER_KEYS))))
        name = c.get("name")
        if not isinstance(name, str) or not name.strip():
            raise Unusable("%s needs a name" % where)
        where = "[[consumer]] %s" % name
        if name in names:
            raise Unusable("%s: the name is used twice" % where)
        names.add(name)
        kb = c.get("kb")
        if isinstance(kb, bool) or not isinstance(kb, int) or kb <= 0:
            raise Unusable("%s: kb has to be a whole number of kilobytes above zero (rounded up)" % where)
        if c.get("when") not in ("standing", "in-use"):
            raise Unusable('%s: when has to be "standing" or "in-use"' % where)
        if c.get("with_ble") not in ("always", "never"):
            raise Unusable('%s: with_ble has to be "always" or "never"' % where)
        if not isinstance(c.get("source"), str) or not c["source"].strip():
            raise Unusable("%s: needs a source (how the number was got: estimate: ... or measured ...)" % where)
        by = c.get("excluded_by")
        if c["with_ble"] == "never":
            if c["when"] == "standing":
                raise Unusable('%s: a standing consumer is there when BLE starts: with_ble cannot be "never"' % where)
            if not isinstance(by, str) or by.count(":") != 1 or not all(x.strip() for x in by.split(":")):
                raise Unusable('%s: with_ble = "never" needs excluded_by = "<file>:<function>", the code that really keeps the two apart' % where)
            path, func = (x.strip() for x in by.split(":"))
            f = Path(root) / path
            if not f.is_file():
                raise Unusable("%s: excluded_by names %s, which is not a file under %s" % (where, path, root))
            if not re.search(r"\b%s\b" % re.escape(func), f.read_text(encoding="utf-8", errors="replace")):
                raise Unusable("%s: excluded_by names %s, and %s does not have it" % (where, func, path))
        elif by is not None:
            raise Unusable('%s: excluded_by is only for with_ble = "never"' % where)
        out.append({"name": name, "kb": kb, "when": c["when"], "with_ble": c["with_ble"], "excluded_by": by, "source": c["source"].strip()})
    return out


def need_from_header(cfg, keep_kb):
    """The component's own formula (ew_ble_budget.h), run on this sdkconfig's NimBLE options."""
    cc = shutil.which("cc") or shutil.which("gcc")
    if cc is None:
        raise Unusable("no C compiler on the host: the need is computed by the component's header")
    vals = []
    for field, key in POOL_KEYS:
        if key not in cfg:
            raise Unusable("%s is not in the sdkconfig (NimBLE is not configured?)" % key)
        vals.append("p.%s = %s;" % (field, int(cfg[key])))
    external = 1 if cfg.get("CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL") == "y" else 0
    src = ('#include <stdio.h>\n#include "ew_ble_budget.h"\nint main(void){ew_ble_pools p; ew_ble_need n; %s n = ew_ble_need_calc(&p, %d, %du);\n'
           'printf("%%zu %%zu %%zu\\n", n.host, n.need_internal, n.need_external); return 0;}\n') % (" ".join(vals), external, keep_kb * 1024)
    with tempfile.TemporaryDirectory() as tmp:
        c, exe = Path(tmp) / "need.c", Path(tmp) / "need"
        c.write_text(src)
        r = subprocess.run([cc, "-std=c11", "-Wall", "-I", str(BUDGET_H), str(c), "-o", str(exe)], capture_output=True, text=True)
        if r.returncode != 0:
            raise Unusable("the need helper did not compile:\n" + r.stderr)
        out = subprocess.run([str(exe)], capture_output=True, text=True).stdout.split()
    return {"host": int(out[0]), "internal": int(out[1]), "external": int(out[2]), "host_external": bool(external)}


def static_sizes(elf, objdump):
    r = subprocess.run([objdump, "-h", str(elf)], capture_output=True, text=True)
    if r.returncode != 0:
        raise Unusable("objdump -h failed: " + r.stderr.strip())
    sizes = {}
    for line in r.stdout.splitlines():
        f = line.split()
        if len(f) >= 3 and f[1] in SECTIONS:
            sizes[f[1]] = int(f[2], 16)
    return sizes


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--config", required=True)
    ap.add_argument("--sdkconfig", required=True)
    ap.add_argument("--elf")
    ap.add_argument("--objdump", default="objdump")
    ap.add_argument("--root", help="where the files named by excluded_by are (default: the folder above the one with the config)")
    a = ap.parse_args(argv)
    try:
        if tomllib is None:
            raise Unusable("Python 3.11 or newer is needed (tomllib)")
        conf = tomllib.loads(Path(a.config).read_text(encoding="utf-8"))
        ble = conf.get("ble")
        if not isinstance(ble, dict) or "internal_free_kb" not in ble or not str(ble.get("source", "")).strip():
            raise Unusable("[ble] needs internal_free_kb and a source (where the number comes from)")
        cfg = read_sdkconfig(a.sdkconfig)
        if cfg.get("CONFIG_BT_NIMBLE_ENABLED") != "y":
            print("ram_budget: NimBLE is not enabled in this image: nothing to check")
            return 0
        consumers = read_consumers(conf, a.root or Path(a.config).resolve().parent.parent)
        need = need_from_header(cfg, int(ble.get("keep_kb", 0)))
        statics = static_sizes(a.elf, a.objdump) if a.elf else {}
    except Unusable as e:
        print("ram_budget: %s" % e, file=sys.stderr)
        return 2
    stated = int(ble["internal_free_kb"]) * 1024
    held = sum(c["kb"] for c in consumers if c["with_ble"] == "always") * 1024      # what the consumers that can be there when BLE starts already hold
    have = stated - held
    kb = lambda n: "%.1f KB" % (n / 1024.0)
    est = not str(ble["source"]).strip().lower().startswith("measured")
    print("ram_budget: BLE start, internal RAM")
    print("  host memory (pools and tables) %s, placed in %s (CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_%s)" % (kb(need["host"]), "PSRAM" if need["host_external"] else "internal RAM", "EXTERNAL" if need["host_external"] else "INTERNAL/other"))
    print("  needs internal %s (controller + NimBLE objects + room to keep%s), PSRAM %s" % (kb(need["internal"]), " + the host's pools" if not need["host_external"] else "", kb(need["external"])))
    print("  the product says %s are free when BLE starts (%s%s)" % (kb(stated), "ESTIMATE, not measured: " if est else "", ble["source"]))
    if consumers:
        print("  other holders of internal RAM (%d):" % len(consumers))
        for c in consumers:
            e = not c["source"].lower().startswith("measured")
            print("    %-10s %3d KB  %-8s with BLE: %-6s%s  (%s%s)" % (c["name"], c["kb"], c["when"], c["with_ble"], " by " + c["excluded_by"] if c["excluded_by"] else "", "ESTIMATE: " if e else "", c["source"]))
        print("  taken off before the BLE start (with_ble = always): %s; BLE finds %s" % (kb(held), kb(have)))
        low = stated - sum(c["kb"] for c in consumers) * 1024
        if "floor_kb" in ble:
            fl = int(ble["floor_kb"]) * 1024
            print("  lowest water with every holder there at once (the BLE stack aside): %s; the plan's floor is %s: %s" % (kb(low), kb(fl), "above it by " + kb(low - fl) if low >= fl else "BELOW it by " + kb(fl - low) + " (reported, not a failure)"))
        else:
            print("  lowest water with every holder there at once (the BLE stack aside): %s" % kb(low))
    if statics:
        print("  static in the image: " + ", ".join("%s %s" % (s, kb(statics[s])) for s in SECTIONS if s in statics))
    keep = int(ble.get("keep_kb", 0)) * 1024 or 16384
    print("  free after the start: %s (the room to keep is %s)%s" % (kb(have - (need["internal"] - keep)), kb(keep), "" if "floor_kb" not in ble else "; the plan's floor with everything running is %d KB" % int(ble["floor_kb"])))
    if need["internal"] > have:
        print("ram_budget: FAILED: the stack needs %s of internal RAM and the product has %s when BLE starts (%s short)%s." % (kb(need["internal"]), kb(have), kb(need["internal"] - have), " after %s that the other holders keep" % kb(held) if held else ""), file=sys.stderr)
        if held:
            print("  The fix is in the use, not in the numbers: move what can go to PSRAM (stacks, buffers) or shrink to what was measured; internal_free_kb, keep_kb and floor_kb are not for passing the check.", file=sys.stderr)
        if not need["host_external"]:
            print("  The host's pools (%s) are in the internal RAM: CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL puts them in PSRAM (the board has it: CONFIG_SPIRAM)." % kb(need["host"]), file=sys.stderr)
        return 1
    print("ram_budget: ok (%s of room)" % kb(have - need["internal"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
