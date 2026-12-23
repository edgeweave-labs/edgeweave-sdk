"""Board profile validation: `contract/board-profile.schema.json` interpreted with the standard library, plus the few rules
a schema cannot say. Format description for people: docs/reference/board-profile.md.

    problems = validate(data)                       # [] when the profile is fine
    data, problems = load_and_validate("x.toml")    # TOML syntax errors come back as a problem too

A problem is {"path": "pins.epd.busy", "code": "type", "params": {...}}. Paths are field paths (`capability[0].spec.width`);
the empty path is the file itself. `code` is a stable key and `params` are the values of the sentence; this module only says what is
wrong. The platform turns a problem into a sentence (i18n/boardtext.py: the catalog entry `board.problem.<code>` in i18n/en/boards.json
and i18n/zh-TW/boards.json), so every surface (CLI, workbench) says the same thing in the user's language.
"""
import json
import re
import tomllib
from pathlib import Path

from contract import chips

ROOT = Path(__file__).resolve().parent.parent
SCHEMA_PATH = ROOT / "contract" / "board-profile.schema.json"
STATUSES = ("draft", "verified")
CONFIDENCES = ("official", "tested", "inferred", "unknown")
DEFAULT_ENV = "edgeweave.env"                 # the secrets file of a board whose [device] does not name one
STRICT_KINDS = ("display.scene", "input.touch")      # the board is the only place that says the screen / touch size: all spec fields are required
_schema = None


def load_schema():
    global _schema
    if _schema is None:
        _schema = json.loads(SCHEMA_PATH.read_text(encoding="utf-8"))
    return _schema


def problem(path, code, **params):
    return {"path": path, "code": code, "params": params}


def _join(path, key):
    return "%s.%s" % (path, key) if path else str(key)


# ---------------------------------------------------------------- the schema interpreter

def _type_ok(t, v):
    if t == "object":
        return isinstance(v, dict)
    if t == "array":
        return isinstance(v, list)
    if t == "string":
        return isinstance(v, str)
    if t == "integer":
        return isinstance(v, int) and not isinstance(v, bool)
    if t == "number":
        return isinstance(v, (int, float)) and not isinstance(v, bool)
    if t == "boolean":
        return isinstance(v, bool)
    raise ValueError("unsupported schema type %r" % t)


def _resolve(node, root):
    while "$ref" in node:
        ref = node["$ref"]
        if not ref.startswith("#/"):
            raise ValueError("unsupported $ref %r" % ref)
        cur = root
        for part in ref[2:].split("/"):
            cur = cur[part]
        node = cur
    return node


def _pattern(p):
    """A pattern of the schema. Its `$` is the end of the text; the one of Python also matches before a line feed that ends the text, so "x" and "x\n" would both pass."""
    return re.compile(p[:-1] + r"\Z" if p.endswith("$") and not p.endswith(r"\$") else p)


def check_schema(value, node, root, path=""):
    """Problems of `value` against `node` (a subset of JSON Schema: see the schema's description)."""
    node = _resolve(node, root)
    out = []
    if "anyOf" in node:
        if any(not check_schema(value, sub, root, path) for sub in node["anyOf"]):
            return []
        kinds = sorted({_resolve(s, root).get("type", "value") for s in node["anyOf"]})
        return [problem(path, "bad_value", expected=" / ".join(kinds))]
    if "enum" in node and value not in node["enum"]:
        return [problem(path, "enum", allowed=", ".join(str(x) for x in node["enum"]), got=_short(value))]
    t = node.get("type")
    if t is not None and not _type_ok(t, value):
        return [problem(path, "type", expected=t, got=_kind_of(value))]
    if isinstance(value, str):
        if "minLength" in node and len(value) < node["minLength"]:
            out.append(problem(path, "too_short", min=node["minLength"]))
        if "maxLength" in node and len(value) > node["maxLength"]:
            out.append(problem(path, "too_long", max=node["maxLength"]))
        if "pattern" in node and not _pattern(node["pattern"]).search(value):
            out.append(problem(path, "pattern", pattern=node["pattern"], got=_short(value)))
    elif isinstance(value, (int, float)) and not isinstance(value, bool):
        if "minimum" in node and value < node["minimum"]:
            out.append(problem(path, "min", min=node["minimum"], got=value))
        if "maximum" in node and value > node["maximum"]:
            out.append(problem(path, "max", max=node["maximum"], got=value))
    elif isinstance(value, list):
        if "minItems" in node and len(value) < node["minItems"]:
            out.append(problem(path, "min_items", min=node["minItems"]))
        if "maxItems" in node and len(value) > node["maxItems"]:
            return out + [problem(path, "max_items", max=node["maxItems"], got=len(value))]
        if "items" in node:
            for i, v in enumerate(value):
                out += check_schema(v, node["items"], root, "%s[%d]" % (path, i))
    elif isinstance(value, dict):
        props, pats = node.get("properties", {}), node.get("patternProperties", {})
        for k in node.get("required", []):
            if k not in value:
                out.append(problem(_join(path, k), "required"))
        extra = node.get("additionalProperties", True)
        for k, v in value.items():
            if k in props:
                out += check_schema(v, props[k], root, _join(path, k))
                continue
            hit = [sub for pat, sub in pats.items() if _pattern(pat).search(k)]
            if hit:
                for sub in hit:
                    out += check_schema(v, sub, root, _join(path, k))
            elif extra is False:
                out.append(problem(_join(path, k), "unknown_key"))
            elif isinstance(extra, dict):
                out += check_schema(v, extra, root, _join(path, k))
    return out


def _kind_of(v):
    return {dict: "object", list: "array", str: "string", bool: "boolean", int: "integer", float: "number"}.get(type(v), type(v).__name__)


def _short(v, n=40):
    s = str(v)
    return s if len(s) <= n else s[:n - 1] + "…"


# ---------------------------------------------------------------- the rules a schema cannot say

def _capability_rules(data, contract_=None):
    import contract as contract_module
    c = contract_ or contract_module.load()
    ck = contract_module.checker()
    from contract.types import split_optional
    out, seen = [], {}
    for i, cap in enumerate(data.get("capability") or []):
        if not isinstance(cap, dict):
            continue
        base = "capability[%d]" % i
        cid, kind = cap.get("id"), cap.get("kind")
        if isinstance(cid, str):
            if cid in seen:
                out.append(problem(base + ".id", "duplicate_capability", id=cid, first="capability[%d]" % seen[cid]))
            seen.setdefault(cid, i)
        if not isinstance(kind, str):
            continue
        cdef = c["capabilities"].get(kind)
        if cdef is None or kind.startswith("hub."):
            out.append(problem(base + ".kind", "unknown_kind", kind=kind))
            continue
        if "system_elements" in cap and kind != "display.scene":
            out.append(problem(base + ".system_elements", "system_elements_only_for_screen", kind=kind))
        spec = cap.get("spec", {})
        if not isinstance(spec, dict):
            continue                                # the schema already said it
        fields = cdef.get("spec", {})
        for k, v in spec.items():
            if k not in fields:
                out.append(problem("%s.spec.%s" % (base, k), "unknown_spec_field", kind=kind))
                continue
            try:
                ck.check(fields[k], v)
            except ValueError:
                out.append(problem("%s.spec.%s" % (base, k), "bad_spec_value", expected=_type_word(split_optional(fields[k])[0]), got=_short(v)))
        for field, code, params in ck.limits(kind, spec):
            out.append(problem("%s.spec.%s" % (base, field), code, **params))
        if kind in STRICT_KINDS:
            for k, t in fields.items():
                if k not in spec and not split_optional(t)[1]:
                    out.append(problem("%s.spec.%s" % (base, k), "required"))
    return out


_CONTRACT_WORDS = {"int": "integer", "float": "number", "text": "string", "bool": "boolean"}


def _type_word(t):
    """A contract type string as the words of board.type.* ("int" -> integer, "list<text>" -> array); other types (enums, named types) stay."""
    if t in _CONTRACT_WORDS:
        return _CONTRACT_WORDS[t]
    if t.startswith("list<"):
        return "array"
    if t.startswith("map<"):
        return "object"
    return t


def validate(data, contract_=None):
    """Every problem of a parsed profile (a dict). [] means: it is a valid profile."""
    if not isinstance(data, dict):
        return [problem("", "type", expected="object", got=_kind_of(data))]
    out = check_schema(data, load_schema(), load_schema())
    out += _capability_rules(data, contract_)
    if data.get("status") == "verified" and data.get("todo"):
        out.append(problem("status", "verified_with_todo", count=len(data["todo"])))
    out += _consistency(data)
    out += _chip_rules(data)
    return out


def _chip_rules(data):
    """What the profile says about memory, links and console against what the chip has (contract/chips.toml). A chip this SDK does not know is a problem only for a board that is flashed: a model for the
    simulator may be ahead of the firmware."""
    chip = data.get("chip")
    if not isinstance(chip, str) or not chips.is_firmware(chip):
        return []
    if not chips.known(chip):
        return [problem("chip", "unknown_chip", chip=_short(chip), known=", ".join(sorted(chips.load())))] if isinstance(data.get("device"), dict) else []
    c = chips.load()[chip]
    fw = data.get("firmware") if isinstance(data.get("firmware"), dict) else {}
    no = lambda path, what: problem(path, "not_on_chip", chip=c["name"], what=what)
    out = []
    if isinstance(data.get("psram_mb"), int) and data["psram_mb"] > 0 and not c["psram"]:
        out.append(no("psram_mb", "PSRAM"))
    elif fw.get("psram") in ("quad", "octal", "hex") and fw["psram"] not in c["psram"]:
        out.append(no("firmware.psram", "%s PSRAM" % fw["psram"]))
    for i, link in enumerate(fw["links"] if isinstance(fw.get("links"), list) else []):
        if link in ("wifi", "ethernet", "ble") and link not in c["links"]:
            out.append(no("firmware.links[%d]" % i, link))
    if fw.get("console") in ("usb_serial_jtag", "usb_otg") and fw["console"].replace("usb_", "", 1) not in c["usb"]:
        out.append(no("firmware.console", fw["console"]))
    if fw.get("apps") == "one" and not c["app_kb"]:
        out.append(no("firmware.apps", "memory for an app without PSRAM"))
    return out


def _consistency(data):
    out = []
    for key in ("todo",):
        v = data.get(key)
        if isinstance(v, list) and len(set(x for x in v if isinstance(x, str))) != len([x for x in v if isinstance(x, str)]):
            out.append(problem(key, "duplicate_entries"))
    if isinstance(data.get("device"), dict) and not (isinstance(data.get("flash_mb"), int) and data["flash_mb"] > 0):
        out.append(problem("device", "device_needs_flash"))            # the flash check of `weave device flash` reads flash_mb
    todo = data.get("todo") if isinstance(data.get("todo"), list) else []
    for i, c in enumerate(data.get("conflicts") if isinstance(data.get("conflicts"), list) else []):
        if isinstance(c, dict) and isinstance(c.get("field"), str) and c["field"] not in todo:
            out.append(problem("conflicts[%d].field" % i, "conflict_not_in_todo", field=c["field"]))
    return out


# ---------------------------------------------------------------- loading and describing

def parse_toml(text):
    """(data, problems): a TOML syntax error is reported as a problem, not raised."""
    try:
        return tomllib.loads(text), []
    except tomllib.TOMLDecodeError as e:
        return None, [problem("", "toml_syntax", detail=str(e))]
    except (ValueError, RecursionError) as e:
        return None, [problem("", "toml_syntax", detail=str(e))]


def load_and_validate(path):
    """(data or None, problems) for a file. An unreadable file is a problem (`unreadable`), not an exception."""
    try:
        raw = Path(path).read_bytes()
        text = raw.decode("utf-8")
    except (OSError, UnicodeDecodeError) as e:
        return None, [problem("", "unreadable", detail=str(e))]
    data, probs = parse_toml(text)
    if probs:
        return None, probs
    return data, validate(data)


def effective_status(data, origin):
    """draft or verified. An explicit `status` always wins. Without it: models of the platform and of plugins are maintained
    with the code and count as verified; a model in my models (or anywhere else) counts as a draft until someone says otherwise."""
    st = data.get("status")
    if st in STATUSES:
        return st
    return "verified" if origin == "builtin" or str(origin).startswith(("plugin:", "pack:")) else "draft"


def device_info(data):
    """The `[device]` table of a parsed profile as the platform's `weave device` commands use it, or None for a board without one (a simulated or a host board).
    {key, board (the model id), chip, flash_bytes (flash_mb in bytes), mac_prefix, env, reset_after, rescue} and, when the table has it, usb_by_id.
    One reader for every tool, so the field names exist in one place: contract/board-profile.schema.json."""
    dev = data.get("device") if isinstance(data, dict) else None
    if not isinstance(dev, dict) or not isinstance(dev.get("key"), str):
        return None
    info = {"key": dev["key"], "board": data.get("id"), "chip": data.get("chip"),
            "flash_bytes": int(data.get("flash_mb") or 0) * 1024 * 1024,
            "mac_prefix": dev.get("mac_prefix"), "env": dev.get("env", DEFAULT_ENV),
            "reset_after": dev.get("reset_after", "hard_reset"), "rescue": bool(dev.get("rescue", False))}
    if dev.get("usb_by_id"):
        info["usb_by_id"] = dev["usb_by_id"]
    return info
