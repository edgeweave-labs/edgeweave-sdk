"""The model library: list, read, import and verify board profiles. One implementation for `weave board ...` and the workbench.

Folders (plugins/sources.board_sources): the platform's boards/ ("builtin"), each plugin's ("plugin:<id>") and my models
(the `boards_dir` setting, "mine"). The first folder that has a model id wins; the same id further down is "shadowed".
Only "my models" are ever written; an import always lands there, as a draft.
"""
import os
import re
import tempfile
import urllib.parse
from pathlib import Path

import plugins
from contract import boardprofile as bp
from plugins import sources

MAX_BYTES = 256 * 1024
SAFE_ID = re.compile(r"^[a-z0-9][a-z0-9._-]*$")


class LibraryError(Exception):
    """A refusal with a stable `code` (catalog key board.err.<code>), `params` for the sentence and, for an invalid profile,
    the `problems` (boardprofile problems)."""

    def __init__(self, code, problems=None, **params):
        super().__init__(code)
        self.code, self.problems, self.params = code, problems or [], params

    def to_dict(self, lang="en"):
        import i18n
        return {"code": self.code, "message": i18n.t("board.err." + self.code, lang, **self.params),
                "problems": bp.explain_all(self.problems, lang)}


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


def list_models():
    """Every model file of every folder, in precedence order. Each entry:
    id, name, chip, origin, path, status (draft/verified), todo_count, source, revision, revision_uncertain, valid, problem_count, shadowed (a model of
    the same id from an earlier folder wins), shadowed_by (that origin), screen (screen_of), capability_kinds."""
    out, first = [], {}
    for folder, origin in sources.board_sources():
        for path in sorted(folder.glob("*.toml")):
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


def origin_of(path):
    """The origin ("builtin", "plugin:<id>", "mine") of the folder a file lies in; None for a file somewhere else."""
    parent = Path(path).resolve().parent
    for folder, origin in sources.board_sources():
        if folder.resolve() == parent:
            return origin
    return None


def find_model(model_id):
    """(entry, data, problems) of the winning model of this id; raises LibraryError('not_found')."""
    for e in list_models():
        if e["id"] == model_id and not e["shadowed"]:
            data, problems = bp.load_and_validate(e["path"])
            return e, data or {}, problems
    raise LibraryError("not_found", id=model_id)


# ---------------------------------------------------------------- editing TOML text without losing comments

_TABLE = re.compile(r"^\s*\[")


def set_top_level(text, key, value_toml):
    """Set a top-level `key = <value_toml>` in TOML text: replace the line (its trailing comment stays), or add the line after the
    last top-level line. The caller checks the result by parsing it."""
    lines = text.split("\n")
    end = next((i for i, l in enumerate(lines) if _TABLE.match(l)), len(lines))
    pat = re.compile(r"^(\s*%s\s*=\s*)(\"(?:[^\"\\]|\\.)*\"|'[^']*'|[^#\n]*?)(\s*(?:#.*)?)$" % re.escape(key))
    for i in range(end):
        m = pat.match(lines[i])
        if m:
            lines[i] = m.group(1) + value_toml + (m.group(3) if m.group(3).strip() else "")
            return "\n".join(lines)
    at = end
    while at > 0 and (not lines[at - 1].strip() or lines[at - 1].lstrip().startswith("#")):
        at -= 1
    lines.insert(at, "%s = %s" % (key, value_toml))
    return "\n".join(lines)


def _edited(text, key, value, toml_value):
    new = set_top_level(text, key, toml_value)
    data, problems = bp.parse_toml(new)
    if problems or data.get(key) != value:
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


def import_text(text, model_id=None, force=False, trust_status=False):
    """Validate `text` and save it into my models as a draft. Returns {id, path, status, todo_count, replaced}.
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
    if mid != data["id"]:
        text = _edited(text, "id", mid, _quote(mid))
    for e in list_models():
        if e["id"] == mid and e["origin"] != sources.MINE and not e["shadowed"]:
            raise LibraryError("id_taken", id=mid, origin=e["origin"])
    dest = plugins.boards_dir() / (mid + ".toml")
    exists = dest.exists()
    if exists and not force:
        raise LibraryError("exists", id=mid)
    keep = trust_status and data.get("status") == "verified" and not data.get("todo")
    status = "verified" if keep else "draft"
    text = _edited(text, "status", status, _quote(status))
    _write(dest, text if text.endswith("\n") else text + "\n")
    return {"id": mid, "path": str(dest), "status": status, "todo_count": len(data.get("todo") or []), "replaced": exists}


def verify(model_id):
    """Mark one of my models verified: it must validate and have nothing left in `todo`. Returns {id, path, status}."""
    e, data, problems = find_model(model_id)
    if e["origin"] != sources.MINE:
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


# ---------------------------------------------------------------- fetching a model file from a link

def fetch_text(url, check=None, getter=None):
    """The text behind an http(s) link: public addresses only (cli/fetch.check_url, every redirect again), 15 s, 256 KB.
    Nothing from the file is executed. `check` and `getter` are for tests."""
    import http.client
    from cli import fetch
    check = check or fetch.check_url
    cur = url
    for _ in range(fetch.MAX_REDIRECTS + 1):
        try:
            host, port, addrs = check(cur)
        except fetch.FetchError:
            raise LibraryError("url_refused") from None
        try:
            conn, resp = (getter or fetch._get)(cur, host, port, addrs[0])
        except (OSError, http.client.HTTPException) as e:
            raise LibraryError("url_failed", detail=str(e)) from None
        try:
            if resp.status in (301, 302, 303, 307, 308):
                loc = resp.getheader("Location")
                if not loc:
                    raise LibraryError("url_failed", detail="redirect without Location")
                cur = urllib.parse.urljoin(cur, loc)
                continue
            if resp.status != 200:
                raise LibraryError("url_failed", detail="HTTP %d" % resp.status)
            cl = resp.getheader("Content-Length")
            if cl and cl.isdigit() and int(cl) > MAX_BYTES:
                raise LibraryError("too_big", kb=MAX_BYTES // 1024)
            data = resp.read(MAX_BYTES + 1)
            if len(data) > MAX_BYTES:
                raise LibraryError("too_big", kb=MAX_BYTES // 1024)
            return data.decode("utf-8", "replace") if isinstance(data, bytes) else data
        except (OSError, http.client.HTTPException) as e:
            raise LibraryError("url_failed", detail=str(e)) from None
        finally:
            conn.close()
    raise LibraryError("url_failed", detail="too many redirects")
