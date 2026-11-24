#!/usr/bin/env python3
"""把 runtime/lua/*.lua 編成去掉除錯資訊的 Lua 位元碼，轉成 C 陣列（build/rt_embed.c），讓 runtime 不用在執行時找檔案、也不用在每個 app 啟動時重新剖析原始碼。

用法：embed.py <輸出.c> <luastrip 執行檔> <檔案.lua>...
每個檔案 <名稱>.lua 產生 rt_<名稱>_bc（位元碼）與 rt_<名稱>_len。位元碼由 runtime/luastrip.c 產生；主機與裝置共用同一份（格式見該檔說明）。
"""
import subprocess
import sys
from pathlib import Path

out, strip, *srcs = sys.argv[1:]
parts = ["/* 由 runtime/embed.py 產生，不要手改 */", "#include <stddef.h>"]
for s in srcs:
    p = Path(s)
    r = subprocess.run([strip, str(p)], capture_output=True)
    if r.returncode != 0:
        sys.exit("%s：%s" % (p, r.stderr.decode("utf-8", "replace").strip()))
    name = p.stem
    parts.append("const char rt_%s_bc[] = {%s};" % (name, ",".join(str(b) for b in r.stdout)))
    parts.append("const size_t rt_%s_len = %d;" % (name, len(r.stdout)))
Path(out).write_text("\n".join(parts) + "\n")
