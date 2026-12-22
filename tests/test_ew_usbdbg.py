"""The USB debug line protocol: the device's engine (firmware/ew_system/ew_usbdbg.c, pure C, driven through ctypes) against the host's (link/usbdebug.py). Both sides are the ones that ship.
The line shares the serial console with the log: a frame is found between log lines, a damaged frame is refused and asked for again, and nothing is taken from a log line."""
import ctypes
import os
import random
import termios
import tty
import unittest

from link import usbdebug as U
from link.usbport import Port
from tests.support import build

LINE = 1200


class Rx(ctypes.Structure):
    _fields_ = [("line", ctypes.c_char * LINE), ("n", ctypes.c_size_t), ("over", ctypes.c_int), ("req", ctypes.POINTER(ctypes.c_uint8)), ("req_cap", ctypes.c_size_t),
                ("req_len", ctypes.c_size_t), ("id", ctypes.c_uint32), ("seq", ctypes.c_uint32), ("open", ctypes.c_int)]


class Tx(ctypes.Structure):
    _fields_ = [("id", ctypes.c_uint32), ("data", ctypes.POINTER(ctypes.c_uint8)), ("len", ctypes.c_size_t), ("pos", ctypes.c_size_t), ("seq", ctypes.c_uint32), ("active", ctypes.c_int)]


NONE, MORE, DONE, BAD = 0, 1, 2, 3
L = None


def setUpModule():
    global L
    L = ctypes.CDLL(str(build("build/libew_usbdbg.so")))
    L.ew_ud_rx_init.argtypes = [ctypes.POINTER(Rx), ctypes.POINTER(ctypes.c_uint8), ctypes.c_size_t]
    L.ew_ud_feed.argtypes = [ctypes.POINTER(Rx), ctypes.c_uint8]
    L.ew_ud_feed.restype = ctypes.c_int
    L.ew_ud_ack.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_int]
    L.ew_ud_ack.restype = ctypes.c_size_t
    L.ew_ud_tx_begin.argtypes = [ctypes.POINTER(Tx), ctypes.c_uint32, ctypes.POINTER(ctypes.c_uint8), ctypes.c_size_t]
    L.ew_ud_tx_next.argtypes = [ctypes.POINTER(Tx), ctypes.c_char_p, ctypes.c_size_t]
    L.ew_ud_tx_next.restype = ctypes.c_size_t


class Device:
    """The engine as the transport uses it: feed bytes, collect what it says about them."""

    def __init__(self, cap=16384):
        self.rx, self.buf = Rx(), (ctypes.c_uint8 * cap)()
        L.ew_ud_rx_init(ctypes.byref(self.rx), self.buf, cap)

    def feed(self, data):
        out = []
        for b in data:
            r = L.ew_ud_feed(ctypes.byref(self.rx), b)
            if r != NONE:
                out.append(r)
        return out

    @property
    def request(self):
        return bytes(self.buf[: self.rx.req_len])


def reply_lines(rid, data):
    buf = (ctypes.c_uint8 * max(1, len(data))).from_buffer_copy(data or b"\0")
    tx, line, out = Tx(), ctypes.create_string_buffer(LINE), []
    L.ew_ud_tx_begin(ctypes.byref(tx), rid, buf, len(data))
    while True:
        n = L.ew_ud_tx_next(ctypes.byref(tx), line, LINE)
        if n == 0:
            return out
        out.append(line.raw[:n])


class Requests(unittest.TestCase):
    def test_a_short_request_arrives_whole(self):
        d = Device()
        self.assertEqual([d.feed(f) for f in U.request_frames(0x1234, b"hello")], [[DONE]])
        self.assertEqual((d.rx.id, d.request), (0x1234, b"hello"))

    def test_an_empty_and_a_long_request_arrive_whole(self):
        for n in (0, 719, 720, 721, 9000):
            data = random.Random(n).randbytes(n)
            d = Device()
            got = [d.feed(f) for f in U.request_frames(7, data)]
            self.assertEqual(got, [[MORE]] * (len(got) - 1) + [[DONE]])
            self.assertEqual(d.request, data, n)

    def test_a_frame_that_comes_twice_counts_once(self):
        data = bytes(range(256)) * 8
        d, frames = Device(), U.request_frames(9, data)
        for f in frames[:-1]:
            self.assertEqual(d.feed(f), [MORE])
            self.assertEqual(d.feed(f), [MORE])            # its acknowledgement was lost: the host sent it again
        self.assertEqual(d.feed(frames[-1]), [DONE])
        self.assertEqual(d.request, data)

    def test_a_damaged_frame_is_refused_and_the_good_one_still_counts(self):
        frames = U.request_frames(9, b"a" * 1500)
        d = Device()
        d.feed(frames[0])
        for at in (6, 12, 25, len(frames[1]) - 4):
            bad = bytearray(frames[1])
            bad[at] ^= 1
            self.assertEqual(d.feed(bytes(bad)), [BAD], at)
        self.assertEqual([d.feed(f) for f in frames[1:]], [[MORE]] * (len(frames) - 2) + [[DONE]])
        self.assertEqual(d.request, b"a" * 1500)

    def test_a_missing_frame_is_refused(self):
        frames = U.request_frames(9, b"a" * 3000)
        d = Device()
        d.feed(frames[0])
        self.assertEqual(d.feed(frames[2]), [BAD])

    def test_noise_and_other_lines_are_nothing(self):
        d = Device()
        self.assertEqual(d.feed(b"help\r\nreset\n\x00\xff\n" + b"x" * 5000 + b"\n@ew\n"), [])
        self.assertEqual(d.feed(U.request_frames(1, b"ok")[0]), [DONE])

    def test_a_request_that_does_not_fit_is_refused_not_cut(self):
        d = Device(cap=1000)
        self.assertEqual([d.feed(f) for f in U.request_frames(1, b"z" * 1500)][-1], [BAD])

    def test_random_bytes_never_make_a_request(self):
        rnd, d = random.Random(5), Device()
        for _ in range(300):
            self.assertNotIn(DONE, d.feed(b"@ewq " + rnd.randbytes(rnd.randrange(80)).replace(b"\n", b"") + b"\n"))


class Replies(unittest.TestCase):
    def roundtrip(self, data, rid=0xabcdef01):
        r = U.Receiver(rid)
        lines = reply_lines(rid, data)
        for ln in lines:
            r.feed(ln)
        self.assertTrue(r.complete)
        self.assertEqual(r.data, data)
        return lines

    def test_replies_of_every_shape_come_back_byte_for_byte(self):
        rnd = random.Random(1)
        for data in (b"", b"x", b"\0" * 384000, rnd.randbytes(20000), bytes(rnd.choice((0, 0, 0, 1)) for _ in range(30000)), b"ab" * 4000, b"".join(bytes([i % 4]) * (i % 300) for i in range(400))):
            self.roundtrip(data)

    def test_a_blank_screen_is_a_few_lines_and_noise_is_not_blown_up(self):
        self.assertLess(sum(map(len, self.roundtrip(b"\1" * 384000))), 15000)
        noise = random.Random(2).randbytes(60000)
        self.assertLess(sum(map(len, self.roundtrip(noise))), 60000 * 1.5)

    def test_no_line_is_longer_than_the_drivers_ring_takes(self):
        for ln in self.roundtrip(random.Random(3).randbytes(9000)):
            self.assertLessEqual(len(ln), U.REPLY_LINE_MAX)
            self.assertTrue(ln.startswith(b"\n") and ln.endswith(b"\n"))         # it can cut a half-written log line, and it ends its own

    def test_log_lines_between_and_around_the_frames_are_handed_over_as_log(self):
        lines = reply_lines(5, random.Random(4).randbytes(2000))
        r = U.Receiver(5)
        stream = b"I (100) power: stats" + lines[0] + b"I (101) sys: hello\r\n" + b"".join(lines[1:]) + b"tail\n"
        for i in range(0, len(stream), 7):                                        # the serial line cuts anywhere
            r.feed(stream[i:i + 7])
        self.assertTrue(r.complete)
        self.assertEqual(r.log, [b"I (100) power: stats", b"I (101) sys: hello", b"tail"])

    def test_a_lost_or_damaged_reply_frame_is_noticed(self):
        lines = reply_lines(5, random.Random(4).randbytes(4000))
        r = U.Receiver(5)
        for ln in lines[:2] + lines[3:]:
            r.feed(ln)
        self.assertFalse(r.complete)
        self.assertTrue(r.broken)
        r.restart()
        for ln in lines:                                                          # asked for again with the same id
            r.feed(ln)
        self.assertEqual(r.data, random.Random(4).randbytes(4000))

    def test_replies_to_another_request_are_ignored(self):
        r = U.Receiver(6)
        for ln in reply_lines(5, b"old") + reply_lines(6, b"new"):
            r.feed(ln)
        self.assertEqual(r.data, b"new")


class Acks(unittest.TestCase):
    def test_the_host_reads_the_devices_acknowledgements(self):
        buf = ctypes.create_string_buffer(LINE)
        for ok in (1, 0):
            n = L.ew_ud_ack(buf, LINE, 0x77, 3, ok)
            r = U.Receiver(0x77)
            r.feed(buf.raw[:n])
            self.assertEqual(r.acks, [(3, bool(ok))])


class NobodyReads(unittest.TestCase):
    """The chip's own USB port while no program on the device reads it (Debug Mode not opened there): the port is there and takes nothing. A pty nobody reads does the same once it is full."""

    def setUp(self):
        self.master, slave = os.openpty()
        tty.setraw(slave)
        self.port = Port(os.ttyname(slave))
        self.port.STALL_S = 0.05
        self.addCleanup(os.close, slave)
        self.addCleanup(os.close, self.master)
        self.addCleanup(self.port.close)

    def test_the_device_did_not_answer_and_the_cable_is_not_blamed(self):
        with self.assertRaises(TimeoutError):
            self.port.write(bytes(1 << 20))
        with self.assertRaises(U.UsbDebugError) as cm:
            while True:                                                           # the first small frames may still fit into the kernel's buffer
                U.Client(self.port).call("usb.debug", "hello")
        self.assertEqual(cm.exception.code, "no_answer")
        self.assertIn("on this port", str(cm.exception))

    def test_what_was_not_taken_is_dropped_so_that_closing_does_not_wait_for_it(self):
        from unittest import mock
        with mock.patch("link.usbport.termios.tcflush") as flush, self.assertRaises(TimeoutError):
            self.port.write(bytes(1 << 20))
        flush.assert_called_once_with(self.port.fd, termios.TCOFLUSH)


if __name__ == "__main__":
    unittest.main()
