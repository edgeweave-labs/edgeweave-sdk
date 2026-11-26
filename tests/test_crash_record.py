"""The identity of a crash record (firmware/ew_system/panic_record.c, portable pure functions compiled to a .so): ack_crash names the record it clears by this number,
and the comparison of the crashed image with the running one tells a rolled-back crash from a crash of the running image."""
import ctypes
import unittest

from tests.support import build

BT_MAX = 16


class PanicIn(ctypes.Structure):
    _fields_ = [("task", ctypes.c_char_p), ("cause", ctypes.c_uint32), ("pc", ctypes.c_uint32), ("vaddr", ctypes.c_uint32),
                ("bt", ctypes.c_uint32 * BT_MAX), ("depth", ctypes.c_uint32), ("corrupted", ctypes.c_int),
                ("app_sha", ctypes.c_char_p), ("reset", ctypes.c_char_p)]


def lib():
    L = ctypes.CDLL(str(build("build/libew_panic.so")))
    L.ew_panic_id.restype = ctypes.c_uint32
    L.ew_panic_id.argtypes = [ctypes.POINTER(PanicIn)]
    L.ew_panic_same_image.restype = ctypes.c_int
    L.ew_panic_same_image.argtypes = [ctypes.c_char_p, ctypes.c_char_p]
    return L


BASE = dict(task=b"ui", cause=28, pc=0x4200AB12, vaddr=0x10, app_sha=b"1a2b3c4d", reset=b"panic", bt=[0x4200AB12, 0x42001234, 0x420099AA])


def ident(**over):
    kw = dict(BASE, **over)
    bt = kw.pop("bt")
    p = PanicIn(depth=len(bt), **kw)
    for i, a in enumerate(bt):
        p.bt[i] = a
    return lib().ew_panic_id(ctypes.byref(p))


class CrashId(unittest.TestCase):
    def test_it_is_never_zero_and_does_not_change_between_calls(self):
        self.assertNotEqual(ident(), 0)
        self.assertEqual(ident(), ident())
        self.assertNotEqual(lib().ew_panic_id(None), 0)

    def test_every_fact_of_the_crash_changes_it(self):
        base = ident()
        for over in (dict(task=b"net"), dict(cause=29), dict(pc=0x4200AB14), dict(vaddr=0x14), dict(app_sha=b"ffffffff"),
                     dict(bt=[0x4200AB12, 0x42001234]), dict(bt=[0x4200AB12, 0x42001234, 0x420099AB]), dict(bt=[0x42001234, 0x4200AB12, 0x420099AA]), dict(bt=[])):
            self.assertNotEqual(ident(**over), base, over)

    def test_what_is_not_a_fact_of_the_crash_does_not(self):
        self.assertEqual(ident(reset=b"int_wdt"), ident())
        self.assertEqual(ident(corrupted=1), ident())

    def test_a_missing_task_or_sha_still_gives_an_id(self):
        self.assertNotEqual(ident(task=None, app_sha=None), 0)
        self.assertNotEqual(ident(task=None), ident())


class SameImage(unittest.TestCase):
    def test_same_prefix_is_the_same_image(self):
        self.assertEqual(lib().ew_panic_same_image(b"1a2b3c4d", b"1a2b3c4d"), 1)
        self.assertEqual(lib().ew_panic_same_image(b"1a2b3c4d", b"1a2b3c4d5e6f"), 1)      # the shorter one decides how much is compared

    def test_a_different_prefix_is_another_image(self):
        self.assertEqual(lib().ew_panic_same_image(b"1a2b3c4d", b"1a2b3c4e"), 0)

    def test_not_knowing_is_not_a_no(self):
        self.assertEqual(lib().ew_panic_same_image(None, b"1a2b3c4d"), -1)
        self.assertEqual(lib().ew_panic_same_image(b"1a2b3c4d", None), -1)
        self.assertEqual(lib().ew_panic_same_image(b"", b"1a2b3c4d"), -1)


if __name__ == "__main__":
    unittest.main()
