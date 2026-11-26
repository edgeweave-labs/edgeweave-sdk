#!/usr/bin/env python3
"""boards/<id>.toml → 韌體用的 C 標頭（node_board）。板子資料只有 boards/*.toml 那一份；韌體不另外寫第二份。

用法：gen_board.py <板子 id 或 .toml 路徑> <輸出的 .h>
只收韌體做得到的能力（見 FW_METHODS）；板子描述裡有韌體不會做的能力（例如 raster.text）就拒絕，不靜默略過。
每個能力的 spec 先用契約檢查過，再編成 CBOR；數據點的名稱與順序取自契約（Hub 與模擬節點用同一個順序分配 topic）。
"""
import os
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(ROOT))

import contract  # noqa: E402
from contract import cbor  # noqa: E402

# 韌體（firmware/node_core）實作了哪些方法；其餘的能力種類只有資料點或沒有方法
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
    "node.sleep": ["hint", "status", "hold", "settled"],
    "sys.firmware": ["status", "begin", "chunk", "finish", "abort", "restart", "rescue", "last_crash", "ack_crash"],
    "sys.log": ["tail"],
    "sys.clock": ["now"],
    "ui.widget": ["publish", "clear"],        # list／get／place／reset 只給裝置自己的系統 app，不經網路
    "sys.install": ["list", "status", "begin", "chunk", "commit", "abort", "remove", "rollback"],   # Hub 推送安裝（firmware/ew_system/install.c，經 ext_call）
}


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
    descs, screen = [], None
    for i, d in enumerate(b["capability"]):
        kind = d["kind"]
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
        out.append("")
    if screen is None:
        raise SystemExit("板子 %s 沒有 display.scene" % b["id"])
    sid, sp = screen
    out.append("static const node_cap_desc EDGEWEAVE_CAPS[] = {\n%s};" % ",\n".join(descs))
    out.append("static const char *const EDGEWEAVE_PALETTE[] = {%s};" % ", ".join(cstr(x) for x in sp["palette"]))
    out.append("static const char *const EDGEWEAVE_TIERS[] = {%s};" % ", ".join(cstr(x) for x in sp["font_tiers"]))
    out.append("static const node_board EDGEWEAVE_BOARD = {")
    out.append("    %s," % cstr(b["id"]))
    out.append("    EDGEWEAVE_CAPS, %d," % len(descs))
    out.append("    {%d, %d, EDGEWEAVE_PALETTE, %d, EDGEWEAVE_TIERS, %d, %d, %d, %d}," % (
        sp["width"], sp["height"], len(sp["palette"]), len(sp["font_tiers"]), sp["max_elements"], sp["max_mask_bytes"],
        sp.get("max_image_bytes", 0)))
    out.append("    %s," % cstr(sid))
    out.append("    %d," % (1 if sp.get("emissive") else 0))
    out.append("    %d," % int(sp.get("ghost_low") or 0))
    out.append("    %d," % int(sp.get("ghost_hard") or 0))
    out.append("    %d," % (1 if sp.get("partial_clean") else 0))
    out.append("    %d," % int(sp.get("partial_area_pct") or 0))
    out.append("    %d" % (1 if sp.get("clean_fast") else 0))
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


def main(argv):
    if len(argv) != 3:
        raise SystemExit(__doc__)
    text = generate(argv[1])
    Path(argv[2]).parent.mkdir(parents=True, exist_ok=True)
    Path(argv[2]).write_text(text, encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
