#!/usr/bin/env python3
"""把 runtime/lua/*.lua 編成去掉除錯資訊的 Lua 位元碼，轉成 C 陣列（build/rt_embed.c），讓 runtime 不用在執行時找檔案、也不用在每個 app 啟動時重新剖析原始碼。

用法：embed.py <輸出.c> <luastrip 執行檔> <檔案.lua 或 檔案.art>...
每個 .lua 檔 <名稱>.lua 產生 rt_<名稱>_bc（位元碼）與 rt_<名稱>_len。位元碼由 runtime/luastrip.c 產生；主機與裝置共用同一份（格式見該檔說明）。

每個 .art 檔（runtime/icons/<圖示>.art）是一個小圖示的唯一一份點陣：[狀態] 一個段落，下面一行一列，# 是黑點、. 是白點，一個段落裡每一列一樣寬（段落之間可以不一樣大，例如帶一個 z 的休眠圖）。
它同時產生兩份「讀同一個來源」的東西，所以 C 與 Lua 不可能各畫各的：
  - C：每個段落一個 NULL 結尾的列字串陣列 rt_icon_<圖示>_<狀態>（狀態列 firmware/ew_system/chrome.c 用）；
  - Lua：一個內建檔 rt_icons_bc，執行時把 weave.icon_art[<圖示>][<狀態>]（列字串的表）放進 weave（weave.ui 的圖示用，runtime/lua/ui.lua）。
"""
import re
import subprocess
import sys
import tempfile
from pathlib import Path


def parse_art(path):
    """{狀態: [列, ...]}，依檔案裡的順序。格式不對就停（建置出了問題）。"""
    states, cur = {}, None
    for n, line in enumerate(Path(path).read_text(encoding="utf-8").splitlines(), 1):
        line = line.rstrip()
        if not line or line.startswith("#") and not re.fullmatch(r"[.#]+", line):
            continue
        m = re.fullmatch(r"\[([a-z][a-z0-9_]*)\]", line)
        if m:
            cur = m.group(1)
            if cur in states:
                sys.exit("%s:%d：狀態 %s 重複" % (path, n, cur))
            states[cur] = []
        elif re.fullmatch(r"[.#]+", line) and cur is not None:
            states[cur].append(line)
        else:
            sys.exit("%s:%d：看不懂這一行：%s" % (path, n, line))
    if not states:
        sys.exit("%s：沒有任何狀態" % path)
    for st, rows in states.items():
        if not rows or any(len(r) != len(rows[0]) for r in rows):
            sys.exit("%s：狀態 %s 要有列，而且每一列一樣寬" % (path, st))
    return states


def lua_literal(icons):
    out = ["local weave = ...", "weave.icon_art = {"]
    for name, states in icons.items():
        out.append("  %s = {" % name)
        for st, rows in states.items():
            out.append("    %s = { %s }," % (st, ", ".join('"%s"' % r for r in rows)))
        out.append("  },")
    out.append("}")
    return "\n".join(out) + "\n"


def strip(luastrip, path):
    r = subprocess.run([luastrip, str(path)], capture_output=True)
    if r.returncode != 0:
        sys.exit("%s：%s" % (path, r.stderr.decode("utf-8", "replace").strip()))
    return r.stdout


def chunk(parts, name, bc):
    # 對齊 4：裝置直接從 flash 執行位元碼，不複製進 RAM（rt_core.c 用 "B" 模式載入，deps/lua/VERSION.md）
    parts.append("__attribute__((aligned(4))) const char rt_%s_bc[] = {%s};" % (name, ",".join(str(b) for b in bc)))
    parts.append("const size_t rt_%s_len = %d;" % (name, len(bc)))


def main(argv):
    out, luastrip, *srcs = argv
    parts = ["/* 由 runtime/embed.py 產生，不要手改 */", "#include <stddef.h>"]
    icons = {}
    names = set()
    for s in srcs:
        p = Path(s)
        if p.suffix == ".art":
            icons[p.stem] = parse_art(p)
            continue
        names.add(p.stem)
        chunk(parts, p.stem, strip(luastrip, p))
    if icons:
        if "icons" in names:
            sys.exit("runtime/lua/icons.lua 和產生出來的 rt_icons 撞名")
        for name, states in icons.items():
            for st, rows in states.items():
                parts.append("const char *const rt_icon_%s_%s[] = {%s, NULL};" % (name, st, ", ".join('"%s"' % r for r in rows)))
        with tempfile.TemporaryDirectory() as d:
            gen = Path(d) / "icons.lua"
            gen.write_text(lua_literal(icons), encoding="utf-8")
            chunk(parts, "icons", strip(luastrip, gen))
    Path(out).write_text("\n".join(parts) + "\n")


if __name__ == "__main__":
    main(sys.argv[1:])
