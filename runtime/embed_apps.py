"""把裝置端系統 app（firmware/sysapps/<id>/）與契約目錄嵌成一份 C 檔（sysapps_table.c），編進韌體映像。

每個 app 嵌的是它的編譯後清單（runtime/app_manifest.py 的 app.cbor）加上 .lua 檔，不再是一份份 C 結構常數：裝置開機時用和 SD 卡、內建儲存上的 app
同一支 C 解析器（firmware/ew_system/appcat.c）讀它們，所以內建 app 與安裝的 app 拿到的東西一樣，沒有第二套載入路徑。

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
from runtime import app_manifest  # noqa: E402  (runtime/app_manifest.py: the compiled manifest of an app)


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
        o.append("    {%s, cd_%s, %d, cm_%s, %d, %s, %d}," % (cstr(kind), ident, len(k["data"]), ident, len(k["methods"]), cstr(k.get("permission", "read")), 1 if k.get("local") else 0))
    o.append("};")
    o.append("const unsigned ew_catalog_count = %d;" % len(caps))
    bf = bytes_field_names(c)
    o.append("const char *const ew_bytes_fields[] = {%s};" % ", ".join(cstr(x) for x in bf))
    o.append("const unsigned ew_bytes_fields_count = %d;" % len(bf))
    o.append("")
    # ---- app：清單（app.cbor）＋ .lua 檔
    for a in order:
        ident = a["spec"]["id"].replace("-", "_")
        mf = app_manifest.manifest(a, a["files"])
        o.append(carray("m_%s" % ident, mf))
        fcs = []
        for j, (path, data) in enumerate(sorted(a["files"].items())):
            o.append(carray("f_%s_%d" % (ident, j), data))
            fcs.append("{%s, f_%s_%d, %d}" % (cstr(path), ident, j, len(data)))
        o.append("static const ew_app_file fl_%s[] = {%s};" % (ident, ", ".join(fcs) if fcs else "{NULL, NULL, 0}"))
    o.append("const ew_app_pkg ew_builtin_apps[] = {")
    for a in order:
        ident = a["spec"]["id"].replace("-", "_")
        o.append("    {m_%s, sizeof(m_%s), fl_%s, %d}," % (ident, ident, ident, len(a["files"])))
    if not order:
        o.append("    {NULL, 0, NULL, 0},")
    o.append("};")
    o.append("const unsigned ew_builtin_apps_count = %d;" % len(order))
    return "\n".join(o) + "\n"
