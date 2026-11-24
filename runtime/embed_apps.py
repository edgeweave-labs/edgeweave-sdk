"""把裝置端系統 app（firmware/sysapps/<id>/）與契約目錄嵌成一份 C 檔（sysapps_table.c），編進韌體映像。

這支只管「嵌入格式」：給它已經讀好、驗證過的 app（見 generate 的說明），產生 C 檔。它不認識平台：讀 app.toml 與驗證
（和 Hub 上的 app 同一份規則，hub/apphost.py 的 load_app）由平台的 tools/embed_sysapps.py 做，那支才是建置時呼叫的指令列入口。
app 的欄位（平台讀好之後交進來）：spec（id、needs、settings、decls、widget、ui、refresh）、name、mark、order、heap_kb、hidden、system、widget、files、icon
（icon：48×48、1 bit 的 288 位元組點陣或 None；由平台的 tools/appicon.py 從 app.toml 的 icon 轉好）。
輸出同時帶「契約目錄」：每個能力種類的數據點名稱與方法的參數名稱（裝置端的 init 訊息要照契約的順序給 weave.lua），
以及契約裡型別是 bytes 的欄位名稱（Lua 字串一律編成 bytes，送進節點前要把其他欄位轉回 text）。
產生是決定性的：同樣的輸入、逐位元組相同的輸出。
"""
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

import contract  # noqa: E402
from contract import cbor  # noqa: E402


class EmbedError(Exception):
    pass


def bytes_field_names(c):
    """契約裡型別含 bytes 的欄位名稱。同一個名字在別處是 text 就是歧義（C 端只看欄位名稱），直接報錯。"""
    is_bytes, not_bytes = set(), set()

    def note(fields):
        for name, ty in fields.items():
            ty = str(ty)
            if "bytes" in ty:
                is_bytes.add(name)
            elif not ty.startswith("any") and not ty.startswith("map<int"):   # any 與內部協定的整數鍵 map 不挑型別
                not_bytes.add(name)

    wire = {"AuthHello", "AuthChallenge", "AuthResponse", "Manifest", "CapDecl", "DirNode", "Directory", "RpcRequest", "RpcReply"}
    for tn, t in c["types"].items():
        if tn not in wire:
            note(t)
    for k in c["capabilities"].values():
        note(k["spec"])
        for m in k["methods"].values():
            note(m["args"])
            note(m["result"])
    clash = is_bytes & not_bytes
    if clash:
        raise EmbedError("契約裡這些欄位名稱同時是 bytes 與別的型別，裝置端的文字轉換會搞混：%s" % ", ".join(sorted(clash)))
    return sorted(is_bytes)


def cstr(s):
    out = ['"']
    for ch in s.encode("utf-8"):
        if ch in (0x22, 0x5C):
            out.append("\\" + chr(ch))
        elif 0x20 <= ch < 0x7F and ch != 0x3F:
            out.append(chr(ch))
        else:
            out.append("\\%03o" % ch)
    out.append('"')
    return "".join(out)


def carray(name, data):
    body = ",".join(str(b) for b in data) if data else "0"
    return "static const uint8_t %s[] = {%s};" % (name, body)


def emit_decls(o, ident, decls):
    """宣告式設定 → C 的 ew_setting_decl 陣列（sd_<id>）。choice 的預設存編號，text 的預設存字串。"""
    if not decls:
        return 0
    rows = []
    for j, (key, d) in enumerate(decls.items()):
        kind = d["kind"]
        opts, nopts, def_i, mn, mx, st, def_s, max_len = "NULL", 0, 0, 0, 0, 0, '""', 0
        if kind == "choice":
            o.append("static const char *const so_%s_%d[] = {%s};" % (ident, j, ", ".join(cstr(x) for x in d["options"])))
            opts, nopts, def_i = "so_%s_%d" % (ident, j), len(d["options"]), d["options"].index(d["default"])
        elif kind == "toggle":
            def_i = 1 if d["default"] else 0
        elif kind == "number":
            mn, mx, st, def_i = d["min"], d["max"], d["step"], d["default"]
        else:
            def_s, max_len = cstr(d["default"]), d["max_len"]
        rows.append("{%s, %s, %s, EW_SET_%s, %d, %d, %s, %d, %d, %d, %d, %s}" % (
            cstr(key), cstr(d["label"]), cstr(d.get("unit", "")), kind.upper(), nopts, max_len, opts, def_i, mn, mx, st, def_s))
    o.append("static const ew_setting_decl sd_%s[] = {%s};" % (ident, ", ".join(rows)))
    return len(decls)


def generate(apps, c=None):
    """The C text for `apps` ({id: app dict}, see above) and the contract `c` (default: contract.load())."""
    c = c or contract.load()
    order = sorted(apps.values(), key=lambda a: (a["order"], a["spec"]["id"]))
    o = ["/* 由 runtime/embed_apps.py 產生，不要手改：裝置端系統 app 與契約目錄。 */",
         '#include "ew_apps.h"', ""]
    # ---- 契約目錄
    for kind, k in sorted(c["capabilities"].items()):
        ident = kind.replace(".", "_")
        data = list(k["data"])
        o.append("static const char *const cd_%s[] = {%s};" % (ident, ", ".join(cstr(x) for x in data) if data else "NULL"))
        mrefs = []
        for mn, m in k["methods"].items():
            args = list(m["args"])
            o.append("static const char *const ca_%s_%s[] = {%s};" % (ident, mn, ", ".join(cstr(x) for x in args) if args else "NULL"))
            mrefs.append("{%s, ca_%s_%s, %d}" % (cstr(mn), ident, mn, len(args)))
        o.append("static const ew_method_def cm_%s[] = {%s};" % (ident, ", ".join(mrefs) if mrefs else "{NULL, NULL, 0}"))
    o.append("const ew_kind_def ew_catalog[] = {")
    caps = sorted(c["capabilities"].items())
    for kind, k in caps:
        ident = kind.replace(".", "_")
        o.append("    {%s, cd_%s, %d, cm_%s, %d, %s}," % (cstr(kind), ident, len(k["data"]), ident, len(k["methods"]), cstr(k.get("permission", "read"))))
    o.append("};")
    o.append("const unsigned ew_catalog_count = %d;" % len(caps))
    bf = bytes_field_names(c)
    o.append("const char *const ew_bytes_fields[] = {%s};" % ", ".join(cstr(x) for x in bf))
    o.append("const unsigned ew_bytes_fields_count = %d;" % len(bf))
    o.append("")
    # ---- app
    for a in order:
        s = a["spec"]
        ident = s["id"].replace("-", "_")
        needs_c = []
        for i, (nname, n) in enumerate(s["needs"].items()):
            wh = cbor.dumps(n["where"]) if n["where"] else b""
            if wh:
                o.append(carray("w_%s_%d" % (ident, i), wh))
            needs_c.append("{%s, %s, %d, %d, %s, %d}" % (cstr(nname), cstr(n["kind"]), 1 if n["count"] == "all" else 0,
                                                       1 if n["optional"] else 0,
                                                       ("w_%s_%d" % (ident, i)) if wh else "NULL", len(wh)))
        o.append("static const ew_app_need n_%s[] = {%s};" % (ident, ", ".join(needs_c) if needs_c else "{NULL, NULL, 0, 0, NULL, 0}"))
        nd = emit_decls(o, ident, s["decls"])
        settings = cbor.dumps(s["settings"])
        o.append(carray("s_%s" % ident, settings))
        if a.get("icon"):
            o.append(carray("ic_%s" % ident, a["icon"]))
        fcs = []
        for j, (path, data) in enumerate(sorted(a["files"].items())):
            o.append(carray("f_%s_%d" % (ident, j), data))
            fcs.append("{%s, f_%s_%d, %d}" % (cstr(path), ident, j, len(data)))
        o.append("static const ew_app_file fl_%s[] = {%s};" % (ident, ", ".join(fcs)))
    o.append("const ew_app_def ew_sysapps[] = {")
    for a in order:
        s = a["spec"]
        ident = s["id"].replace("-", "_")
        w = a["widget"] or {"sizes": [], "pass": False}
        rf = s.get("refresh") or {}
        wmask = sum({"small": 1, "wide": 2}[x] for x in w["sizes"])
        o.append("    {%s, %s, %s, %d, %d, %d, %d, s_%s, sizeof(s_%s), n_%s, %d, fl_%s, %d, %d, %d, %s, %d, %d, %d, %d, %s, %d}," % (
            cstr(s["id"]), cstr(a["name"]), cstr(a["mark"]), a["order"], 1 if a["system"] else 0, 1 if a["hidden"] else 0, a["heap_kb"] * 1024,
            ident, ident, ident, len(s["needs"]), ident, len(a["files"]), wmask, 1 if w["pass"] else 0,
            ("sd_%s" % ident) if s["decls"] else "NULL", len(s["decls"]),
            {"full": 0, "bare": 1, "fullscreen": 2}[s["ui"]["chrome"]], rf.get("min_seconds", 0), rf.get("max_seconds", 0),
            ("ic_%s" % ident) if a.get("icon") else "NULL", len(a["icon"]) if a.get("icon") else 0))
    if not order:
        o.append("    {NULL, NULL, NULL, 0, 0, 0, 0, NULL, 0, NULL, 0, NULL, 0, 0, 0, NULL, 0, 0, 0, 0, NULL, 0},")
    o.append("};")
    o.append("const unsigned ew_sysapps_count = %d;" % len(order))
    return "\n".join(o) + "\n"
