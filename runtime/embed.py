#!/usr/bin/env python3
"""把 runtime/lua/*.lua 轉成 C 字串（build/rt_embed.c），讓 weave-rt 不用在執行時找檔案。"""
import sys
from pathlib import Path

out, *srcs = sys.argv[1:]
parts = ["/* 由 runtime/embed.py 產生，不要手改 */", "#include <stddef.h>"]
for s in srcs:
    p = Path(s)
    data = p.read_bytes()
    name = p.stem
    body = ",".join(str(b) for b in data)
    parts.append("const char rt_%s_src[] = {%s,0};" % (name, body))
    parts.append("const size_t rt_%s_len = %d;" % (name, len(data)))
Path(out).write_text("\n".join(parts) + "\n")
