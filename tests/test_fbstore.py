"""fbstore（firmware/idf/common/ew_fbstore）：面板內容的輪寫槽。分區放在記憶體裡（tests/fbstore_stub），原始碼本身在主機上編來跑。

為什麼要測：E1002 的畫面存檔是 192,000 bytes（800×480×4bit），舊版的做法（整個槽讀進 12KB 的靜態緩衝來驗 CRC、槽大小寫死 0x3000）放不下；
新版槽大小由分區大小決定、CRC 分塊驗。同一份程式也要給 epd154g 用，它的版面（5 個 0x3000 的槽）不能變。
"""
import ctypes
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from tests.support import ROOT

SRC = ROOT / "firmware" / "idf" / "common" / "ew_fbstore" / "fbstore.c"
STUB = ROOT / "tests" / "fbstore_stub"

_dir = None
_lib = None


def lib():
    global _dir, _lib
    if _lib is None:
        _dir = Path(tempfile.mkdtemp(dir="/var/tmp", prefix="edgeweave-fbstore-"))
        so = _dir / "libfbstore_test.so"
        subprocess.run(["cc", "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", "-fPIC", "-shared", "-I%s" % STUB,
                        "-I%s" % (SRC.parent / "include"), str(SRC), str(STUB / "fake_partition.c"), "-o", str(so)], check=True)
        _lib = ctypes.CDLL(str(so))
        _lib.fake_reset.argtypes = [ctypes.c_uint32]
        _lib.fake_fail_write_after.argtypes = [ctypes.c_int]
        _lib.fake_corrupt.argtypes = [ctypes.c_uint32]
        _lib.fake_peek.argtypes = [ctypes.c_uint32]
        _lib.fake_peek.restype = ctypes.c_uint32
        _lib.fake_poke.argtypes = [ctypes.c_uint32, ctypes.c_char_p, ctypes.c_uint32]
        _lib.fbstore_get.argtypes = [ctypes.c_char_p, ctypes.c_size_t]
        _lib.fbstore_put.argtypes = [ctypes.c_char_p, ctypes.c_size_t]
    return _lib


def tearDownModule():
    if _dir is not None:
        shutil.rmtree(_dir, ignore_errors=True)


def picture(seed, n):
    return bytes((seed * 31 + i * 7) % 251 for i in range(n))


def get(L, cap):
    buf = ctypes.create_string_buffer(cap)
    n = L.fbstore_get(buf, cap)
    return None if n < 0 else buf.raw[:n]


class E1002Sized(unittest.TestCase):
    """E1002 的分區：0xEB000，五個 0x2F000 的槽，每槽放得下 192,000 bytes＋16 bytes 標頭。"""

    def setUp(self):
        self.L = lib()
        self.L.fake_reset(0xEB000)

    def test_a_full_800x480_4bit_picture_round_trips(self):
        pic = picture(1, 192000)
        self.assertEqual(self.L.fbstore_put(pic, len(pic)), 0)
        self.assertEqual(get(self.L, 192000), pic)

    def test_nothing_stored_means_no_picture(self):
        self.assertIsNone(get(self.L, 192000))

    def test_the_newest_of_many_writes_wins_across_the_five_slots(self):
        pics = [picture(s, 192000) for s in range(1, 8)]
        for p in pics:
            self.assertEqual(self.L.fbstore_put(p, len(p)), 0)
        self.assertEqual(get(self.L, 192000), pics[-1])

    def test_slots_rotate_so_wear_is_spread(self):
        offsets = set()
        for s in range(5):
            p = picture(s, 1000)
            self.assertEqual(self.L.fbstore_put(p, len(p)), 0)
            offsets |= {o for o in range(0, 0xEB000, 0x2F000) if self.L.fake_peek(o) == 0x42}      # 標頭 magic "EWFB" 的第一個位元組（小端 0x42）
        self.assertEqual(offsets, {0, 0x2F000, 2 * 0x2F000, 3 * 0x2F000, 4 * 0x2F000})

    def test_a_picture_bigger_than_one_slot_is_refused(self):
        self.assertEqual(self.L.fbstore_put(b"\x01" * 0x2F000, 0x2F000), -1)                     # 連標頭放不下
        self.assertEqual(self.L.fbstore_put(b"\x01" * (0x2F000 - 16), 0x2F000 - 16), 0)          # 剛好放得下

    def test_a_corrupt_newest_slot_falls_back_to_the_previous_picture(self):
        a, b = picture(1, 192000), picture(2, 192000)
        self.L.fbstore_put(a, len(a))
        self.L.fbstore_put(b, len(b))
        self.L.fake_corrupt(0x2F000 + 16 + 100000)                # 第二個槽（b）資料中間壞掉
        self.assertEqual(get(self.L, 192000), a)                 # 退回前一張，不是回傳壞的、也不是空白
        self.L.fake_corrupt(0 + 16 + 5)                           # 第一個槽也壞了
        self.assertIsNone(get(self.L, 192000))

    def test_power_loss_before_the_header_is_written_keeps_the_old_picture(self):
        a, b = picture(1, 192000), picture(2, 192000)
        self.L.fbstore_put(a, len(a))
        self.L.fake_fail_write_after(1)                           # 資料寫成功、標頭那一次寫入失敗（模擬斷電）
        self.assertEqual(self.L.fbstore_put(b, len(b)), -1)
        self.assertEqual(get(self.L, 192000), a)

    def test_a_reader_with_a_small_buffer_gets_nothing_instead_of_a_truncated_picture(self):
        p = picture(3, 192000)
        self.L.fbstore_put(p, len(p))
        self.assertIsNone(get(self.L, 1000))


class Epd154gLayoutIsUnchanged(unittest.TestCase):
    """epd154g 的 64KB 分區：五個 0x3000 的槽（舊程式的 SLOT_BYTES）；10,000 bytes 的畫面照舊存得下。"""

    def setUp(self):
        self.L = lib()
        self.L.fake_reset(0x10000)

    def test_slots_are_12kb_and_a_10000_byte_picture_fits(self):
        p = picture(4, 10000)
        self.assertEqual(self.L.fbstore_put(p, len(p)), 0)
        self.assertEqual(get(self.L, 10000), p)
        self.assertEqual(self.L.fbstore_put(b"\x01" * (0x3000 - 16 + 1), 0x3000 - 16 + 1), -1)
        self.assertEqual(self.L.fbstore_put(b"\x01" * (0x3000 - 16), 0x3000 - 16), 0)

    def test_the_old_on_flash_format_is_still_read(self):
        """舊程式寫出來的槽（標頭 16 bytes：magic "EWFB"、seq、len、crc；crc＝esp_rom_crc32_le(0, 資料)，和 zlib.crc32 同語意）要讀得回來：
        已經在裝置上的畫面不會因為換成共用元件而丟。"""
        import struct
        import zlib
        data = picture(5, 9000)
        head = struct.pack("<IIII", 0x45574642, 7, len(data), zlib.crc32(data))
        blob = head + data
        self.L.fake_poke(2 * 0x3000, blob, len(blob))             # 舊版的第 3 個槽位
        self.assertEqual(get(self.L, 10000), data)
        newer = picture(6, 8000)
        self.assertEqual(self.L.fbstore_put(newer, len(newer)), 0)    # 接著寫到下一個槽，序號接在 7 後面
        self.assertEqual(get(self.L, 10000), newer)


if __name__ == "__main__":
    unittest.main()
