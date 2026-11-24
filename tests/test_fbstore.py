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
        _lib.fbstore_sectors_for.argtypes = [ctypes.c_size_t]
        _lib.fbstore_sectors_for.restype = ctypes.c_uint
        _lib.fake_sector_erased.argtypes = [ctypes.c_uint32]
        for name in ("fake_erases", "fake_writes", "fake_yields", "fake_reads"):
            getattr(_lib, name).restype = ctypes.c_int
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
        self.L.fbstore_rescan()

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
        self.L.fake_fail_write_after(self.L.fbstore_sectors_for(len(b)))   # all data writes succeed, the header write (the last one) fails (power loss)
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
        self.L.fbstore_rescan()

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


class Info(ctypes.Structure):
    _fields_ = [("sectors", ctypes.c_uint), ("erase_us", ctypes.c_uint32), ("write_us", ctypes.c_uint32)]


def last_put(L):
    info = Info()
    L.fbstore_last_put(ctypes.byref(info))
    return info


class MetalioSized(unittest.TestCase):
    """The Metalio partition: 0x78000, five slots of 96 KB (24 sectors); the picture is 480x800x1bpp = 48,000 bytes plus the ghost ledger (3,000 bytes)."""
    SLOT = 0x78000 // 5 & ~0xFFF

    def setUp(self):
        self.L = lib()
        self.L.fake_reset(0x78000)
        self.L.fbstore_rescan()

    def test_sector_math_counts_the_header_and_rounds_up(self):
        f = self.L.fbstore_sectors_for
        self.assertEqual([f(0), f(1), f(4080), f(4081), f(4096 + 4080), f(4096 + 4081)], [1, 1, 1, 2, 2, 3])
        self.assertEqual(f(48000), 12)                       # 48,016 bytes
        self.assertEqual(f(51000), 13)                       # the picture with the ledger: 13 sectors, not the 24 of the whole slot
        self.assertEqual(f(self.SLOT - 16), self.SLOT // 4096)

    def test_a_put_erases_only_the_sectors_the_data_needs(self):
        pic = picture(1, 51000)
        self.assertEqual(self.L.fbstore_put(pic, len(pic)), 0)
        self.assertEqual(self.L.fake_erases(), 13)
        slot = [self.L.fake_sector_erased(i) for i in range(self.SLOT // 4096)]
        self.assertEqual(slot, [1] * 13 + [0] * 11)         # the rest of the slot is left alone
        self.assertEqual(get(self.L, 60000), pic)

    def test_a_smaller_picture_over_an_old_bigger_one_never_reads_the_stale_tail(self):
        big, small = picture(1, 90000), picture(2, 5000)
        for _ in range(5):                                   # fill every slot with the big one, then come around to the first slot again
            self.L.fbstore_put(big, len(big))
        self.assertEqual(self.L.fbstore_put(small, len(small)), 0)
        self.assertEqual(get(self.L, 90000), small)

    def test_a_put_writes_sector_by_sector_and_yields_after_each(self):
        pic = picture(3, 51000)
        self.L.fbstore_put(pic, len(pic))
        self.assertEqual(self.L.fake_yields(), 13)
        self.assertEqual(self.L.fake_writes(), 13 + 1)       # one write per sector, then the header

    def test_a_put_does_not_read_the_partition_once_the_newest_slot_is_known(self):
        a, b, c = picture(1, 48000), picture(2, 48000), picture(3, 48000)
        self.L.fbstore_put(a, len(a))                        # the first put scans (nothing there yet)
        before = self.L.fake_reads()
        self.L.fbstore_put(b, len(b))
        self.L.fbstore_put(c, len(c))
        self.assertEqual(self.L.fake_reads(), before)
        self.assertEqual(get(self.L, 48000), c)

    def test_sequence_numbers_follow_each_other_across_puts_without_a_rescan(self):
        for s in range(1, 4):
            p = picture(s, 1000)
            self.L.fbstore_put(p, len(p))
        seqs = [self.L.fake_peek(i * self.SLOT + 4) for i in range(3)]
        self.assertEqual(seqs, [1, 2, 3])

    def test_a_failed_put_keeps_the_previous_picture_and_the_next_put_succeeds(self):
        a, b, c = picture(1, 20000), picture(2, 20000), picture(3, 20000)
        self.L.fbstore_put(a, len(a))
        self.L.fake_fail_write_after(2)                      # the third write fails: power loss in the middle of the data
        self.assertEqual(self.L.fbstore_put(b, len(b)), -1)
        self.L.fake_fail_write_after(-1)                     # the power is back
        self.assertEqual(get(self.L, 20000), a)
        self.assertEqual(self.L.fbstore_put(c, len(c)), 0)
        self.assertEqual(get(self.L, 20000), c)
        self.L.fbstore_rescan()                              # what a reboot would find on the partition itself
        self.assertEqual(get(self.L, 20000), c)

    def test_after_a_reboot_the_scan_finds_the_newest_and_the_next_put_follows_it(self):
        pics = [picture(s, 4000) for s in range(1, 4)]
        for p in pics:
            self.L.fbstore_put(p, len(p))
        self.L.fbstore_rescan()
        self.assertEqual(get(self.L, 4000), pics[2])
        nxt = picture(9, 4000)
        self.L.fbstore_put(nxt, len(nxt))
        self.assertEqual(self.L.fake_peek(3 * self.SLOT + 4), 4)       # slot 3, sequence 4
        self.assertEqual(get(self.L, 4000), nxt)

    def test_a_reader_notices_a_slot_that_went_bad_after_the_scan_and_falls_back(self):
        a, b = picture(1, 8000), picture(2, 8000)
        self.L.fbstore_put(a, len(a))
        self.L.fbstore_put(b, len(b))
        self.L.fake_corrupt(self.SLOT + 16 + 100)            # bit rot in b, after the cache was filled
        self.assertEqual(get(self.L, 8000), a)

    def test_the_cost_of_a_put_is_reported_split_into_erase_and_write(self):
        pic = picture(4, 51000)
        self.L.fbstore_put(pic, len(pic))
        info = last_put(self.L)
        self.assertEqual(info.sectors, 13)
        self.assertEqual(info.erase_us, 13 * 45000)          # the fake flash takes 45 ms per erased sector
        self.assertEqual(info.write_us, (13 + 1) * 1000)     # and 1 ms per write: 13 data writes and the header


if __name__ == "__main__":
    unittest.main()
