"""Capability gating (docs/design/capability-gating.md), shared by the SDK's tests and a downstream repository's: compile the system layer for a board profile, as a build does
(the sources firmware/tools/gen_board.py lists for it, with the EW_CAP_* header), and read the symbols and strings of the result."""
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent          # the SDK (not tests.support's ROOT: a downstream repository's `tests` package may be the one that is imported)

GEN_BOARD = ROOT / "firmware" / "tools" / "gen_board.py"
PY = sys.executable
# every symbol and word that belongs to a gated capability: if a board does not declare it, none of these may be in what the board compiles
GATED = {
    "sys.overlay": {"symbols": ["ew_prov_overlay", "ew_overlay_open", "ew_overlay_close", "ew_overlay_turn_end", "ew_overlay_touch", "ew_overlay_key", "ew_overlay_side_key",
                                "ew_overlay_with_foreground", "ew_overlay_scene_elements", "ew_overlay_is_open", "ew_fg_start_overlay"], "strings": ["sys.overlay"]},
    "sys.inspect": {"symbols": ["ew_prov_inspect"], "strings": ["sys.inspect"]},
    "sys.capture": {"symbols": ["ew_prov_capture"], "strings": ["sys.capture"]},
    "audio.mic": {"symbols": ["ew_prov_mic", "ew_mic_step", "ew_mic_wait_ms", "ew_mic_drop"], "strings": ["audio.mic"]},
    "audio.speaker": {"symbols": ["ew_prov_speaker", "ew_speaker_step", "ew_speaker_wait_ms", "ew_speaker_drop"], "strings": ["audio.speaker"]},
    "camera.still": {"symbols": ["ew_prov_camera", "ew_camera_step", "ew_camera_wait_ms", "ew_camera_drop"], "strings": ["camera.still"]},
    "sys.debug": {"symbols": ["ew_mark_step", "ew_system_scene_drawn", "ew_system_scene_lift", "ew_usb_step", "ew_usb_calling", "ew_system_usb_rx", "ew_system_usb_tx", "ew_ud_feed"], "strings": ["usb.debug", "@ewq "]},
    "sense.motion": {"symbols": ["ew_prov_motion"], "strings": ["sense.motion"]},
}
# the blob store belongs to every capability that makes blobs (CAPGATE.toml lists blob.c under all of them): it is in the build when any is declared and in none otherwise
BLOB_KINDS = ("sys.capture", "audio.mic", "audio.speaker", "camera.still")
BLOB_SYMBOLS = ["ew_blob_new", "ew_blob_seal", "ew_blob_release", "ew_blob_session_end", "ew_bup_next", "ew_bup_reply", "ew_bup_scan", "ew_bup_begin"]


class Compiled:
    """The objects of one board's system layer: `sources` (file names), `defined` and `undefined` symbols, `strings`."""

    def __init__(self, tmp, sources, defined, undefined, strings, image_symbols):
        self.tmp, self.sources, self.defined, self.undefined, self.strings = tmp, sources, defined, undefined, strings
        self.image_symbols = image_symbols            # the dynamic symbol table of the linked image (every symbol it defines or needs)

    def mentions(self, symbol):
        return symbol in self.defined or symbol in self.undefined


def _run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if r.returncode != 0:
        raise RuntimeError("%s failed:\n%s%s" % (" ".join(str(c) for c in cmd[:3]), r.stdout, r.stderr))
    return r.stdout


def compile_system_layer(board_toml, work, extra_flags=()):
    """Generate the board's header, caps header and source list into `work`/gen, then compile every listed file of firmware/ew_system with -c (-Wall -Wextra -Werror).
    Returns a Compiled. Raises when a file does not compile."""
    work = Path(work)
    gen = work / "gen"
    gen.mkdir(parents=True, exist_ok=True)
    env_build = {"EDGEWEAVE_BUILD": str(work)}
    import os
    env = dict(os.environ, **env_build, PYTHONPATH=str(ROOT))
    _run([PY, str(ROOT / "contract" / "gen.py")], env=env, cwd=str(ROOT))                 # weave_contract.h into work/gen
    _run([PY, str(GEN_BOARD), str(board_toml), str(gen / "board_x.h")], env=env, cwd=str(ROOT))
    mk = (gen / "board_x_syssrc.mk").read_text(encoding="utf-8")
    files = re.search(r"^EW_SYS_SRC_x = (.*)$", mk, re.M).group(1).split()
    objs = []
    obj_dir = work / "obj"
    obj_dir.mkdir(exist_ok=True)
    inc = ["-I%s" % p for p in (ROOT / "firmware" / "node_core", ROOT / "scene", gen, ROOT / "deps" / "borrowlink" / "include", ROOT / "deps" / "borrowlink" / "adapters" / "common",
                                ROOT / "deps" / "molt" / "include", ROOT / "firmware" / "ew_system", ROOT / "firmware" / "ew_font", ROOT / "runtime", ROOT / "deps" / "lua" / "src")]
    for f in files:
        o = obj_dir / (Path(f).stem + ".o")
        _run(["cc", "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror", "-fPIC", "-c", "-DEW_CAPS_HEADER=\"board_x_caps.h\"", *inc, *extra_flags, f, "-o", str(o)])
        objs.append(str(o))
    defined, undefined = set(), set()
    for line in _run(["nm", "-P", *objs]).splitlines():
        parts = line.split()
        if len(parts) >= 2 and not line.endswith(":"):
            (undefined if parts[1] == "U" else defined).add(parts[0])
    strings = _run(["strings", "-a", *objs])
    image = work / "libsystem.so"                      # the board's system layer linked into one image (what the host build links into its binary)
    _run(["cc", "-shared", "-o", str(image), *objs])
    image_symbols = {line.split()[0] for line in _run(["nm", "-D", "-P", str(image)]).splitlines() if line.split()}
    return Compiled(work, [Path(f).name for f in files], defined, undefined, strings + _run(["strings", "-a", str(image)]), image_symbols)


def check_gated(testcase, compiled, declared):
    """For every gated capability: declared -> its provider is defined; not declared -> not one of its symbols or words is in the objects. The blob store follows `BLOB_KINDS`."""
    has_blob = any(k in declared for k in BLOB_KINDS)
    for sym in BLOB_SYMBOLS:
        if has_blob:
            testcase.assertIn(sym, compiled.defined, "a capability that makes blobs is declared but %s is not compiled" % sym)
        else:
            testcase.assertFalse(compiled.mentions(sym), "nothing that makes blobs is declared, yet %s is in the build" % sym)
            testcase.assertNotIn(sym, compiled.image_symbols)
    for kind, what in GATED.items():
        if kind in declared:
            testcase.assertTrue(any(s in compiled.defined for s in what["symbols"]), "%s is declared but not compiled" % kind)
            testcase.assertTrue(any(s in compiled.image_symbols for s in what["symbols"]), "%s is declared but not in the linked image" % kind)
        else:
            for sym in what["symbols"]:
                testcase.assertFalse(compiled.mentions(sym), "%s is not declared, yet the symbol %s is in the build" % (kind, sym))
                testcase.assertNotIn(sym, compiled.image_symbols, "%s is not declared, yet the symbol %s is in the linked image" % (kind, sym))
            for word in what["strings"]:
                testcase.assertNotIn(word, compiled.strings, "%s is not declared, yet the word %s is in the build" % (kind, word))


def temp_dir():
    return tempfile.mkdtemp(prefix="ew-capgate-", dir="/var/tmp")


def remove(path):
    shutil.rmtree(path, ignore_errors=True)
