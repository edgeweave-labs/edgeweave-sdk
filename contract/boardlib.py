"""The model library: list, read, import and verify board profiles. One implementation for `weave board ...` and the workbench.

Where to look is the caller's business: every function that reads takes `folders`, a list of (folder, origin) in precedence order.
The platform passes its boards/ ("builtin"), each board pack's ("pack:<name>", the name of the pack's folder), each plugin's ("plugin:<id>") and my models ("mine"); plugins/library.py binds these
functions to the platform's folders. The first folder that has a model id wins; the same id further down is "shadowed".
Only "my models" are ever written (`mine_dir`, given to import_text); an import always lands there, as a draft.
This module does not import the platform: refusals carry a code and parameters, the platform words them (i18n/boardtext.py).
"""
import itertools
import os
import re
import tomllib
import tempfile
from pathlib import Path

from contract import boardprofile as bp

BUILTIN, MINE = "builtin", "mine"                      # origin names of the platform's own folder and of my models
MAX_BYTES = 256 * 1024
SAFE_ID = re.compile(r"[a-z0-9][a-z0-9._-]*\Z")


class LibraryError(Exception):
    """A refusal with a stable `code` (the platform's catalog key board.err.<code>), `params` for the sentence and, for an invalid
    profile, the `problems` (boardprofile problems)."""

    def __init__(self, code, problems=None, **params):
        super().__init__(code)
        self.code, self.problems, self.params = code, problems or [], params


def _short(text, n=140):
    text = " ".join(str(text or "").split())
    return text if len(text) <= n else text[:n - 1] + "…"


def screen_of(data):
    """{width, height, colors (palette size), palette, refresh, sleepy, emissive} of the first display.scene, or None."""
    for cap in data.get("capability") or []:
        if isinstance(cap, dict) and cap.get("kind") == "display.scene" and isinstance(cap.get("spec"), dict):
            sp = cap["spec"]
            pal = sp.get("palette") if isinstance(sp.get("palette"), list) else []
            return {"width": sp.get("width"), "height": sp.get("height"), "colors": len(pal), "palette": pal,
                    "refresh": sp.get("refresh"), "sleepy": bool(sp.get("sleepy")), "emissive": bool(sp.get("emissive"))}
    return None


def revision_uncertain(data):
    """True when the hardware revision of a profile is not certain: it is missing, it is listed in `todo`, or its source only guessed it."""
    rev = data.get("revision")
    if not isinstance(rev, str) or not rev:
        return True
    if "revision" in (data.get("todo") or []):
        return True
    src = (data.get("sources") or {}).get("revision")
    return isinstance(src, dict) and src.get("confidence", "unknown") in ("unknown", "inferred")


def board_files(folder, origin=None):
    """The board profile files of a folder. A **board pack** (a folder with a `board.toml`, one board per repository) is that one file;
    any other folder (the platform's boards/, a plugin's) holds one `<id>.toml` per board, and so does the folder of my models, whatever a file there is called."""
    folder = Path(folder)
    one = folder / "board.toml"
    if origin != MINE and one.is_file():
        return [one]
    return sorted(folder.glob("*.toml")) if folder.is_dir() else []


def file_for(folder, board_id, origin=None):
    """The profile file of `board_id` in a folder (a pack matches by the id inside its board.toml), or None."""
    for path in board_files(folder, origin):
        if path.name == "board.toml":
            try:
                if tomllib.loads(path.read_text(encoding="utf-8")).get("id") == board_id:
                    return path
            except (OSError, tomllib.TOMLDecodeError):
                continue
        elif path.stem == board_id:
            return path
    return None


def list_models(folders):
    """Every model file of every folder (`folders`: [(folder, origin)]), in precedence order. Each entry:
    id, name, chip, origin, path, status (draft/verified), todo_count, source, revision, revision_uncertain, valid, problem_count, shadowed (a model of
    the same id from an earlier folder wins), shadowed_by (that origin), screen (screen_of), capability_kinds."""
    out, first = [], {}
    for folder, origin in folders:
        for path in board_files(folder, origin):
            data, problems = bp.load_and_validate(path)
            d = data if isinstance(data, dict) else {}
            mid = d.get("id") if isinstance(d.get("id"), str) else path.stem
            entry = {"id": mid, "name": d.get("name") if isinstance(d.get("name"), str) else mid, "chip": d.get("chip", ""),
                     "origin": origin, "path": str(path), "valid": not problems, "problem_count": len(problems),
                     "status": bp.effective_status(d, origin), "todo_count": len(d["todo"]) if isinstance(d.get("todo"), list) else 0,
                     "source": _short(d.get("source", "")), "revision": d.get("revision", ""), "revision_uncertain": revision_uncertain(d), "shadowed": False, "shadowed_by": None,
                     "screen": screen_of(d), "capability_kinds": [c.get("kind") for c in d.get("capability") or [] if isinstance(c, dict)]}
            if mid in first:
                entry["shadowed"], entry["shadowed_by"] = True, first[mid]
            else:
                first[mid] = origin
            out.append(entry)
    return out


def origin_of(path, folders):
    """The origin ("builtin", "pack:<name>", "plugin:<id>", "mine") of the folder a file lies in; None for a file somewhere else."""
    parent = Path(path).resolve().parent
    for folder, origin in folders:
        if Path(folder).resolve() == parent:
            return origin
    return None


def find_model(model_id, folders):
    """(entry, data, problems) of the winning model of this id; raises LibraryError('not_found')."""
    for e in list_models(folders):
        if e["id"] == model_id and not e["shadowed"]:
            data, problems = bp.load_and_validate(e["path"])
            return e, data or {}, problems
    raise LibraryError("not_found", id=model_id)


# ---------------------------------------------------------------- editing TOML text without losing comments

_TABLE = re.compile(r"\s*\[")
_STRING = re.compile(r"\"(?:[^\"\\]|\\.)*\"|'[^']*'")
LOOKS = 8                    # how many lines may look like one key before the first table: one is the key, the others are in texts


def set_top_level(text, key, value_toml):
    """Set a top-level `key = <value_toml>` in TOML text: replace the line (its trailing comment stays), or add the line after the
    last top-level line. The result says what the text said and nothing else than this key has changed; LibraryError('edit_failed') when no line does that.

    A line that looks like the key may be part of a multi-line string, and replacing it there moves the end of that string: what was text becomes fields. So every edit is read
    back and compared as a whole, and the first one that changes only this key is taken."""
    old, _ = bp.parse_toml(text)
    want, _ = bp.parse_toml("%s = %s" % (key, value_toml))
    if old is not None and want is not None:
        for new in _edits(text, key, value_toml):
            if bp.parse_toml(new)[0] == {**old, **want}:
                return new
    raise LibraryError("edit_failed", key=key)


def _edits(text, key, value_toml):
    """The places where the key may go: a line that looks like it, behind the last top-level line, the very beginning (always top level). The text is a stranger's: whoever tries these reads the
    whole of it again each time, so there are at most LOOKS lines of the first kind, and what is asked of a line takes a time that grows with its length and not with its square."""
    lines = text.split("\n")
    end = next((i for i, l in enumerate(lines) if _TABLE.match(l)), len(lines))
    pat = re.compile(r"\s*%s\s*=\s*" % re.escape(key))
    looks = ((i, m) for i, m in ((i, pat.match(lines[i])) for i in range(end)) if m)
    for i, m in itertools.islice(looks, LOOKS):
        yield "\n".join(lines[:i] + [m.group() + value_toml + _comment(lines[i][m.end():])] + lines[i + 1:])
    at = end
    while at > 0 and (not lines[at - 1].strip() or lines[at - 1].lstrip().startswith("#")):
        at -= 1
    for i in (at, 0):
        yield "\n".join(lines[:i] + ["%s = %s" % (key, value_toml)] + lines[i:])


def _comment(rest):
    """The comment behind a value on the same line, with the blanks in front of it, or nothing."""
    m = _STRING.match(rest)
    at = rest.find("#", m.end() if m else 0)
    return rest[len(rest[:at].rstrip()):] if at >= 0 else ""


def _edited(text, key, value, toml_value):
    new = set_top_level(text, key, toml_value)
    if bp.parse_toml(new)[0].get(key) != value:
        raise LibraryError("edit_failed", key=key)
    return new


def _quote(s):
    return '"%s"' % s.replace("\\", "\\\\").replace('"', '\\"')


def _write(path, text):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(prefix=".board-", suffix=".tmp", dir=str(path.parent))
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(text)
        os.replace(tmp, path)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


# ---------------------------------------------------------------- import / verify

def check_text(text):
    """(data, problems) of uploaded text; raises LibraryError('too_big' / 'not_text')."""
    if isinstance(text, bytes):
        try:
            text = text.decode("utf-8")
        except UnicodeDecodeError:
            raise LibraryError("not_text") from None
    if len(text.encode("utf-8")) > MAX_BYTES:
        raise LibraryError("too_big", kb=MAX_BYTES // 1024)
    data, problems = bp.parse_toml(text)
    if problems:
        return None, problems
    return data, bp.validate(data)


def import_text(text, folders, mine_dir, model_id=None, force=False, trust_status=False):
    """Validate `text` and save it into `mine_dir` (my models) as a draft; `folders` are the folders that already have models (the id must be free there). Returns {id, path, status, todo_count, replaced}.
    Refuses: an invalid profile, an id of a platform/plugin model, an existing id of mine (unless force), an unsafe id.
    `status`: always saved as draft, except when the file says verified, validates and has no todo and `trust_status` is true."""
    if isinstance(text, bytes):
        text = text.decode("utf-8", "replace")
    data, problems = check_text(text)
    if problems:
        raise LibraryError("invalid", problems)
    mid = model_id if model_id else data["id"]
    if not SAFE_ID.match(mid) or len(mid) > 64:
        raise LibraryError("bad_id", id=mid)
    if mid == "board":                                   # board.toml makes a folder a pack (board_files)
        raise LibraryError("reserved_id", id=mid)
    if mid != data["id"]:
        text = _edited(text, "id", mid, _quote(mid))
    for e in list_models(folders):
        if e["id"] == mid and e["origin"] != MINE and not e["shadowed"]:
            raise LibraryError("id_taken", id=mid, origin=e["origin"])
    dest = Path(mine_dir) / (mid + ".toml")
    exists = dest.exists()
    if exists and not force:
        raise LibraryError("exists", id=mid)
    keep = trust_status and data.get("status") == "verified" and not data.get("todo")
    status = "verified" if keep else "draft"
    text = _edited(text, "status", status, _quote(status))
    problems = check_text(text)[1]                       # the last word is about the text that is saved, not the one that came in
    if problems:
        raise LibraryError("invalid", problems)
    _write(dest, text if text.endswith("\n") else text + "\n")
    return {"id": mid, "path": str(dest), "status": status, "todo_count": len(data.get("todo") or []), "replaced": exists}


def verify(model_id, folders):
    """Mark one of my models verified: it must validate and have nothing left in `todo`. Returns {id, path, status}."""
    e, data, problems = find_model(model_id, folders)
    if e["origin"] != MINE:
        raise LibraryError("verify_not_mine", id=model_id)
    if problems:
        raise LibraryError("invalid", problems)
    if data.get("todo"):
        raise LibraryError("verify_has_todo", id=model_id, count=len(data["todo"]))
    path = Path(e["path"])
    text = path.read_text(encoding="utf-8")
    new = _edited(text, "status", "verified", _quote("verified"))
    _write(path, new if new.endswith("\n") else new + "\n")
    return {"id": model_id, "path": str(path), "status": "verified"}
