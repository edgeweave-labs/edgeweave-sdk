#!/usr/bin/env python3
"""boards/<id>.toml → 韌體用的 C 標頭（node_board）。板子資料只有 boards/*.toml 那一份；韌體不另外寫第二份。

用法：gen_board.py <板子 id 或 .toml 路徑> <輸出的 .h> [--also-declare kind,kind] [--build]
--build：多寫出建置要用的檔案（sdkconfig、分區表、容量、腳位、CMake；見 board_build.py），晶片做不到的一律拒絕。firmware/idf/kit 的專案用它；自己維護 sdkconfig 的板子不受影響。
--also-declare：只給模擬主機建置用：把板子沒有宣告、但系統層自己提供的能力（CAPGATE.toml 裡的種類）也算進 EW_CAP_* 與原始檔清單，例如板子還沒有麥克風的驅動、
模擬主機用一個假的錄音來源驗證整條路（audio.mic）。板子標頭本身不變、不對 Hub 宣告任何東西；真正的韌體建置不帶這個選項。
只收韌體做得到的能力（見 FW_METHODS）；板子描述裡有韌體不會做的能力（例如 raster.text）就拒絕，不靜默略過。
每個能力的 spec 先用契約檢查過，再編成 CBOR；數據點的名稱與順序取自契約（Hub 與模擬節點用同一個順序分配 topic）。

Capability gating (docs/design/capability-gating.md): next to <out>.h (board_<key>.h) it writes
  board_<key>_caps.h        `#define EW_CAP_<KIND> 1` for every capability the board declares (sys.overlay -> EW_CAP_SYS_OVERLAY); the system layer includes it through -DEW_CAPS_HEADER
  board_<key>_syssrc.mk     EW_SYS_SRC_<key>: the source files of the SDK's system layer this board needs (every file of firmware/ew_system except the ones that belong to a capability the board does not declare)
  board_<key>_syssrc.cmake  the same list as an ESP-IDF variable (EW_SYS_SDK_SRCS)
A kind that only the system layer provides (it is listed in firmware/ew_system/CAPGATE.toml and has no entry in FW_METHODS) is declared like any other capability but never announced to the Hub.
"""
import os
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import board_build  # noqa: E402
import contract  # noqa: E402
from contract import cbor  # noqa: E402


def sdk_version():
    """這份 SDK 的版別：repo 的 git 短雜湊（編譯時這台韌體實際用的 SDK 就是它）；讀不到寫 unknown。
    宣告在 manifest 的 sdk_version（選填），Hub 只記錄不用於門禁，能力仍以宣告清單為準。"""
    import subprocess
    try:
        r = subprocess.run(["git", "-C", str(ROOT), "rev-parse", "--short=12", "HEAD"],
                             capture_output=True, text=True, timeout=10)
        sha = r.stdout.strip()
        if r.returncode == 0 and sha:
            return sha
    except Exception:
        pass
    return "unknown"

# 韌體（firmware/node_core）實作了哪些方法；其餘的能力種類只有資料點或沒有方法。
# What node_core can serve, not what a device announces: the manifest leaves out what the platform gives no callback for on this boot (node_core.c method_declared, cap_declared).
FW_METHODS = {
    "display.scene": ["show", "snapshot"],
    "display.backlight": ["set", "get", "off", "idle", "wake"],
    "input.button": [],
    "input.touch": ["calibration_get", "calibration_set", "calibration_reset"],
    "sense.temperature": [],
    "sense.humidity": [],
    "sense.battery": [],
    "actuator.led": ["set"],
    "audio.tone": ["play"],
    "audio.mic": ["start", "read", "stop"],
    "audio.speaker": ["play", "chunk", "stop", "set_volume"],
    "node.sleep": ["hint", "status", "hold", "settled"],
    "sys.firmware": ["status", "begin", "chunk", "finish", "abort", "restart", "rescue", "last_crash", "ack_crash", "trial_log", "ack_trial_log"],
    "sys.log": ["tail"],
    "sys.debug": ["status", "enable", "disable", "log", "ack_log"],   # Debug Mode（node_core 分派；狀態與 flash 由平台 hook 給，見 node_core.h 的 debug_*）
    "sys.clock": ["now"],
    "ui.widget": ["publish", "clear"],        # list／get／place／reset 只給裝置自己的系統 app，不經網路
    "sys.install": ["list", "status", "begin", "chunk", "commit", "abort", "remove", "rollback"],   # Hub 推送安裝（firmware/ew_system/install.c，經 ext_call）
}


CAPGATE = ROOT / "firmware" / "ew_system" / "CAPGATE.toml"


def capgate():
    """The registry of firmware/ew_system/CAPGATE.toml: {kind: [source file names]}. A file listed there is compiled only for a board that declares the kind."""
    with open(CAPGATE, "rb") as f:
        raw = tomllib.load(f)
    return {k: list(v["sources"]) for k, v in raw.get("capability", {}).items()}


def cap_macro(kind):
    """sys.overlay -> EW_CAP_SYS_OVERLAY"""
    return "EW_CAP_" + "".join(ch if ch.isalnum() else "_" for ch in kind).upper()


def board_path(ref, extra_dirs=()):
    """A board profile file, or a board id: boards/<id>.toml of this repository, then `board.toml`/`<id>.toml` in each directory of `extra_dirs`
    and of EDGEWEAVE_BOARD_DIRS (os.pathsep separated; a board pack is a directory with a board.toml)."""
    p = Path(ref)
    if p.is_file():
        return p
    dirs = [ROOT / "boards"] + [Path(d) for d in extra_dirs] + [Path(d) for d in os.environ.get("EDGEWEAVE_BOARD_DIRS", "").split(os.pathsep) if d]
    for d in dirs:
        for q in (d / (ref + ".toml"), d / "board.toml"):
            if q.is_file():
                if q.name != "board.toml" or tomllib.loads(q.read_text(encoding="utf-8")).get("id") == ref:
                    return q
    raise SystemExit("board profile not found: %s (looked in %s)" % (ref, ", ".join(str(d) for d in dirs)))


def load_board(ref, extra_dirs=()):
    with open(board_path(ref, extra_dirs), "rb") as f:
        b = tomllib.load(f)
    for k in ("id", "capability"):
        if k not in b:
            raise SystemExit("board profile lacks %s" % k)
    return b


def cstr(s):
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def generate(board_ref, extra_dirs=()):
    c = contract.load()
    ck = contract.checker()
    b = load_board(board_ref, extra_dirs)
    out = ["/* 由 firmware/tools/gen_board.py 從 boards/%s.toml 產生，不要手改。 */" % b["id"],
           "#include \"node_core.h\"", ""]
    descs, screen, system_elements = [], None, 0
    gated = capgate()
    n_desc = 0
    for d in b["capability"]:
        kind = d["kind"]
        if kind in gated and kind not in FW_METHODS:        # a kind of the system layer only: declared by the board (EW_CAP_*), never announced to the Hub
            if not c["capabilities"][kind].get("local"):
                raise SystemExit("%s is listed in CAPGATE.toml, so the contract has to say `local = true` for it" % kind)
            continue
        i = n_desc
        n_desc += 1
        if kind not in FW_METHODS:
            raise SystemExit("韌體還不會做 %s（板子 %s 的能力 %s）：先在 firmware/node_core 實作，再加進 gen_board.py 的 FW_METHODS" % (kind, b["id"], d["id"]))
        cdef = c["capabilities"][kind]
        spec = ck.fields(cdef["spec"], dict(d.get("spec", {})), "%s.spec" % d["id"])
        blob = cbor.dumps(spec)
        methods = FW_METHODS[kind]
        for m in methods:
            if m not in cdef["methods"]:
                raise SystemExit("契約的 %s 沒有方法 %s" % (kind, m))
        data = list(cdef["data"])
        out.append("static const uint8_t CAP%d_SPEC[] = {%s};" % (i, ", ".join("0x%02x" % x for x in blob)))
        out.append("static const char *const CAP%d_DATA[] = {%s};" % (i, ", ".join(cstr(x) for x in data) or "NULL"))
        out.append("static const char *const CAP%d_METHODS[] = {%s};" % (i, ", ".join(cstr(x) for x in methods) or "NULL"))
        descs.append("    {%s, %s, CAP%d_SPEC, sizeof(CAP%d_SPEC), CAP%d_DATA, %d, CAP%d_METHODS, %d}" % (
            cstr(d["id"]), cstr(kind), i, i, i, len(data), i, len(methods)))
        if kind == "display.scene":
            if screen is not None:
                raise SystemExit("韌體目前只支援一個螢幕")
            screen = (d["id"], spec)
            system_elements = int(d.get("system_elements", 0))
        out.append("")
    sid, sp = screen or (None, {"width": 0, "height": 0, "palette": [], "font_tiers": [], "max_elements": 0, "max_mask_bytes": 0})      # no screen: the node runs without a framebuffer (node_core.c has_screen)
    out.append("static const node_cap_desc EDGEWEAVE_CAPS[] = {\n%s};" % ",\n".join(descs))
    # node_init refuses a board with more announced capabilities than NODE_MAX_CAPS, and what the device does then is to log a line and sleep, every time. The number is the node core's and a product
    # may set it, so it is not known here; it is known where this header is compiled, and a board that does not fit does not compile.
    out.append("typedef char edgeweave_board_announces_no_more_than_NODE_MAX_CAPS[(%du <= NODE_MAX_CAPS) ? 1 : -1];" % len(descs))
    out.append("static const char *const EDGEWEAVE_PALETTE[] = {%s};" % (", ".join(cstr(x) for x in sp["palette"]) or "NULL"))
    out.append("static const char *const EDGEWEAVE_TIERS[] = {%s};" % (", ".join(cstr(x) for x in sp["font_tiers"]) or "NULL"))
    out.append("static const node_board EDGEWEAVE_BOARD = {")
    out.append("    %s," % cstr(b["id"]))
    out.append("    EDGEWEAVE_CAPS, %d," % len(descs))
    out.append("    {%d, %d, EDGEWEAVE_PALETTE, %d, EDGEWEAVE_TIERS, %d, %d, %d, %d},   /* max_elements: what the node renders = the app-visible %d + the system's own %d (board.toml system_elements) */" % (
        sp["width"], sp["height"], len(sp["palette"]), len(sp["font_tiers"]), sp["max_elements"] + system_elements, sp["max_mask_bytes"],
        sp.get("max_image_bytes", 0), sp["max_elements"], system_elements))
    out.append("    %s," % (cstr(sid) if sid else "NULL"))
    out.append("    %d," % (1 if sp.get("emissive") else 0))
    out.append("    %d," % int(sp.get("ghost_low") or 0))
    out.append("    %d," % int(sp.get("ghost_hard") or 0))
    out.append("    %d," % (1 if sp.get("partial_clean") else 0))
    out.append("    %d," % int(sp.get("partial_area_pct") or 0))
    out.append("    %d," % (1 if sp.get("clean_fast") else 0))
    out.append("    %s," % cstr(sdk_version()))   # Manifest.sdk_version：編譯時 SDK 版別，Hub 只記錄（契約演進：選用欄位）
    out.append("    %d" % (1 if board_build.picture_bytes(b) else 0))          # keeps_picture: the same answer as the fbstore partition and EW_HAS_FBSTORE
    out.append("};")
    out.append("#define EDGEWEAVE_FB_BYTES %d" % (sp["width"] * sp["height"]))
    scan = b.get("i2c_scan", [])
    if scan:  # 開機 I2C 掃描清單（腳位只在 boards/*.toml 有一份，韌體不另寫）
        for e in scan:
            for k in ("name", "sda", "scl"):
                if k not in e:
                    raise SystemExit("板子 %s 的 [[i2c_scan]] 缺少 %s" % (b["id"], k))
        out.append("#define EDGEWEAVE_I2C_SCAN_LIST { %s }" % ", ".join(
            "{%s, %d, %d}" % (cstr(e["name"]), int(e["sda"]), int(e["scl"])) for e in scan))
        out.append("#define EDGEWEAVE_I2C_SCAN_COUNT %d" % len(scan))
    return "\n".join(out) + "\n"


SYS_DIR = ROOT / "firmware" / "ew_system"


def declared_kinds(board_ref, extra_dirs=()):
    """The kinds a board declares, in the order of its profile (each once)."""
    seen = []
    for d in load_board(board_ref, extra_dirs)["capability"]:
        if d["kind"] not in seen:
            seen.append(d["kind"])
    return seen


def system_sources(kinds):
    """The files of the SDK's system layer (firmware/ew_system/*.c, by name) a board that declares `kinds` compiles: every file, except those that belong
    to a capability of CAPGATE.toml that the board does not declare. A file listed under two capabilities is compiled when either is declared."""
    gated = capgate()
    held_back = set()
    for kind, files in gated.items():
        if kind not in kinds:
            held_back.update(files)
    for kind, files in gated.items():
        if kind in kinds:
            held_back.difference_update(files)
    for files in gated.values():
        for f in files:
            if not (SYS_DIR / f).is_file():
                raise SystemExit("CAPGATE.toml lists %s, which is not in firmware/ew_system" % f)
    return sorted(p.name for p in SYS_DIR.glob("*.c") if p.name not in held_back)


def generate_caps(kinds):
    """board_<key>_caps.h: the one macro per declared capability that the system layer's `#if` reads."""
    out = ["/* Generated by firmware/tools/gen_board.py from the board profile: the capabilities the board declares. Do not edit. */",
           "#ifndef EW_BOARD_CAPS_H", "#define EW_BOARD_CAPS_H", ""]
    out += ["#define %s 1" % cap_macro(k) for k in kinds]
    out += ["", "#endif", ""]
    return "\n".join(out)


def generate_syssrc(kinds, key):
    files = system_sources(kinds)
    mk = ["# Generated by firmware/tools/gen_board.py: the SDK's system-layer sources of this board (capabilities: %s). Do not edit." % (", ".join(kinds) or "none"),
          "EW_SYS_SRC_%s = %s" % (key, " ".join(str(SYS_DIR / f) for f in files)), ""]
    cm = ["# Generated by firmware/tools/gen_board.py: the SDK's system-layer sources of this board. Do not edit.",
          "set(EW_SYS_SDK_SRCS %s)" % " ".join('"%s"' % (SYS_DIR / f) for f in files), ""]
    return "\n".join(mk), "\n".join(cm)


def write_if_changed(path, text):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.exists() or path.read_text(encoding="utf-8") != text:
        path.write_text(text, encoding="utf-8")
    else:
        path.touch()


def main(argv):
    argv = list(argv)
    also = []
    if "--also-declare" in argv:
        i = argv.index("--also-declare")
        also = [k for k in argv[i + 1].split(",") if k] if i + 1 < len(argv) else []
        del argv[i:i + 2]
    build = "--build" in argv
    if build:
        argv.remove("--build")
    if len(argv) != 3:
        raise SystemExit(__doc__)
    board = load_board(argv[1])
    try:
        board_build.check_kinds(board, [k for k in capgate() if k not in FW_METHODS])
    except board_build.Refused as e:
        raise SystemExit("gen_board: %s" % e)
    text = generate(argv[1])
    out = Path(argv[2])
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(text, encoding="utf-8")
    stem = out.with_suffix("")
    kinds = declared_kinds(argv[1])
    gated = capgate()
    for k in also:
        if k not in gated:
            raise SystemExit("--also-declare: %s is not a kind of the system layer (firmware/ew_system/CAPGATE.toml)" % k)
        if k not in kinds:
            kinds.append(k)
    key = stem.name[len("board_"):] if stem.name.startswith("board_") else stem.name
    mk, cm = generate_syssrc(kinds, key)
    write_if_changed(str(stem) + "_caps.h", generate_caps(kinds))
    write_if_changed(str(stem) + "_syssrc.mk", mk)
    write_if_changed(str(stem) + "_syssrc.cmake", cm)
    if build:
        try:
            made = board_build.files(board, stem, key)
        except board_build.Refused as e:
            raise SystemExit("gen_board: %s: %s" % (board["id"], e))
        for name, content in made.items():
            write_if_changed(name, content)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
