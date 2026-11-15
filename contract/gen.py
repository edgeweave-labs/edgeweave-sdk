#!/usr/bin/env python3
"""讀 contract/capabilities.toml，產生 build/gen/ 下的所有衍生檔。

  contract_defs.py   Python 用的定義（hub、sim 讀這份）
  weave_contract.h   C 標頭：topic、列舉
  api.md             給寫 app 的 agent 讀的 Lua API 說明

只有這個檔案會讀 toml；其他程式都讀產生的檔案。
"""
import pprint
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "contract" / "capabilities.toml"
OUT = ROOT / "build" / "gen"

sys.path.insert(0, str(ROOT))
from contract import types as T  # noqa: E402


def load_source(path=SRC):
    with open(path, "rb") as f:
        raw = tomllib.load(f)
    c = {
        "version": raw["contract_version"],
        "topics": dict(raw["topics"]),
        "permissions": dict(raw["permissions"]),
        "enums": {k: list(v) for k, v in raw["enums"].items()},
        "colors": dict(raw["colors"]),
        "types": {k: dict(v) for k, v in raw["types"].items()},
        "capabilities": {},
    }
    for kind, cap in raw["capability"].items():
        data = {}
        for dn, d in cap.get("data", {}).items():
            data[dn] = {"type": d["type"], "unit": d.get("unit", "")}
        methods = {}
        for mn, m in cap.get("methods", {}).items():
            methods[mn] = {
                "summary": m.get("summary", ""),
                "args": dict(m.get("args", {})),
                "result": dict(m.get("result", {})),
            }
        c["capabilities"][kind] = {
            "summary": cap.get("summary", ""),
            "permission": cap["permission"],
            "spec": dict(cap.get("spec", {})),
            "data": data,
            "methods": methods,
        }
    return c


def verify(c):
    """型別參照都存在、permission 是四類之一、topic 不重疊。"""
    known = set(c["types"]) | set(c["enums"]) | {"Color"}
    problems = []

    def need(t, where):
        try:
            for r in T.refs(t):
                if r not in known:
                    problems.append("%s：未定義的型別 %s" % (where, r))
        except T.TypeSyntaxError as e:
            problems.append("%s：%s" % (where, e))

    for n, fields in c["types"].items():
        for f, t in fields.items():
            need(t, "types.%s.%s" % (n, f))
    for kind, cap in c["capabilities"].items():
        if cap["permission"] not in c["permissions"]:
            problems.append("%s：permission %r 不是四類之一" % (kind, cap["permission"]))
        for f, t in cap["spec"].items():
            need(t, "%s.spec.%s" % (kind, f))
        for d, dd in cap["data"].items():
            need(dd["type"], "%s.data.%s" % (kind, d))
        for m, md in cap["methods"].items():
            for part in ("args", "result"):
                for f, t in md[part].items():
                    need(t, "%s.%s.%s.%s" % (kind, m, part, f))
    vals = [v for k, v in c["topics"].items() if k != "data_first"]
    if len(set(vals)) != len(vals) or any(v >= c["topics"]["data_first"] for v in vals):
        problems.append("topics：保留 topic 重複，或不在 data_first 之前")
    if problems:
        raise SystemExit("契約有問題：\n  " + "\n  ".join(problems))


# ---------------------------------------------------------------- Python

def emit_py(c):
    return ("# 由 contract/gen.py 從 capabilities.toml 產生，不要手改。\n"
            "CONTRACT = " + pprint.pformat(c, width=100, sort_dicts=False) + "\n")


# ---------------------------------------------------------------- C

def _cname(s):
    return "".join(ch if ch.isalnum() else "_" for ch in s).upper()


def emit_h(c):
    L = ["/* 由 contract/gen.py 從 capabilities.toml 產生，不要手改。 */",
         "#ifndef WEAVE_CONTRACT_H", "#define WEAVE_CONTRACT_H", "",
         "#define WEAVE_CONTRACT_VERSION %d" % c["version"], ""]
    for name, v in c["topics"].items():
        L.append("#define WEAVE_TOPIC_%s 0x%04xu" % (_cname(name), v))
    L.append("")
    for ename, values in c["enums"].items():
        prefix = "WEAVE_" + {"ElementKind": "ELEM", "Tier": "TIER", "Refresh": "REFRESH",
                             "ButtonEvent": "BTN", "TouchKind": "TOUCH"}.get(ename, _cname(ename))
        L.append("enum {")
        for i, v in enumerate(values):
            L.append("    %s_%s = %d," % (prefix, _cname(v), i))
        L.append("    %s__COUNT = %d" % (prefix, len(values)))
        L.append("};")
        L.append("#define %s_NAMES { %s }" % (prefix, ", ".join('"%s"' % v for v in values)))
        L.append("")
    L.append("#endif")
    return "\n".join(L) + "\n"


# ---------------------------------------------------------------- api.md

LUA_HEADER = """\
# EdgeWeave app API（Lua 5.4）

這份文件由 `contract/gen.py` 從 `contract/capabilities.toml` 產生。**不要手改**；要新增能力請改契約。

app 是一個目錄：`app.toml`（需要哪些能力）加 `main.lua`。app 只對「能力」寫，不對某一塊板子寫：
不要在 app 裡出現板子 id、寬高數字或腳位；尺寸一律從 `.spec` 讀。

## app.toml

```toml
id = "comfort"

[needs.screen]          # 名字，main.lua 用 weave.need("screen") 拿
kind  = "display.scene"
count = "all"           # "all"＝所有符合的（拿到陣列）；"one"＝一個（拿到單一物件，預設）
# optional = true       # 選用：沒有符合的就拿到 nil（不加則 app 啟動失敗並寫進 trace）
# where = { label = "BOOT" }   # 規格條件：欄位相等；數字可寫成 { min = 200 }
```

## main.lua 的寫法

```lua
local weave = require "weave"
local screens = weave.need("screen")           -- count="all" → 陣列；count="one" → 單一物件；選用且沒有 → nil
local temp = weave.need("temp")
temp:on("value", function(v) ... end)          -- 訂閱數據點
local res = screens[1]:show(scene)             -- 呼叫方法，回傳 result 表（一定有 res.ok；失敗時 res.error 是原因）
weave.sleep(1.0)                               -- 協程式等待，不卡住其他回呼
weave.every(60, fn)                            -- 每 60 秒呼叫一次
weave.log("...")                               -- 寫進 trace
-- 每個能力物件有 .node（節點名稱）、.kind、.spec
```

回呼和主程式都是協程：呼叫方法（`:show()` 之類）會暫停到收到回覆，這段時間別的回呼照常執行。
沙箱：沒有 io、os、debug、package；除了基本函式（pairs、type、pcall…），只有 weave、string、table、math、coroutine。

## weave.layout

```lua
local scene = weave.layout.big_number(spec, { title = "Temp", value = 23.5, unit = "C" })
```

依 `spec`（螢幕規格）的寬高、palette、字級排出一份合法場景。標題可以是英文字串（`title`），
也可以是 `raster.text` 點陣化後的遮罩（`title_mask = { w =, h =, bits = }`，會置中）。
`weave.layout.title_size(spec)` 回傳 `{ px =, max_width = }`，是向 `raster.text:render` 要遮罩時該用的大小。

## 場景（display.scene 的 show 參數）

整份驗證，不過就整份拒絕（回傳 `ok=false` 和原因，不會裁切或夾限）。

- 座標原點在左上角；元素超出螢幕（折線連線寬一起算）就被拒絕。
- 顏色只能用該螢幕 `spec.palette` 裡的名字。
- 文字只能含字級度量表涵蓋的字符（ASCII 0x20–0x7E）；中文請用 `raster.text` 取遮罩再放 `mask` 元素。
- 一份場景的元素數不得超過 `spec.max_elements`，遮罩不得超過 `spec.max_mask_bytes`。
- 字級（`tier`）：small、medium、large；各級的字寬字高由渲染器決定，layout 函式庫已經知道。
"""


def _fmt_fields(fields):
    parts = []
    for k, t in fields.items():
        parts.append("%s: %s" % (k, t))
    return ", ".join(parts)


def emit_api(c):
    L = [LUA_HEADER, "", "## 契約內的型別", ""]
    L.append("列舉：" + "；".join("%s＝%s" % (k, "/".join(v)) for k, v in c["enums"].items()))
    L.append("")
    L.append("具名色：" + "、".join(c["colors"]))
    L.append("")
    for n, fields in c["types"].items():
        L.append("- `%s`：%s" % (n, _fmt_fields(fields)))
    L += ["", "## 權限（四類，各自 自動／先問我）", ""]
    for k, v in c["permissions"].items():
        L.append("- `%s`：%s" % (k, v))
    L += ["", "## 能力", ""]
    for kind, cap in c["capabilities"].items():
        L.append("### `%s`" % kind)
        L.append("")
        if cap["summary"]:
            L.append(cap["summary"])
            L.append("")
        L.append("權限類別：`%s`（%s）" % (cap["permission"], c["permissions"][cap["permission"]]))
        L.append("")
        if cap["spec"]:
            L.append("`.spec` 欄位：" + _fmt_fields(cap["spec"]))
            L.append("")
        for dn, d in cap["data"].items():
            unit = "，單位 %s" % d["unit"] if d["unit"] else ""
            L.append("- 數據點 `%s`：`obj:on(\"%s\", function(v) ... end)`，型別 %s%s" % (dn, dn, d["type"], unit))
        for mn, m in cap["methods"].items():
            args = ", ".join(m["args"].keys())
            res = _fmt_fields(m["result"])
            L.append("- 方法 `obj:%s(%s)` → { %s }" % (mn, args, res))
            if args:
                L.append("  - 參數：" + _fmt_fields(m["args"]))
            if m["summary"]:
                L.append("  - " + m["summary"])
        L.append("")
    return "\n".join(L)


def generate(out=OUT, src=SRC):
    c = load_source(src)
    verify(c)
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    files = {
        "contract_defs.py": emit_py(c),
        "weave_contract.h": emit_h(c),
        "api.md": emit_api(c),
    }
    for name, text in files.items():
        p = out / name
        if not p.exists() or p.read_text(encoding="utf-8") != text:
            p.write_text(text, encoding="utf-8")
        else:
            p.touch()      # 內容沒變也更新時間，make 才不會每次都重產
    return sorted(files)


if __name__ == "__main__":
    names = generate()
    print("已產生 build/gen/：" + "、".join(names))
