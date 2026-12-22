"""The log of a trial boot (firmware/ew_system/ew_triallog.c, portable C compiled to a .so): a new image that has not been marked valid keeps this boot's log in flash, outside the remote log's ring
buffer, so that the old image that comes back after a rollback can hand it to the Hub; the Hub's ack is what clears it; marking the image valid stops it.
The flash is a model of NOR flash that counts every program and erase and refuses what real flash refuses (a program that turns a 0 bit back into 1, a page programmed twice)."""
import ctypes
import unittest

from tests.support import build

SECTOR, PAGE = 4096, 256
BURST, RATE = 32768, 16


class Flash:
    """NOR flash model. A page may be programmed once between erases (the C code promises it), bits only go 1 -> 0."""

    def __init__(self, sectors=7):
        self.mem = bytearray(b"\xff" * (sectors * SECTOR))
        self.programs = []          # (offset, length)
        self.erases = []
        self.page_writes = {}       # page index -> programs since its sector was erased
        self.fail_write = False
        self.fail_erase = False

    def read(self, off, n):
        return bytes(self.mem[off:off + n])

    def write(self, off, data):
        assert off // PAGE == (off + len(data) - 1) // PAGE, "a program crosses a page"
        p = off // PAGE
        self.page_writes[p] = self.page_writes.get(p, 0) + 1
        assert self.page_writes[p] == 1, "page %d programmed twice" % p
        for i, b in enumerate(data):
            assert self.mem[off + i] & b == b, "a program turned a 0 bit back into 1 at %d" % (off + i)
            self.mem[off + i] &= b
        self.programs.append((off, len(data)))

    def erase(self, off):
        assert off % SECTOR == 0
        self.mem[off:off + SECTOR] = b"\xff" * SECTOR
        for p in range(off // PAGE, off // PAGE + SECTOR // PAGE):
            self.page_writes.pop(p, None)
        self.erases.append(off)

    @property
    def writes_bytes(self):
        return sum(n for _, n in self.programs)


class Chunk(ctypes.Structure):
    _fields_ = [("len", ctypes.c_uint32), ("next", ctypes.c_uint32), ("epoch", ctypes.c_uint32), ("dropped", ctypes.c_uint32), ("more", ctypes.c_int)]


class Page(ctypes.Structure):
    _fields_ = [("id", ctypes.c_uint32), ("version", ctypes.c_char * 32), ("app", ctypes.c_char * 12), ("reset", ctypes.c_char * 16), ("size", ctypes.c_uint32),
                ("omitted", ctypes.c_uint32), ("len", ctypes.c_uint32), ("next", ctypes.c_uint32), ("more", ctypes.c_int)]


READ = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_void_p, ctypes.c_size_t)
WRITE = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_void_p, ctypes.c_size_t)
ERASE = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32)
SOURCE = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_int, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(Chunk))


class FlashC(ctypes.Structure):
    _fields_ = [("ctx", ctypes.c_void_p), ("read", READ), ("write", WRITE), ("erase", ERASE), ("size", ctypes.c_uint32),
                ("erase_gate", ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p))]


def lib():
    L = ctypes.CDLL(str(build("build/libew_triallog.so")))
    L.ew_tl_sizeof.restype = ctypes.c_size_t
    L.ew_tl_init.argtypes = [ctypes.c_void_p, ctypes.POINTER(FlashC)]
    L.ew_tl_end_previous.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    L.ew_tl_begin.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint32]
    L.ew_tl_pump.argtypes = [ctypes.c_void_p, ctypes.c_uint32, SOURCE, ctypes.c_void_p, ctypes.c_int]
    L.ew_tl_pump.restype = ctypes.c_uint32
    L.ew_tl_validate.argtypes = [ctypes.c_void_p]
    L.ew_tl_running_valid.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    L.ew_tl_read.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(Page)]
    L.ew_tl_ack.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
    return L


L = lib()


class Log:
    """A scripted remote log: lines get a sequence number; a read gives whole lines, newest first for the tail, oldest first after a cursor."""

    def __init__(self):
        self.lines = []          # [(seq, text)]
        self.seq = 0
        self.reads = 0
        self.floor = 0           # lines with seq <= floor were overwritten

    def add(self, text):
        self.seq += 1
        self.lines.append((self.seq, text))

    def callback(self):
        def src(_ctx, has_after, after, epoch, text, cap, out):
            self.reads += 1
            assert has_after == 1, "the trial log always reads after a cursor (0 = from the oldest line)"
            dropped = max(0, self.floor - after)
            after = max(after, self.floor)
            sel, more, used = [], False, 0
            for s, t in self.lines:
                if s <= after:
                    continue
                if used + len(t) + 1 > cap:
                    more = True
                    break
                sel.append((s, t))
                used += len(t) + 1
            data = "".join(t + "\n" for _, t in sel).encode("latin-1")
            ctypes.memmove(text, data, len(data))
            out.contents.len = len(data)
            out.contents.next = sel[-1][0] if sel else after
            out.contents.epoch = 7
            out.contents.dropped = dropped
            out.contents.more = 1 if more else 0
            return 0
        self._cb = SOURCE(src)
        return self._cb


class Dev:
    """One boot of a device over a flash that outlives it."""

    def __init__(self, flash, sectors=None):
        self.flash = flash
        self.t = ctypes.create_string_buffer(L.ew_tl_sizeof())
        f = flash
        self._r = READ(lambda c, off, buf, n: (ctypes.memmove(buf, f.read(off, n), n), 0)[1])
        self._w = WRITE(lambda c, off, buf, n: self._write(off, ctypes.string_at(buf, n)))
        self._e = ERASE(lambda c, off: self._erase(off))
        self.fl = FlashC(None, self._r, self._w, self._e, len(flash.mem) if sectors is None else sectors * SECTOR)
        self.rc = L.ew_tl_init(self.t, ctypes.byref(self.fl))

    def _write(self, off, data):
        if self.flash.fail_write:
            return -1
        self.flash.write(off, data)
        return 0

    def _erase(self, off):
        if self.flash.fail_erase:
            return -1
        self.flash.erase(off)
        return 0

    def end_previous(self, reset=b"software"):
        return L.ew_tl_end_previous(self.t, reset)

    def begin(self, version=b"v0.2.32", app=b"1a2b3c4d", now=0):
        return L.ew_tl_begin(self.t, version, app, now)

    def pump(self, log, now, force=0):
        return L.ew_tl_pump(self.t, now, log.callback(), None, force)

    def running_valid(self, app):
        return L.ew_tl_running_valid(self.t, app)

    def validate(self):
        return L.ew_tl_validate(self.t)

    def read(self, offset=0, cap=2400):
        buf = ctypes.create_string_buffer(cap + 1)
        pg = Page()
        rc = L.ew_tl_read(self.t, offset, buf, cap, ctypes.byref(pg))
        return rc, pg, buf.raw[:pg.len].decode("latin-1")

    def read_all(self, cap=2400):
        out, off, pages = "", 0, 0
        while True:
            rc, pg, text = self.read(off, cap)
            if rc != 1:
                return rc, None, None
            out += text
            pages += 1
            if not pg.more:
                return 1, pg, out
            assert pg.next > off, "a page made no progress"
            off = pg.next

    def ack(self, i):
        return L.ew_tl_ack(self.t, i)


def boot_lines(log, n, start=0, tag="wifi"):
    for i in range(start, start + n):
        log.add("I (%d) %s: line %d of the trial boot" % (1000 + i * 10, tag, i))


def trial(flash=None, n=30):
    """A trial boot that logs n lines, then restarts by itself (the planned restart flushes the rest)."""
    flash = flash or Flash()
    log = Log()
    log.add("=== boot #5 reset=software kept=0 ===")
    boot_lines(log, n)
    d = Dev(flash)
    d.end_previous(b"power_on")
    d.begin(now=0)
    d.pump(log, 100, force=1)
    return flash, log, d


class EraseGate(unittest.TestCase):
    """內容 sector 的抹除閘（除錯 log 的每小時上限）：閘關著時不抹、不寫、也不算壞（之後閘開了同一份 log 照樣寫得進去）；控制 sector 的抹除不經過閘。"""

    def test_a_closed_gate_holds_the_write_without_breaking_it(self):
        flash = Flash()
        log = Log()
        log.add("=== boot #5 reset=software kept=0 ===")
        boot_lines(log, 30)
        d = Dev.__new__(Dev)
        d.flash = flash
        d.t = ctypes.create_string_buffer(L.ew_tl_sizeof())
        f = flash
        d._r = READ(lambda c, off, buf, n: (ctypes.memmove(buf, f.read(off, n), n), 0)[1])
        d._w = WRITE(lambda c, off, buf, n: d._write(off, ctypes.string_at(buf, n)))
        d._e = ERASE(lambda c, off: d._erase(off))
        gate = {"open": False}
        d._g = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p)(lambda c: 1 if gate["open"] else 0)
        d.fl = FlashC(None, d._r, d._w, d._e, len(flash.mem))
        d.fl.erase_gate = d._g
        self.assertEqual(L.ew_tl_init(d.t, ctypes.byref(d.fl)), 0)
        self.assertEqual(d.begin(now=0), 0)
        d.pump(log, 100, force=1)
        self.assertEqual(sorted(set(flash.erases)), [0], "只有控制 sector 抹過，內容 sector 一個都沒抹")
        gate["open"] = True
        d.pump(log, 200, force=1)
        self.assertGreater(len(flash.erases), 1, "閘開了就寫得進去")
        d2 = Dev(flash)
        self.assertEqual(d2.end_previous(b"software"), 1)
        rc, pg, text = d2.read_all()
        self.assertEqual(rc, 1)
        self.assertIn("line 29 of the trial boot", text)


class Roundtrip(unittest.TestCase):
    def test_a_trial_boot_that_restarts_leaves_its_log_for_the_next_boot(self):
        flash, log, _ = trial()
        old = Dev(flash)                                   # the rolled-back image boots over the same flash
        self.assertEqual(old.end_previous(b"software"), 1)
        rc, pg, text = old.read_all()
        self.assertEqual(rc, 1)
        self.assertEqual(pg.version, b"v0.2.32")
        self.assertEqual(pg.app, b"1a2b3c4d")
        self.assertEqual(pg.reset, b"software")
        self.assertNotEqual(pg.id, 0)
        self.assertEqual(pg.omitted, 0)
        want = "".join(t + "\n" for _, t in log.lines)
        self.assertEqual(text, want)

    def test_only_this_boots_lines_are_kept(self):
        flash = Flash()
        log = Log()
        for i in range(10):
            log.add("I (%d) old: the boot before" % i)
        log.add("=== boot #6 reset=software kept=10 ===")
        log.add("I (5) new: the trial boot")
        d = Dev(flash)
        d.begin()
        d.pump(log, 10, force=1)
        d2 = Dev(flash)
        d2.end_previous(b"task_wdt")
        _, pg, text = d2.read_all()
        self.assertEqual(text, "=== boot #6 reset=software kept=10 ===\nI (5) new: the trial boot\n")
        self.assertEqual(pg.reset, b"task_wdt")

    def test_the_end_reason_is_written_once_by_the_first_boot_after_the_trial(self):
        flash, _, _ = trial()
        a = Dev(flash)
        a.end_previous(b"power_on")
        b = Dev(flash)
        b.end_previous(b"software")                         # a later boot does not rewrite it
        self.assertEqual(b.read_all()[1].reset, b"power_on")

    def test_log_text_is_cleaned_and_never_has_the_erased_byte(self):
        flash = Flash()
        log = Log()
        log.add("=== boot #1 reset=power_on kept=0 ===")
        log.add("E (3) x: tab\there \x1b[0;31mred\x1b[0m \xff? end")
        d = Dev(flash)
        d.begin()
        d.pump(log, 10, force=1)
        d2 = Dev(flash)
        d2.end_previous(b"software")
        _, _, text = d2.read_all()
        self.assertNotIn("\x1b", text)
        self.assertNotIn("\xff", text)
        self.assertIn("tab here", text)

    def test_a_second_trial_replaces_the_first_and_the_old_id_acks_nothing(self):
        flash, _, d1 = trial()
        old_id = Dev(flash).read(0)[1].id
        log2 = Log()
        log2.add("=== boot #9 reset=software kept=0 ===")
        log2.add("I (1) second: the next trial")
        d2 = Dev(flash)
        d2.end_previous(b"software")
        d2.begin(version=b"v0.2.33", app=b"99999999", now=5)
        d2.pump(log2, 6, force=1)
        d3 = Dev(flash)
        d3.end_previous(b"software")
        rc, pg, text = d3.read_all()
        self.assertEqual((rc, pg.version, text), (1, b"v0.2.33", "=== boot #9 reset=software kept=0 ===\nI (1) second: the next trial\n"))
        self.assertNotEqual(pg.id, old_id)
        self.assertEqual(d3.ack(old_id), 0)
        self.assertEqual(d3.read(0)[0], 1)                  # the new one is still there

    def test_a_page_of_the_reply_ends_on_a_line_and_the_pages_add_up(self):
        flash, log, _ = trial(n=120)
        d = Dev(flash)
        d.end_previous(b"software")
        want = "".join(t + "\n" for _, t in log.lines)
        for cap in (300, 700, 2400):
            rc, pg, text = d.read_all(cap)
            self.assertEqual(text, want, cap)
        rc, pg, text = d.read(0, 300)
        self.assertTrue(pg.more)
        self.assertTrue(text.endswith("\n"))
        self.assertLessEqual(len(text), 300)

    def test_reading_past_the_end_is_an_empty_last_page(self):
        flash, _, _ = trial()
        d = Dev(flash)
        d.end_previous(b"software")
        size = d.read(0)[1].size
        rc, pg, text = d.read(size + 50)
        self.assertEqual((rc, pg.len, pg.more, text), (1, 0, 0, ""))


class Ack(unittest.TestCase):
    def test_nothing_is_cleared_until_the_hub_acks(self):
        flash, log, _ = trial()
        d = Dev(flash)
        d.end_previous(b"software")
        first = d.read_all()
        for _ in range(5):                                   # reading any number of times, from any boot, changes nothing
            self.assertEqual(Dev(flash).read_all()[2], first[2])
        before = bytes(flash.mem)
        d.read_all()
        self.assertEqual(bytes(flash.mem), before)

    def test_the_ack_clears_exactly_that_one_and_costs_no_erase(self):
        flash, _, _ = trial()
        d = Dev(flash)
        d.end_previous(b"software")
        i = d.read(0)[1].id
        self.assertEqual(d.ack(i + 1), 0)
        self.assertEqual(d.read(0)[0], 1)
        erases = len(flash.erases)
        self.assertEqual(d.ack(i), 1)
        self.assertEqual(len(flash.erases), erases)
        self.assertEqual(d.read(0)[0], 0)
        self.assertEqual(Dev(flash).read(0)[0], 0)           # also after the next boot
        self.assertEqual(d.ack(i), 0)

    def test_a_failed_ack_leaves_the_evidence(self):
        flash, _, _ = trial()
        d = Dev(flash)
        d.end_previous(b"software")
        i = d.read(0)[1].id
        flash.fail_write = True
        self.assertEqual(d.ack(i), -1)
        flash.fail_write = False
        self.assertEqual(d.read(0)[0], 1)


class Validated(unittest.TestCase):
    def test_a_valid_image_is_no_evidence_and_nothing_more_is_written(self):
        flash = Flash()
        log = Log()
        log.add("=== boot #5 reset=software kept=0 ===")
        boot_lines(log, 10)
        d = Dev(flash)
        d.begin(now=0)
        d.pump(log, 50)
        self.assertEqual(d.validate(), 0)
        marks = (len(flash.programs), len(flash.erases), bytes(flash.mem))
        reads = log.reads
        boot_lines(log, 400, start=100)
        for t in range(100, 100000, 997):
            self.assertEqual(d.pump(log, t), 0)
            self.assertEqual(d.pump(log, t, force=1), 0)
        self.assertEqual((len(flash.programs), len(flash.erases), bytes(flash.mem)), marks)
        self.assertEqual(log.reads, reads, "a valid image does not even read the log")
        self.assertEqual(d.validate(), 0)                    # the node core calls it at every connection
        self.assertEqual(len(flash.programs), marks[0])
        self.assertEqual(d.read(0)[0], 0)
        d2 = Dev(flash)
        self.assertEqual(d2.end_previous(b"software"), 0)
        self.assertEqual(d2.read(0)[0], 0)

    def test_a_power_cut_between_the_bootloader_and_the_log_leaves_no_evidence_against_a_good_image(self):
        """The bootloader is told first (when that fails the image is still on trial, and its log is the evidence). The boot after a cut runs the same image, not on trial any more."""
        def cut():
            flash, log = Flash(), Log()
            log.add("=== boot #5 reset=software kept=0 ===")
            boot_lines(log, 10)
            d = Dev(flash)
            d.begin(app=b"1a2b3c4d")
            d.pump(log, 50, force=1)
            return Dev(flash)
        d = cut()
        self.assertEqual(d.running_valid(b"1a2b3c4d"), 1)
        self.assertEqual((d.end_previous(b"power_on"), d.read(0)[0]), (0, 0))
        for other in (b"99999999", b""):                     # the image before it: this is what the log is kept for
            d = cut()
            self.assertEqual(d.running_valid(other), 0, other)
            self.assertEqual((d.end_previous(b"software"), d.read(0)[0]), (1, 1), other)
        d = cut()                                            # the old image has ended it: the new one, installed again later and valid, does not take that back
        d.end_previous(b"panic")
        self.assertEqual(d.running_valid(b"1a2b3c4d"), 0)
        self.assertEqual(d.read(0)[0], 1)

    def test_validating_costs_one_small_write_and_no_erase(self):
        flash = Flash()
        log = Log()
        d = Dev(flash)
        d.begin()
        e, p = len(flash.erases), len(flash.programs)
        d.validate()
        self.assertEqual((len(flash.erases), len(flash.programs)), (e, p + 1))

    def test_a_boot_that_is_not_a_trial_writes_and_reads_nothing(self):
        flash = Flash()
        log = Log()
        boot_lines(log, 50)
        d = Dev(flash)
        self.assertEqual(d.end_previous(b"power_on"), 0)
        self.assertEqual(d.pump(log, 1000, force=1), 0)
        self.assertEqual(d.validate(), 0)
        self.assertEqual((flash.programs, flash.erases, log.reads), ([], [], 0))
        self.assertEqual(d.read(0)[0], 0)

    def test_the_log_of_a_trial_that_is_still_running_is_not_offered(self):
        flash = Flash()
        log = Log()
        log.add("=== boot #5 reset=software kept=0 ===")
        d = Dev(flash)
        d.begin()
        d.pump(log, 10, force=1)
        self.assertEqual(d.read(0)[0], 0)


class Wear(unittest.TestCase):
    def test_not_every_line_is_a_write(self):
        flash = Flash()
        log = Log()
        log.add("=== boot #5 reset=software kept=0 ===")
        d = Dev(flash)
        d.begin(now=0)
        for sec in range(1, 31):                             # 30 seconds, 20 lines a second (about 1.7 KB/s)
            boot_lines(log, 20, start=sec * 20)
            d.pump(log, sec * 1000)
        lines = len(log.lines)
        self.assertEqual(lines, 601)
        text = sum(len(t) + 1 for _, t in log.lines)
        # whole pages only, each programmed once (the flash model enforces it); far fewer writes than lines
        self.assertLessEqual(len(flash.programs), text // PAGE + 2)
        self.assertLess(len(flash.programs), lines // 5)
        self.assertLessEqual(len(flash.erases), 2 + text // EW_PAYLOAD + 1)

    def test_a_stuck_trial_cannot_wear_the_flash_out(self):
        flash = Flash()
        log = Log()
        log.add("=== boot #5 reset=software kept=0 ===")
        d = Dev(flash)
        d.begin(now=0)
        hours = 12
        for step in range(hours * 3600 // 2):                # a log of 100 bytes a line, 10 lines a second, for half a day
            t = step * 2000
            boot_lines(log, 20, start=step * 20)
            log.floor = max(log.floor, log.seq - 40)         # the remote log's ring buffer only holds the newest lines
            d.pump(log, t)
        seconds = hours * 3600
        budget = BURST + RATE * seconds + 2 * PAGE
        pages_written = sum(1 for _ in flash.programs)
        self.assertLessEqual(pages_written * PAGE, budget)
        sector_erases = len(flash.erases)
        self.assertLessEqual(sector_erases, 2 + budget // 4080 + 1)
        most = max(flash.erases.count(o) for o in set(flash.erases))
        self.assertLessEqual(most, sector_erases // 5 + 2)    # spread over the ring: no sector takes it all (sector 0 and the head only once)

    def test_a_planned_restart_writes_what_is_left_whatever_the_budget(self):
        flash = Flash()
        log = Log()
        log.add("=== boot #5 reset=software kept=0 ===")
        d = Dev(flash)
        d.begin(now=0)
        for step in range(40):                               # burn the whole budget first
            boot_lines(log, 100, start=step * 100)
            log.floor = max(log.floor, log.seq - 120)        # the remote log's ring buffer only holds the newest lines
            d.pump(log, 1000 + step)
        before = len(flash.programs)
        log.add("E (99999) app: the last words before the restart")
        d.pump(log, 1100, force=0)
        d.pump(log, 1100, force=1)
        self.assertGreater(len(flash.programs), before)
        d2 = Dev(flash)
        d2.end_previous(b"software")
        text = d2.read_all()[2]
        self.assertTrue(text.endswith("the last words before the restart\n"))

    def test_the_quiet_tail_is_written_after_a_few_seconds(self):
        flash = Flash()
        log = Log()
        log.add("=== boot #5 reset=software kept=0 ===")
        log.add("E (50) wifi: no hub, giving up")
        d = Dev(flash)
        d.begin(now=0)
        d.pump(log, 1000)
        n = len(flash.programs)
        d.pump(log, 3000)
        self.assertEqual(len(flash.programs), n)             # less than a page and not quiet for long enough: still in RAM
        d.pump(log, 7000)
        self.assertEqual(len(flash.programs), n + 1)
        d2 = Dev(flash)
        d2.end_previous(b"task_wdt")                          # a reset that gave no chance to flush
        self.assertIn("no hub, giving up", d2.read_all()[2])

    def test_it_survives_a_flash_that_fails(self):
        flash = Flash()
        log = Log()
        log.add("=== boot #5 reset=software kept=0 ===")
        boot_lines(log, 100)
        d = Dev(flash)
        flash.fail_erase = True
        self.assertEqual(d.begin(), -1)
        self.assertEqual(d.pump(log, 100, force=1), 0)
        flash.fail_erase = False
        d = Dev(flash)
        self.assertEqual(d.begin(), 0)
        flash.fail_write = True
        d.pump(log, 100, force=1)
        flash.fail_write = False
        n = len(flash.programs)
        self.assertEqual(d.pump(log, 200, force=1), 0)        # after an error this boot stops writing
        self.assertEqual(len(flash.programs), n)


EW_PAYLOAD = 4080


class Ring(unittest.TestCase):
    def long_trial(self, lines, sectors=7):
        flash = Flash(sectors)
        log = Log()
        log.add("=== boot #5 reset=software kept=0 ===")
        d = Dev(flash)
        d.begin(now=0)
        for i in range(lines // 10):
            boot_lines(log, 10, start=i * 10)
            log.floor = max(log.floor, log.seq - 40)         # the remote log's ring buffer (4 KB in RTC memory) only holds the newest lines
            d.pump(log, 1000 * (i + 1))
        d.pump(log, 10**7, force=1)
        return flash, log, d

    def test_a_long_log_keeps_the_start_and_the_end_and_says_what_was_left_out(self):
        flash, log, _ = self.long_trial(2000)
        d = Dev(flash)
        d.end_previous(b"software")
        rc, pg, text = d.read_all()
        self.assertEqual(rc, 1)
        self.assertGreater(pg.omitted, 0)
        self.assertTrue(text.startswith("=== boot #5"), text[:80])
        self.assertIn("line 0 of the trial boot", text)
        self.assertIn("line 1999 of the trial boot", text)
        self.assertTrue(text.endswith("\n"))
        for l in text.splitlines():                            # every kept line is whole
            self.assertTrue(l.startswith(("I (", "===", "[triallog]")), l)
        self.assertGreaterEqual(len(text), 16 * 1024 + 3 * 1024, "head 4 KB plus at least the last 16 KB")

    def test_the_end_of_the_log_is_never_older_than_sixteen_kilobytes(self):
        flash, log, _ = self.long_trial(5000)
        d = Dev(flash)
        d.end_previous(b"software")
        _, pg, text = d.read_all()
        last = [t for _, t in log.lines][-1]
        self.assertGreaterEqual(len(text.encode()) - 4 * 1024, 16 * 1024 - 200)
        self.assertEqual(text.splitlines()[-1], last)

    def test_the_ring_is_erased_one_sector_at_a_time_as_it_is_reached(self):
        flash, _, _ = self.long_trial(40)
        self.assertEqual(sorted(set(flash.erases)), [0, SECTOR])        # a short log: the control sector and the head, nothing else
        flash2, _, _ = self.long_trial(2000)
        self.assertEqual(set(flash2.erases), {o * SECTOR for o in range(7)})

    def test_an_old_lap_of_a_previous_trial_is_not_mistaken_for_this_one(self):
        flash, _, _ = self.long_trial(2000)
        log = Log()
        log.add("=== boot #8 reset=software kept=0 ===")
        log.add("I (1) tiny: the second trial is short")
        d = Dev(flash)
        d.end_previous(b"software")
        d.begin(version=b"v0.2.40", now=0)
        d.pump(log, 10, force=1)
        d2 = Dev(flash)
        d2.end_previous(b"software")
        rc, pg, text = d2.read_all()
        self.assertEqual(text, "=== boot #8 reset=software kept=0 ===\nI (1) tiny: the second trial is short\n")
        self.assertEqual(pg.omitted, 0)

    def test_lines_lost_before_they_were_saved_are_noted(self):
        flash = Flash()
        log = Log()
        log.add("=== boot #5 reset=software kept=0 ===")
        boot_lines(log, 10)
        d = Dev(flash)
        d.begin(now=0)
        d.pump(log, 100)
        boot_lines(log, 50, start=100)
        log.floor = log.seq - 5                                # the remote log's ring buffer overwrote 45 of them
        d.pump(log, 200, force=1)
        d2 = Dev(flash)
        d2.end_previous(b"software")
        self.assertIn("[triallog] 4", d2.read_all()[2])
        self.assertIn("log lines were overwritten before they were saved", d2.read_all()[2])


class Setup(unittest.TestCase):
    def test_a_region_that_is_the_wrong_size_does_nothing(self):
        for sectors in (4, 17):
            d = Dev(Flash(max(sectors, 17)), sectors=sectors)
            self.assertEqual(d.rc, -1)
            self.assertEqual(d.begin(), -1)
            self.assertEqual(d.end_previous(), 0)
        odd = Dev(Flash(8))
        odd.fl.size = 7 * SECTOR + 1
        self.assertEqual(L.ew_tl_init(odd.t, ctypes.byref(odd.fl)), -1)

    def test_the_smallest_region_works(self):
        flash = Flash(5)
        log = Log()
        log.add("=== boot #5 reset=software kept=0 ===")
        boot_lines(log, 400)
        d = Dev(flash)
        d.begin()
        d.pump(log, 10**6, force=1)
        d2 = Dev(flash)
        d2.end_previous(b"software")
        rc, pg, text = d2.read_all()
        self.assertEqual(rc, 1)
        self.assertIn("line 399", text)
        self.assertTrue(text.startswith("=== boot #5"))


if __name__ == "__main__":
    unittest.main()
