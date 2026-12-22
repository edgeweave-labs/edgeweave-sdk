#!/usr/bin/env python3
"""One app into the firmware of a small device: an app folder (app.toml and its Lua files) and the contract catalogue as one C file, for the host of one app (firmware/ew_solo).

  embed_app.py <app folder> <out.c>        without a folder ("-"): the catalogue alone, for a device whose app is installed from the Hub

The format is the one every app has on a device (runtime/embed_apps.py, runtime/app_manifest.py). The full reading of app.toml, with settings a person can change, widgets and icons, is the platform's
(hub/apphost.py load_app): those parts belong to a device with a system layer. This tool reads what an app on a small device uses, and refuses the rest by name instead of dropping it.
"""
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))

import contract  # noqa: E402
from runtime import app_manifest, embed_apps  # noqa: E402

TOP = {"id", "name", "version", "summary", "tags", "heap_kb", "needs", "settings"}
NEED = {"kind", "count", "optional", "where"}


class AppError(Exception):
    pass


def _only(d, known, where):
    extra = sorted(set(d) - known)
    if extra:
        raise AppError("%s: %s is not something a device without a system layer has; the platform's tools read it" % (where, ", ".join(extra)))


def load(folder):
    """The app of a folder, as runtime/embed_apps.py and runtime/app_manifest.py take it."""
    folder = Path(folder)
    raw = tomllib.loads((folder / "app.toml").read_text(encoding="utf-8"))
    _only(raw, TOP, "app.toml")
    kinds = contract.load()["capabilities"]
    needs = {}
    for name, n in raw.get("needs", {}).items():
        _only(n, NEED, "needs.%s" % name)
        if n.get("kind") not in kinds:
            raise AppError("needs.%s: the contract has no capability %r" % (name, n.get("kind")))
        if n.get("count", "one") not in ("one", "all"):
            raise AppError("needs.%s: count is \"one\" or \"all\"" % name)
        needs[name] = {"kind": n["kind"], "count": n.get("count", "one"), "optional": bool(n.get("optional", False)), "where": n.get("where", {})}
    settings = raw.get("settings", {})
    declared = sorted(k for k, v in settings.items() if isinstance(v, dict) and "kind" in v)
    if declared:
        raise AppError("settings.%s: a setting that a person changes needs the settings page of a system layer; give its value" % declared[0])
    heap = raw.get("heap_kb", 0)
    if isinstance(heap, bool) or not isinstance(heap, int) or heap < 0:
        raise AppError("heap_kb is a number of KB")
    files = {str(p.relative_to(folder)): p.read_bytes() for p in sorted(folder.rglob("*.lua"))}
    if "main.lua" not in files:
        raise AppError("%s has no main.lua" % folder)
    if len(files) >= app_manifest.FILES_MAX:
        raise AppError("%d files; an app has at most %d" % (len(files), app_manifest.FILES_MAX - 1))
    spec = {"id": raw["id"], "needs": needs, "settings": settings, "decls": {}, "ui": {"chrome": "full"}, "refresh": None, "version": raw.get("version")}
    return {"spec": spec, "name": raw.get("name", raw["id"]), "mark": "", "order": 0, "heap_kb": heap, "hidden": False, "system": False, "widget": None, "icon": None, "files": files}


def main(argv):
    if len(argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    try:
        apps = {} if argv[1] == "-" else {"app": load(argv[1])}
        text = embed_apps.generate(apps)
    except (AppError, app_manifest.ManifestError, OSError, KeyError) as e:
        print("embed_app: %s" % e, file=sys.stderr)
        return 1
    out = Path(argv[2])
    out.parent.mkdir(parents=True, exist_ok=True)
    if not out.exists() or out.read_text(encoding="utf-8") != text:
        out.write_text(text, encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
