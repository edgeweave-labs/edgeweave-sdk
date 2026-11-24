"""The compiled manifest of an app: the one file a device reads to know an app (`app.cbor` next to the app's files).

The device never reads `app.toml`: parsing it is the job of the platform's loader (hub/apphost.py `load_app`, which also validates), and the result is written
once, here, in a form the device's C parser (firmware/ew_system/appcat.c) reads without a TOML parser and without decoding a PNG. The built-in system apps
(runtime/embed_apps.py) and the apps on the SD card or in the internal storage go through the same bytes and the same C parser: there is one loader.

The input is the app dictionary the platform's loader builds (tools/embed_sysapps.py and hub/apppack.py): spec (id, needs, settings, decls, widget, ui, refresh,
version), name, mark, order, heap_kb, hidden, system, widget, icon (288 bytes or None). `files` is every file that ships with the app except the manifest
({path: bytes}); the manifest lists them with size and sha256, so an install can verify each one, and a device can tell which files an app owns.
The output is deterministic: the same input gives byte-identical output.

Keys (a map; unknown keys are skipped by the device, so a later version can add fields):
  v 1, id, name, mark, order, system, hidden, heap (bytes; 0 = system default), version (shown to people), rev (the version id of the app source, e.g. a commit; "" for
  a built-in app or a hand-made copy), settings (the values map, as the app reads it from weave.settings), needs [{n name, k kind, all, opt, where (map)}],
  decls [{key, label, unit, kind, opts, def_i, min, max, step, max_len, def_s}], widget {sizes (bit 1 small, 2 wide), pass}, chrome (0 full, 1 bare, 2 fullscreen),
  refresh {min, max}, icon (bytes), files [{p path, n size, h sha256 hex}].
"""
import hashlib
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

from contract import cbor  # noqa: E402

VERSION = 1
APP_ID_MAX = 27               # EW_APP_ID_MAX - 1: the id is a folder name and a key on the device
MANIFEST_MAX = 12288          # the device reads at most this many bytes (appcat.c EW_MANIFEST_MAX)
FILES_MAX = 16                # files of one package (firmware/ew_system/install.c EW_INST_MAX_FILES)
PACKAGE_MAX = 1048576         # bytes of one package (EW_INST_MAX_BYTES)
CHROME = {"full": 0, "bare": 1, "fullscreen": 2}
WIDGET = {"small": 1, "wide": 2}


class ManifestError(Exception):
    pass


def sha256_hex(data):
    return hashlib.sha256(data).hexdigest()


def manifest(a, files=None, rev=""):
    """The manifest bytes of the app `a` (see the module doc). `files` = {relative path: bytes} of what ships next to the manifest."""
    s = a["spec"]
    if len(s["id"]) > APP_ID_MAX:
        raise ManifestError("app id %s is longer than %d characters (the device keeps ids in 28 bytes)" % (s["id"], APP_ID_MAX))
    w = a.get("widget") or {"sizes": [], "pass": False}
    rf = s.get("refresh") or {}
    needs = []
    for name, n in s["needs"].items():
        item = {"n": name, "k": n["kind"], "all": n["count"] == "all", "opt": bool(n["optional"])}
        if n["where"]:
            item["where"] = n["where"]
        needs.append(item)
    decls = []
    for key, d in s["decls"].items():
        item = {"key": key, "label": d["label"], "unit": d.get("unit", ""), "kind": d["kind"]}
        if d["kind"] == "choice":
            item["opts"] = list(d["options"])
            item["def_i"] = d["options"].index(d["default"])
        elif d["kind"] == "toggle":
            item["def_i"] = 1 if d["default"] else 0
        elif d["kind"] == "number":
            item.update({"def_i": d["default"], "min": d["min"], "max": d["max"], "step": d["step"]})
        else:
            item.update({"def_s": d["default"], "max_len": d["max_len"]})
        decls.append(item)
    listing = [{"p": p, "n": len(data), "h": sha256_hex(data)} for p, data in sorted((files or {}).items())]
    m = {"v": VERSION, "id": s["id"], "name": a["name"], "mark": a["mark"], "order": a["order"], "system": bool(a["system"]),
         "hidden": bool(a["hidden"]), "heap": a["heap_kb"] * 1024, "version": s.get("version") or "", "rev": rev or "",
         "settings": s["settings"], "needs": needs, "decls": decls,
         "widget": {"sizes": sum(WIDGET[x] for x in w["sizes"]), "pass": bool(w["pass"])},
         "chrome": CHROME[s["ui"]["chrome"]]}
    if rf:
        m["refresh"] = {"min": rf.get("min_seconds", 0), "max": rf.get("max_seconds", 0)}
    if a.get("icon"):
        m["icon"] = bytes(a["icon"])
    m["files"] = listing
    raw = cbor.dumps(m)
    if len(raw) > MANIFEST_MAX:
        raise ManifestError("the manifest of %s is %d bytes; the device reads at most %d" % (s["id"], len(raw), MANIFEST_MAX))
    return raw
