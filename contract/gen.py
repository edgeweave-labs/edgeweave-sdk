#!/usr/bin/env python3
"""讀 contract/capabilities.toml，產生 build/gen/ 下的所有衍生檔。

  contract_defs.py   Python 用的定義（Hub 與平台測試用的假裝置讀這份）
  weave_contract.h   C 標頭：topic、列舉
  api.md             給寫 app 的 agent 讀的 Lua API 說明

只有這個檔案會讀 toml；其他程式都讀產生的檔案。
"""
import os
import sys

if __name__ == "__main__":
    # Python puts the folder of a script first on sys.path. Here that folder has a types.py, which would hide the standard library's `types`
    # from every import below (Python 3.12 stops with a circular import). The repository's root is what the `contract` package needs anyway.
    sys.path[0] = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

import pprint  # noqa: E402
import tomllib  # noqa: E402
from pathlib import Path  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "contract" / "capabilities.toml"
OUT = Path(os.environ.get("EDGEWEAVE_BUILD") or ROOT / "build") / "gen"

sys.path.insert(0, str(ROOT))
from contract import types as T  # noqa: E402


def parse_capabilities(raw_caps):
    """capability 表（toml 的 [capability.<kind>]）→ 契約內部的字典。本體與外掛的 contract.toml 共用。"""
    out = {}
    for kind, cap in raw_caps.items():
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
        out[kind] = {
            "summary": cap.get("summary", ""),
            "label": cap.get("label", ""),
            "local": cap.get("local", False) is True,       # 只有裝置上的系統層提供，不宣告給 Hub
            "permission": cap["permission"],
            "spec": dict(cap.get("spec", {})),
            "limits": {f: list(v) for f, v in cap.get("limits", {}).items()},
            "data": data,
            "methods": methods,
        }
    return out


def load_source(path=SRC):
    with open(path, "rb") as f:
        raw = tomllib.load(f)
    return {
        "version": raw["contract_version"],
        "topics": dict(raw["topics"]),
        "permissions": dict(raw["permissions"]),
        "latency": {"bounds_ms": list(raw["latency"]["bounds_ms"])},
        "enums": {k: list(v) for k, v in raw["enums"].items()},
        "colors": dict(raw["colors"]),
        "types": {k: dict(v) for k, v in raw["types"].items()},
        "capabilities": parse_capabilities(raw["capability"]),
    }


def verify(c):
    """型別參照都存在、permission 是 [permissions] 的其中一類、topic 不重疊。"""
    problems = find_problems(c)
    if problems:
        raise SystemExit("契約有問題：\n  " + "\n  ".join(problems))


def find_problems(c):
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
            problems.append("%s：permission %r 不在 [permissions] 裡" % (kind, cap["permission"]))
        for f, t in cap["spec"].items():
            need(t, "%s.spec.%s" % (kind, f))
        for f, v in cap.get("limits", {}).items():
            if (f not in cap["spec"] and f != "pixels") or len(v) != 2 or not all(isinstance(x, int) for x in v) or v[0] > v[1]:
                problems.append("%s.limits.%s: a field of the spec (or pixels) with [least, most]" % (kind, f))
        for d, dd in cap["data"].items():
            need(dd["type"], "%s.data.%s" % (kind, d))
        for m, md in cap["methods"].items():
            for part in ("args", "result"):
                for f, t in md[part].items():
                    need(t, "%s.%s.%s.%s" % (kind, m, part, f))
    b = c["latency"]["bounds_ms"]
    if not b or any(x <= 0 for x in b) or any(x >= y for x, y in zip(b, b[1:])):
        problems.append("latency.bounds_ms：要有至少一個界，而且嚴格遞增、都大於 0")
    vals = [v for k, v in c["topics"].items() if k != "data_first"]
    if len(set(vals)) != len(vals) or any(v >= c["topics"]["data_first"] for v in vals):
        problems.append("topics：保留 topic 重複，或不在 data_first 之前")
    return problems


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
    bounds = c["latency"]["bounds_ms"]
    L.append("#define WEAVE_LAT_BOUNDS_MS { %s }" % ", ".join("%du" % b for b in bounds))
    L.append("#define WEAVE_LAT_BUCKETS %d" % (len(bounds) + 1))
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

app.toml 頂層另有（平台的 app 清單會讀）：`summary`（一句白話）、`tags`（文字清單）、`interval_minutes`（定時更新的 app 多久做一次）；
app 自己的設定放 `[settings]`。這些都用 `weave.settings.<名字>` 在 main.lua 讀（`interval_minutes` 也在裡面）。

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
weave.now()                                    -- 單調時鐘（秒），只拿來算「過了多久」；沒有日期時間（沙箱沒有 os.time），要的話向提供者要（例如 usage.ai 的 now）
weave.settings.interval_minutes                -- app.toml 的設定
weave.store.set("key", value)                  -- app 自己的小設定，Hub 重啟之後還在（布林、數字、字串或它們組成的表；nil＝刪掉；整份最大 256 KB）
local v = weave.store.get("key")               -- 沒存過或檔案壞了＝nil（呼叫端自己給預設值）
-- 每個能力物件有 .node（節點名稱）、.kind、.spec
```

回呼和主程式都是協程：呼叫方法（`:show()` 之類）會暫停到收到回覆，這段時間別的回呼照常執行。
沙箱：沒有 io、os、debug、package；除了基本函式（pairs、type、pcall…），只有 weave、string、table、math、coroutine。

### 拆成多個檔案（require）

`require "weave"` 是內建的 SDK。其他名稱用點分隔，對應 app 目錄裡的 `.lua` 檔：`require "ui.keys"` 讀 `<app 目錄>/ui/keys.lua`。
- 模組和 `main.lua` 在同一個沙箱（同樣沒有 io、os、debug，同一份全域表）；每個 app 只載入一次（結果快取，再 require 拿到同一個值；模組沒有回傳值就是 `true`）。
- 名稱只能是英數字、底線、減號，以點分隔目錄。`..`、絕對路徑、斜線、空的段落都是錯誤；符號連結解析後不在 app 目錄裡面也是錯誤。只能讀 `.lua` 文字檔（不收 bytecode）。
- 互相 require 成圈是錯誤。模組載入的當下不能等待（`weave.sleep`、呼叫能力方法都會暫停協程）：把要等的事寫成函式，載入後由 `main.lua` 呼叫。
- 上線（`hub.deploy`）、存檔就重跑、vibe 版本、上線前的模擬檢查都把整個 app 目錄（不含 `shots/`、`design/`、`fixtures/`、`.vibe/`）一起處理，所以子目錄裡的模組跟著走。

## weave.layout

```lua
local scene = weave.layout.big_number(spec, { title = "Temp", value = 23.5, unit = "C" })
```

依 `spec`（螢幕規格）的寬高、palette、字級排出一份合法場景。標題可以是英文字串（`title`），
也可以是 `raster.text` 點陣化後的遮罩（`title_mask = { w =, h =, bits = }`，會置中）。

橫條清單（額度、進度、排行這類「一列一個項目」的畫面）：

```lua
local cap = weave.layout.bar_list_capacity(spec)          -- 這個螢幕看得清楚的最多列數（200×200 是 5）
local scene, shown = weave.layout.bar_list(spec, {
  title = "AI QUOTA", title_mask = ..., right = "UPD 10:42", right_mask = ...,   -- 標題列左右；遮罩優先，放不下退回文字
  rows = { { label = "CLAUDE 5H", value = 35, value_text = "35%", detail = "2h10m", level = "ok" }, ... },
})
```

`level` 是 ok／warn／bad／unknown，版面照螢幕的 palette 選色：ok 綠（沒有綠就前景色）、warn 黃、bad 紅（數字也變紅）、unknown 空框。
`value` 是 0–100（nil＝空框）。列數少時用大字（兩行一列），多時自動縮成三種樣式之一；放不下的尾端列會被丟掉（回傳的 `shown` 是畫出的列數），
所以呼叫端要自己先取前 `bar_list_capacity` 列。`weave.layout.header_size(spec)` 是向 `raster.text` 要標題列遮罩時該用的大小。
`weave.layout.notice(spec, { title, right, headline, headline_mask, detail, detail_mask, level })` 是整頁訊息（例如「讀不到」）；
`weave.layout.headline_size(spec)` 是大字遮罩該用的大小。

`weave.layout.theme(spec)` 回傳 `{ dark, bg, fg, dim, accent }`：app 自己配色時用它，不要自己判斷螢幕種類。
螢幕宣告 `spec.emissive = true`（LCD／OLED 自己發光，白底刺眼）且 palette 有黑有白時是深色（黑底、白字、灰色當次要色），
否則（電子紙、沒宣告 emissive 的舊節點）是白底黑字、次要色等於前景色。`bg` 是場景 `background`、`fg` 主要文字與框線、`dim` 次要文字與框線，
選取（反白）用 `dim` 當底、`bg` 當字（淺色主題是黑底白字；深色主題是灰底黑字，發光螢幕上不要出現一大塊白）。

`weave.layout.title_size(spec)` 回傳 `{ px =, max_width = }`，是向 `raster.text:render` 要遮罩時該用的大小。

## 場景（display.scene 的 show 參數）

整份驗證，不過就整份拒絕（回傳 `ok=false` 和原因，不會裁切或夾限）。

- 座標原點在左上角；元素超出螢幕（折線連線寬一起算）就被拒絕。
- 顏色只能用該螢幕 `spec.palette` 裡的名字。
- 文字只能含字級度量表涵蓋的字符（ASCII 0x20–0x7E）；中文請用 `raster.text` 取遮罩再放 `mask` 元素。
- 一份場景的元素數不得超過 `spec.max_elements`，遮罩不得超過 `spec.max_mask_bytes`。
- 圖片（`image`，不用 `color`）：`x y w h bpp bits`，每個像素是 `spec.palette` 的索引，`bpp` 是 1、2 或 4，列優先、高位在左、每列補齊到整個位元組，
  `bits` 長度必須恰為 `ceil(w*bpp/8)*h`，索引超出 palette 長度就整份拒絕。螢幕要宣告 `spec.max_image_bytes` 才收圖片（沒宣告＝拒絕），`bits` 不得超過它。
  照片先轉成螢幕的色盤再放進來：`bin/weave image <檔> --node <節點>`（用 `spec.panel_rgb` 的實拍色抖動）；相框 app 向 `photo.library` 要（見 `apps/photo-frame`）。
- 字級（`tier`）：small、medium、large；各級的字寬字高由渲染器決定，layout 函式庫已經知道。

## 時間與省電

- `display.scene.show` 的選用參數 `next_wake_seconds`：告訴節點「我大概這麼多秒之後才會再找你」，會睡覺的節點可以睡這麼久。
  沒有東西要畫、只想告訴節點下次什麼時候再來，呼叫它的 `node.sleep` 的 `hint`。
- 電子紙的刷新：內容沒變不必自己省——節點核心會拿新畫面和面板上的舊畫面比，完全一樣就不刷新（不耗電、不閃）；改變的範圍小就只刷那一塊
  （螢幕的殘影債：`spec.ghost_hard` 是小更新碰到的格子債到幾就整頁，沒宣告＝不支援局部，一律整頁；`spec.ghost_low` 是大更新時全螢幕債到幾就搭這次更新整頁；`spec.partial_clean`＝true 時，債到了 `ghost_low` 之後下一次醒來內容沒變也整頁一次洗掉殘色；`spec.partial_area_pct`、`clean_fast` 另外管單次面積上限、清殘影用快速整頁，都由節點自己決定，app 不選波形）。`show` 的第三個參數 `refresh`（`auto`、`full`、`partial`，預設 `auto`）：
  一般 app 不要傳。`full` 是「一定整頁、殘影債歸零」，Hub 每天夜間（預設 03:00–05:00）自己對支援局部刷新的螢幕送一次，app 不用管；
  `partial` 是強制局部、不看殘影債，只給實驗用（沒人替你洗白，白色會逐次偏藍）。
- 測試 app 的時間邏輯不用真的等：`AppHost(..., virtual_clock=True)` 之後 `host.advance(秒)`（見 `tests/support_aiq.py`），
  app 的 `weave.sleep`／`weave.every`／`weave.now` 都跟著這個時鐘走。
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
    L += ["", "## 權限（各自 自動／先問我）", ""]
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
