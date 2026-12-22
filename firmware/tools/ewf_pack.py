#!/usr/bin/env python3
"""EWF1 點陣字型檔 → EWF2：同樣的字、同樣的點，只把檔案排緊（無損）。讀取端是 firmware/ew_font，兩種格式都認得。

用在字型要嵌進韌體、app 槽又不寬裕的板子：標準字集（約 5,600 字）的 16／20／28 px 三個檔從 1.30 MB 變 1.05 MB。

EWF2 檔案格式（小端序）：
  檔頭 16 bytes：和 EWF1 一樣，只有 magic 是 "EWF2"：magic、version u16（=1）、px u16、ascent u16、descent u16、字數 u32。
  字表：每字 10 bytes，依碼點嚴格遞增：cp u16、點陣偏移 u24（位元組，相對點陣區起點）、advance u8、w u8、h u8、x_off i8、y_off i8。
  點陣區：1 bpp、MSB 在左、1＝墨；列與列緊接（不補齊），每個字從整個位元組開始，佔 ceil(w*h/8) bytes。

用法：ewf_pack.py IN.ewf OUT.ewf
"""
import struct
import sys
from pathlib import Path

HEADER = struct.Struct("<4sHHHHI")
ENTRY1 = struct.Struct("<IIBBBbb")
ENTRY2 = struct.Struct("<HHBBBBbb")          # cp、偏移低 16 位、偏移高 8 位、advance、w、h、x_off、y_off


class PackError(Exception):
    pass


def tighten(bits, w, h):
    """每列補齊到整個位元組的點陣 → 列與列緊接。"""
    stride = (w + 7) // 8
    v = 0
    for y in range(h):
        v = (v << w) | (int.from_bytes(bits[y * stride:(y + 1) * stride], "big") >> (stride * 8 - w))
    n = (w * h + 7) // 8
    return (v << (n * 8 - w * h)).to_bytes(n, "big")


def pack(data):
    """EWF1 的 bytes → EWF2 的 bytes；不是 EWF1、截斷、或放不進 EWF2 的欄位 → PackError。"""
    if len(data) < HEADER.size:
        raise PackError("檔案太短")
    magic, ver, px, asc, desc, n = HEADER.unpack_from(data)
    if magic != b"EWF1" or ver != 1:
        raise PackError("不是 EWF1（version 1）")
    base = HEADER.size + n * ENTRY1.size
    if base > len(data):
        raise PackError("字表被截斷")
    table, bitmaps = bytearray(), bytearray()
    for i in range(n):
        cp, off, adv, w, h, xo, yo = ENTRY1.unpack_from(data, HEADER.size + i * ENTRY1.size)
        size = (w + 7) // 8 * h
        if base + off + size > len(data):
            raise PackError("U+%04X 的點陣在檔案之外" % cp)
        if cp > 0xFFFF or len(bitmaps) > 0xFFFFFF:
            raise PackError("U+%04X 放不進 EWF2（碼點要在 U+FFFF 以內、點陣區 16 MB 以內）" % cp)
        table += ENTRY2.pack(cp, len(bitmaps) & 0xFFFF, len(bitmaps) >> 16, adv, w, h, xo, yo)
        if w and h:
            bitmaps += tighten(data[base + off:base + off + size], w, h)
    return HEADER.pack(b"EWF2", 1, px, asc, desc, n) + bytes(table) + bytes(bitmaps)


def main(argv):
    if len(argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    src, out = Path(argv[0]), Path(argv[1])
    data = src.read_bytes()
    try:
        packed = pack(data)
    except PackError as e:
        print("錯誤：%s：%s" % (src, e), file=sys.stderr)
        return 1
    tmp = out.with_suffix(".tmp")
    tmp.write_bytes(packed)
    tmp.replace(out)
    print("寫出 %s：%d → %d bytes" % (out, len(data), len(packed)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
