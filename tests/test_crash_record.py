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


RISCV = 0x40000000          # EW_PANIC_RISCV: marks `cause` as a RISC-V mcause


def lines(**over):
    kw = dict(BASE, **over)
    bt = kw.pop("bt")
    p = PanicIn(depth=len(bt), **kw)
    for i, a in enumerate(bt):
        p.bt[i] = a
    buf = ((ctypes.c_char * 120) * 6)()
    L = lib()
    L.ew_panic_format.argtypes = [ctypes.POINTER(PanicIn), ctypes.c_void_p, ctypes.c_int]
    n = L.ew_panic_format(ctypes.byref(p), buf, 6)
    return [buf[i].value.decode() for i in range(n)]


class Architectures(unittest.TestCase):
    """The same number means another thing on another architecture: EXCCAUSE 5 is Alloca on Xtensa, mcause 5 is a load that was refused on RISC-V."""

    def test_an_xtensa_record_reads_as_before(self):
        self.assertEqual(lines()[0], "task=ui cause=28 LoadProhibited pc=0x4200ab12 vaddr=0x00000010 reset=panic app=1a2b3c4d")
        self.assertEqual(lines()[1], "bt 0x4200ab12 0x42001234 0x420099aa")

    def test_a_riscv_record_has_the_riscv_names_and_the_plain_number(self):
        out = lines(cause=RISCV | 5, bt=[0x4200AB12, 0x42001234])
        self.assertEqual(out[0], "task=ui cause=5 LoadAccessFault pc=0x4200ab12 vaddr=0x00000010 reset=panic app=1a2b3c4d")
        self.assertEqual(out[1], "bt 0x4200ab12 0x42001234 (scan)")               # not an unwound backtrace: the words of the stack that point into code
        for cause, name in ((0, "InstrAddrMisaligned"), (1, "InstrAccessFault"), (2, "IllegalInstruction"), (3, "Breakpoint"), (4, "LoadAddrMisaligned"), (7, "StoreAccessFault"), (11, "EcallM"), (10, "cause")):
            self.assertIn("cause=%d %s " % (cause, name), lines(cause=RISCV | cause)[0])

    def test_the_same_number_on_two_architectures_is_not_the_same_crash(self):
        self.assertNotEqual(ident(cause=5), ident(cause=RISCV | 5))


class StackScan(unittest.TestCase):
    """A RISC-V core dump summary has the stack and no backtrace: the words that point into the code are the candidates of the call path."""

    def scan(self, words, first=(), ranges=((0x42000000, 0x42100000), (0x40380000, 0x40390000)), cap=BT_MAX):
        L = lib()
        out = (ctypes.c_uint32 * BT_MAX)()
        for i, a in enumerate(first):
            out[i] = a
        r = (ctypes.c_uint32 * (2 * len(ranges)))(*[x for lo_hi in ranges for x in lo_hi])
        data = b"".join(w.to_bytes(4, "little") for w in words)
        L.ew_panic_scan_stack.restype = ctypes.c_uint32
        L.ew_panic_scan_stack.argtypes = [ctypes.c_char_p, ctypes.c_uint32, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32]
        n = L.ew_panic_scan_stack(data, len(data), r, len(ranges), out, len(first), cap)
        return list(out[:n])

    def test_only_words_inside_the_code_are_taken_in_the_order_of_the_stack(self):
        self.assertEqual(self.scan([0, 0x3FC90000, 0x42001234, 7, 0x40381111 & ~1, 0x42100000]), [0x42001234, 0x40381110])

    def test_it_continues_after_what_is_there_and_drops_a_repeated_address(self):
        self.assertEqual(self.scan([0x42000AAA, 0x42000AAA, 0x42000BBA], first=[0x42000112, 0x42000AAA]), [0x42000112, 0x42000AAA, 0x42000BBA])

    def test_it_never_writes_more_than_the_room(self):
        self.assertEqual(len(self.scan([0x42000000 + 2 * i for i in range(1, 60)], first=[0x42000500])), BT_MAX)

    def test_an_odd_address_is_not_code(self):
        self.assertEqual(self.scan([0x42001235]), [])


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
