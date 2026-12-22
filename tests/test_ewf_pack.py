"""EWF2（firmware/tools/ewf_pack.py 緊排的字型檔）：和來源 EWF1 找到一樣的字、畫出一樣的點；壞檔一樣不越界。不需要 Pillow：字型是亂數點陣。"""
import ctypes
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "firmware" / "tools"))
import ewf_pack  # noqa: E402

TEXT = "電子紙 abc 中文，字很長會換行\n第二行 缺龘"


class Font(ctypes.Structure):
    _fields_ = [("table", ctypes.c_void_p), ("bitmaps", ctypes.c_void_p), ("n", ctypes.c_uint32),
                ("px", ctypes.c_uint16), ("ascent", ctypes.c_uint16), ("descent", ctypes.c_uint16), ("packed", ctypes.c_uint16)]


def ewf1(px=20, seed=1):
    """TEXT 裡的字（最後一個故意缺）各一個亂數點陣，寬 0 到 24：含不是 8 的倍數、剛好 8 的倍數、沒有點陣的。"""
    rnd = random.Random(seed)
    table, bitmaps = b"", b""
    chars = sorted(set(TEXT) - set("\n龘"))
    for i, c in enumerate(chars):
        w, h = (0, 0) if c == " " else ((8, 16, 24, 1, 19)[i % 5], 1 + rnd.randrange(px))
        bits = b""
        for _ in range(h):
            stride = (w + 7) // 8
            bits += ((rnd.getrandbits(w) << (stride * 8 - w)) if w else 0).to_bytes(stride, "big")
        table += struct.pack("<IIBBBbb", ord(c), len(bitmaps), w + 2, w, h, rnd.randrange(-2, 3), rnd.randrange(0, 4))
        bitmaps += bits
    return struct.pack("<4sHHHHI", b"EWF1", 1, px, px, 5, len(chars)) + table + bitmaps


class EwfPack(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.TemporaryDirectory()
        so = Path(cls.dir.name) / "libew_font.so"
        subprocess.run(["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-pedantic", "-fPIC", "-shared", str(ROOT / "firmware/ew_font/ew_font.c"), "-o", str(so)], check=True)
        cls.lib = ctypes.CDLL(str(so))
        cls.lib.ew_font_open.argtypes = [ctypes.POINTER(Font), ctypes.c_char_p, ctypes.c_size_t]
        cls.lib.ew_text_render.argtypes = [ctypes.POINTER(Font), ctypes.c_char_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_char_p, ctypes.c_size_t] + [ctypes.POINTER(ctypes.c_int)] * 3

    @classmethod
    def tearDownClass(cls):
        cls.dir.cleanup()

    def render(self, data, max_width):
        f = Font()
        self.assertEqual(self.lib.ew_font_open(ctypes.byref(f), data, len(data)), 0)
        raw, out = TEXT.encode(), ctypes.create_string_buffer(65536)
        w, h, miss = ctypes.c_int(), ctypes.c_int(), ctypes.c_int()
        self.assertEqual(self.lib.ew_text_render(ctypes.byref(f), raw, len(raw), max_width, out, len(out), ctypes.byref(w), ctypes.byref(h), ctypes.byref(miss)), 0)
        return f.packed, (f.px, f.ascent, f.descent, f.n, w.value, h.value, miss.value, out.raw)

    def test_a_packed_file_is_smaller_and_draws_the_same_dots(self):
        for seed in range(8):
            src = ewf1(seed=seed)
            packed = ewf_pack.pack(src)
            self.assertLess(len(packed), len(src))
            for width in (60, 137, 400):
                (p1, a), (p2, b) = self.render(src, width), self.render(packed, width)
                self.assertEqual((p1, p2), (0, 1))
                self.assertEqual(a, b, (seed, width))
                self.assertEqual(a[6], 1)                       # 缺字照樣數得到
                self.assertTrue(any(a[7]))

    def test_what_is_not_ewf1_or_does_not_fit_is_refused(self):
        src = ewf1()
        big = struct.pack("<4sHHHHI", b"EWF1", 1, 16, 13, 3, 1) + struct.pack("<IIBBBbb", 0x1F600, 0, 8, 0, 0, 0, 0)
        for bad in (b"", src[:15], src[:40], src[:-1], b"EWF2" + src[4:], big):
            with self.assertRaises(ewf_pack.PackError):
                ewf_pack.pack(bad)
        packed = ewf_pack.pack(src)
        f = Font()
        for bad in (packed[:40], packed[:-1], b"EWF1" + packed[4:], packed[:4] + b"\x02" + packed[5:]):
            self.assertEqual(self.lib.ew_font_open(ctypes.byref(f), bad, len(bad)), -1)

    def test_corrupt_files_stay_inside_their_buffer(self):
        """tests/c/ew_font_fuzz.c：每一種截斷、1,500 份翻轉過的檔案，都緊貼 PROT_NONE 保護頁。"""
        d = Path(self.dir.name)
        exe, font = d / "fuzz", d / "packed.ewf"
        subprocess.run([shutil.which("cc"), "-std=gnu11", "-O1", "-Wall", "-I" + str(ROOT / "firmware/ew_font"), str(ROOT / "tests/c/ew_font_fuzz.c"),
                        str(ROOT / "firmware/ew_font/ew_font.c"), "-o", str(exe)], check=True)
        font.write_bytes(ewf_pack.pack(ewf1()))
        r = subprocess.run([str(exe), str(font)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertRegex(r.stdout, r"^OK opened=[1-9]")


if __name__ == "__main__":
    unittest.main()
