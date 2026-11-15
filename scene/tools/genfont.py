#!/usr/bin/env python3
"""用 Liberation Mono（SIL OFL 1.1）產生 ASCII 0x20–0x7E 的點陣字，寫成 scene/font_data.c。

三個字級的格子大小是渲染器的度量表（scene/weave_scene.h 的 WEAVE_FONT_*），不是任何裝置的屬性：
  small  7×12   medium 14×24   large 28×48
每個字 1 bpp、列優先、每列補齊到整個位元組、MSB 在左。
只有改字型或格子大小時才需要重新執行；產生的檔案進版控，所以 make 不需要 Pillow。
"""
import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parent.parent.parent
FONT_REGULAR = "/usr/share/fonts/liberation-mono-fonts/LiberationMono-Regular.ttf"
FONT_BOLD = "/usr/share/fonts/liberation-mono-fonts/LiberationMono-Bold.ttf"
TIERS = [  # name, cell w, cell h, font path
    ("small", 7, 12, FONT_REGULAR),
    ("medium", 14, 24, FONT_BOLD),
    ("large", 28, 48, FONT_BOLD),
]
ADVANCE_EM = 0.6  # Liberation Mono 的字寬是 0.6 em（1229/2048）


PAD = 16


def render_on_canvas(font, ch, cw, chh, ox, base):
    """在有邊界餘裕的畫布上畫一個字，原點 (ox, base)；回傳整張圖。"""
    im = Image.new("1", (cw + 2 * PAD, chh + 2 * PAD), 0)
    d = ImageDraw.Draw(im)
    d.fontmode = "1"
    d.text((PAD + ox, PAD + base), ch, font=font, fill=1, anchor="ls")
    return im


def fit(path, cw, chh):
    """找最大的字級大小，使 95 個字的實際墨跡都放得進 cw×chh；回傳 (font, x 偏移, 基線 y)。"""
    size = cw / ADVANCE_EM
    while size > 4:
        font = ImageFont.truetype(path, size)
        top = left = 10 ** 6
        bottom = right = -10 ** 6
        for cp in range(0x20, 0x7F):
            im = render_on_canvas(font, chr(cp), cw, chh, 0, 0)
            bb = im.getbbox()
            if bb:
                l, t, r, b = bb[0] - PAD, bb[1] - PAD, bb[2] - PAD, bb[3] - PAD
                left, top, right, bottom = min(left, l), min(top, t), max(right, r), max(bottom, b)
        ox = max(0, -left)
        if right + ox <= cw and (bottom - top) <= chh:
            base = -top + (chh - (bottom - top)) // 2          # 上下置中
            return font, ox, base
        size -= 0.25
    raise SystemExit("放不進 %dx%d" % (cw, chh))


def main():
    out = ["/* 由 scene/tools/genfont.py 產生，不要手改。",
           " * 字型：Liberation Mono（Regular／Bold），SIL Open Font License 1.1。",
           " *   版權：Digitized data copyright (c) 2010 Google Corporation with Reserved Font Arimo, Tinos and Cousine;",
           " *         Copyright (c) 2012 Red Hat, Inc. with Reserved Font Name Liberation.",
           " *   本檔是從該字型點陣化出來的衍生資料，依 OFL 1.1 以同一授權散布（全文見 scene/LICENSE-font.txt）。",
           " */",
           '#include "weave_scene.h"', ""]
    for name, cw, chh, path in TIERS:
        font, ox, baseline = fit(path, cw, chh)
        stride = (cw + 7) // 8
        out.append("const uint8_t weave_font_%s[%d][%d] = {" % (name, 95, stride * chh))
        for cp in range(0x20, 0x7F):
            im = render_on_canvas(font, chr(cp), cw, chh, ox, baseline).crop((PAD, PAD, PAD + cw, PAD + chh))
            px = im.load()
            rows = []
            for y in range(chh):
                for bx in range(stride):
                    v = 0
                    for k in range(8):
                        x = bx * 8 + k
                        if x < cw and px[x, y]:
                            v |= 0x80 >> k
                    rows.append(v)
            out.append("    /* %s */ {%s}," % (("U+%04X" % cp), ",".join("0x%02x" % v for v in rows)))
        out.append("};")
        out.append("")
    (ROOT / "scene" / "font_data.c").write_text("\n".join(out) + "\n", encoding="utf-8")
    print("wrote scene/font_data.c")


if __name__ == "__main__":
    sys.exit(main())
