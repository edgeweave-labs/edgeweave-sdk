import ctypes
import random
import unittest

from link import wire
from tests.support import build

# --- golden vectors ---------------------------------------------------------
# beacon：PROTOCOL.md §4（HTTP、xid 0x1234、attempt 0、RELIABLE）
# frame／HELLO／ACCEPT：deps/borrowlink/tests/host/test_wire.c 裡的 expected 陣列
GOLDEN_BEACON = bytes.fromhex("010112340000")
GOLDEN_FRAME = bytes.fromhex("123401aabb")
GOLDEN_HELLO = bytes.fromhex("010100123401020304050607080011")
GOLDEN_ACCEPT = bytes.fromhex("01001234" "1112131415161718" "0011")


class GoldenTests(unittest.TestCase):
    def test_beacon(self):
        self.assertEqual(wire.beacon_encode(1, wire.PROFILE_HTTP, 0x1234, 0, 0), GOLDEN_BEACON)
        self.assertEqual(wire.beacon_decode(GOLDEN_BEACON),
                         {"version": 1, "profile": 1, "xid": 0x1234, "attempt": 0, "flags": 0})

    def test_frame(self):
        self.assertEqual(wire.frame_encode(0x1234, wire.OP_DATA_END_MESSAGE, b"\xaa\xbb"), GOLDEN_FRAME)
        f = wire.frame_decode(GOLDEN_FRAME)
        self.assertEqual((f["seq"], f["opcode"], f["payload"]), (0x1234, 1, b"\xaa\xbb"))

    def test_hello(self):
        b = wire.hello_encode(1, wire.PROFILE_HTTP, wire.DELIVERY_RELIABLE, 0x1234, 0x0102030405060708, 0x11)
        self.assertEqual(b, GOLDEN_HELLO)
        d = wire.hello_decode(GOLDEN_HELLO)
        self.assertEqual((d["profile"], d["xid"], d["node_id"], d["max_rx_payload"]),
                         (1, 0x1234, 0x0102030405060708, 0x11))

    def test_accept(self):
        b = wire.accept_encode(1, wire.DELIVERY_RELIABLE, 0x1234, 0x1112131415161718, 0x11)
        self.assertEqual(b, GOLDEN_ACCEPT)
        d = wire.accept_decode(GOLDEN_ACCEPT)
        self.assertEqual((d["xid"], d["node_id"]), (0x1234, 0x1112131415161718))

    def test_rejections_match_protocol_text(self):
        with self.assertRaises(wire.WireError) as c:
            wire.beacon_decode(bytes.fromhex("020112340000"))
        self.assertEqual(c.exception.code, "UNSUPPORTED_VERSION")
        with self.assertRaises(wire.WireError) as c:
            wire.beacon_decode(bytes.fromhex("017f12340000"))
        self.assertEqual(c.exception.code, "UNSUPPORTED_PROFILE")
        with self.assertRaises(wire.WireError) as c:
            wire.frame_decode(bytes.fromhex("00007f"))
        self.assertEqual(c.exception.code, "UNSUPPORTED_OPCODE")
        with self.assertRaises(wire.WireError) as c:
            wire.hello_decode(GOLDEN_HELLO[:-1])
        self.assertEqual(c.exception.code, "MALFORMED")
        # HTTP profile 只允許 RELIABLE
        with self.assertRaises(wire.WireError):
            wire.hello_encode(1, wire.PROFILE_HTTP, wire.DELIVERY_REALTIME, 1, 1, 1)
        # 零值：xid、node_id、max_rx 都不能是 0
        for args in ((1, 3, 0, 0, 1, 1), (1, 3, 0, 1, 0, 1), (1, 3, 0, 1, 1, 0)):
            with self.assertRaises(wire.WireError):
                wire.hello_encode(*args)


# --- 和 wire.c 逐一比對 -------------------------------------------------------

class Beacon(ctypes.Structure):
    _fields_ = [("version", ctypes.c_uint8), ("profile", ctypes.c_uint8), ("xid", ctypes.c_uint16),
                ("attempt", ctypes.c_uint8), ("flags", ctypes.c_uint8)]


class FrameView(ctypes.Structure):
    _fields_ = [("seq", ctypes.c_uint16), ("opcode", ctypes.c_uint8),
                ("payload", ctypes.POINTER(ctypes.c_uint8)), ("payload_size", ctypes.c_size_t)]


class Hello(ctypes.Structure):
    _fields_ = [("version", ctypes.c_uint8), ("profile", ctypes.c_uint8), ("delivery", ctypes.c_uint8),
                ("xid", ctypes.c_uint16), ("node_id", ctypes.c_uint64), ("max_rx_payload", ctypes.c_uint16)]


class Accept(ctypes.Structure):
    _fields_ = [("version", ctypes.c_uint8), ("delivery", ctypes.c_uint8), ("xid", ctypes.c_uint16),
                ("node_id", ctypes.c_uint64), ("max_rx_payload", ctypes.c_uint16)]


C_ERRORS = ["OK", "ARGUMENT", "BUFFER_TOO_SMALL", "MALFORMED", "UNSUPPORTED_VERSION",
            "UNSUPPORTED_PROFILE", "UNSUPPORTED_DELIVERY", "UNSUPPORTED_OPCODE"]
U8P = ctypes.POINTER(ctypes.c_uint8)


def _buf(b):
    return (ctypes.c_uint8 * max(len(b), 1)).from_buffer_copy(bytes(b) + (b"\0" if not b else b""))


class CrossCheckTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lib = ctypes.CDLL(str(build("build/libborrowlink_wire.so")))
        L = cls.lib
        L.bl_beacon_encode.argtypes = [U8P, ctypes.c_size_t, ctypes.POINTER(Beacon)]
        L.bl_beacon_decode.argtypes = [ctypes.POINTER(Beacon), U8P, ctypes.c_size_t]
        L.bl_frame_encode.argtypes = [U8P, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t), ctypes.c_uint16,
                                      ctypes.c_uint8, U8P, ctypes.c_size_t]
        L.bl_frame_decode.argtypes = [ctypes.POINTER(FrameView), U8P, ctypes.c_size_t]
        L.bl_hello_encode.argtypes = [U8P, ctypes.c_size_t, ctypes.POINTER(Hello)]
        L.bl_hello_decode.argtypes = [ctypes.POINTER(Hello), U8P, ctypes.c_size_t]
        L.bl_accept_encode.argtypes = [U8P, ctypes.c_size_t, ctypes.POINTER(Accept)]
        L.bl_accept_decode.argtypes = [ctypes.POINTER(Accept), U8P, ctypes.c_size_t]

    # 每個 c_* 回傳 (錯誤名, 位元組或欄位 dict)；py_* 同形
    def c_beacon_encode(self, v, p, x, a, f):
        out = (ctypes.c_uint8 * 6)()
        r = self.lib.bl_beacon_encode(out, 6, ctypes.byref(Beacon(v, p, x, a, f)))
        return C_ERRORS[r], bytes(out) if r == 0 else None

    def c_beacon_decode(self, data):
        b = Beacon()
        r = self.lib.bl_beacon_decode(ctypes.byref(b), _buf(data), len(data))
        return C_ERRORS[r], ({"version": b.version, "profile": b.profile, "xid": b.xid,
                              "attempt": b.attempt, "flags": b.flags} if r == 0 else None)

    def c_frame_encode(self, seq, op, payload):
        out = (ctypes.c_uint8 * (3 + len(payload) + 1))()
        w = ctypes.c_size_t(0)
        r = self.lib.bl_frame_encode(out, len(out), ctypes.byref(w), seq, op, _buf(payload), len(payload))
        return C_ERRORS[r], bytes(out[:w.value]) if r == 0 else None

    def c_frame_decode(self, data):
        fv = FrameView()
        keep = _buf(data)          # payload 指標指進這塊，讀完前不能被回收
        r = self.lib.bl_frame_decode(ctypes.byref(fv), keep, len(data))
        if r != 0:
            return C_ERRORS[r], None
        return "OK", {"seq": fv.seq, "opcode": fv.opcode,
                      "payload": bytes(fv.payload[:fv.payload_size]) if fv.payload_size else b""}

    def c_hello_encode(self, *a):
        out = (ctypes.c_uint8 * 15)()
        r = self.lib.bl_hello_encode(out, 15, ctypes.byref(Hello(*a)))
        return C_ERRORS[r], bytes(out) if r == 0 else None

    def c_hello_decode(self, data):
        h = Hello()
        r = self.lib.bl_hello_decode(ctypes.byref(h), _buf(data), len(data))
        return C_ERRORS[r], ({"version": h.version, "profile": h.profile, "delivery": h.delivery, "xid": h.xid,
                              "node_id": h.node_id, "max_rx_payload": h.max_rx_payload} if r == 0 else None)

    def c_accept_encode(self, *a):
        out = (ctypes.c_uint8 * 14)()
        r = self.lib.bl_accept_encode(out, 14, ctypes.byref(Accept(*a)))
        return C_ERRORS[r], bytes(out) if r == 0 else None

    def c_accept_decode(self, data):
        h = Accept()
        r = self.lib.bl_accept_decode(ctypes.byref(h), _buf(data), len(data))
        return C_ERRORS[r], ({"version": h.version, "delivery": h.delivery, "xid": h.xid, "node_id": h.node_id,
                              "max_rx_payload": h.max_rx_payload} if r == 0 else None)

    @staticmethod
    def py(fn, *a):
        try:
            return "OK", fn(*a)
        except wire.WireError as e:
            return e.code, None

    def test_golden_through_c(self):
        self.assertEqual(self.c_beacon_encode(1, 1, 0x1234, 0, 0), ("OK", GOLDEN_BEACON))
        self.assertEqual(self.c_frame_encode(0x1234, 1, b"\xaa\xbb"), ("OK", GOLDEN_FRAME))
        self.assertEqual(self.c_hello_encode(1, 1, 0, 0x1234, 0x0102030405060708, 0x11), ("OK", GOLDEN_HELLO))
        self.assertEqual(self.c_accept_encode(1, 0, 0x1234, 0x1112131415161718, 0x11), ("OK", GOLDEN_ACCEPT))

    def test_beacon_matches_c(self):
        rnd = random.Random(1)
        pick = lambda xs: rnd.choice(xs)  # noqa: E731
        for _ in range(3000):
            v = pick([1, 1, 1, 2, 0, 255])
            p = pick([0, 1, 2, 3, 3, 4, 255])
            x = pick([0, 1, 0x1234, 0xFFFF])
            a = pick([0, 0, 1, 255])
            f = pick([0, 1, 2, 4, 7, 8, 0x80, 0xFF])
            self.assertEqual(self.py(wire.beacon_encode, v, p, x, a, f), self.c_beacon_encode(v, p, x, a, f),
                             (v, p, x, a, f))
            raw = bytes([v, p, x >> 8, x & 0xFF, a, f])
            self.assertEqual(self.py(wire.beacon_decode, raw), self.c_beacon_decode(raw), raw.hex())
        for n in (0, 1, 5, 7):
            raw = bytes(n)
            self.assertEqual(self.py(wire.beacon_decode, raw), self.c_beacon_decode(raw))

    def test_frame_matches_c(self):
        rnd = random.Random(2)
        for _ in range(2000):
            seq = rnd.choice([0, 1, 0x1234, 0xFFFF])
            op = rnd.choice([0, 1, 2, 3, 0x10, 0x11, 0x12, 0x13, 0x04, 0x14, 0x7F, 0xFF])
            payload = bytes(rnd.randrange(256) for _ in range(rnd.choice([0, 1, 5, 40])))
            self.assertEqual(self.py(wire.frame_encode, seq, op, payload), self.c_frame_encode(seq, op, payload))
            raw = bytes([seq >> 8, seq & 255, op]) + payload
            self.assertEqual(self.py(wire.frame_decode, raw), self.c_frame_decode(raw))
        for n in (0, 1, 2):
            self.assertEqual(self.py(wire.frame_decode, bytes(n)), self.c_frame_decode(bytes(n)))

    def test_hello_accept_match_c(self):
        rnd = random.Random(3)
        for _ in range(4000):
            ver = rnd.choice([1, 1, 1, 2, 0])
            prof = rnd.choice([0, 1, 2, 3, 3, 4, 127])
            dl = rnd.choice([0, 0, 1, 2, 127])
            xid = rnd.choice([0, 1, 0xABCD, 0xFFFF])
            nid = rnd.choice([0, 1, 0x0102030405060708, 0xFFFFFFFFFFFFFFFF])
            mrx = rnd.choice([0, 1, 17, 0xFFFF])
            self.assertEqual(self.py(wire.hello_encode, ver, prof, dl, xid, nid, mrx),
                             self.c_hello_encode(ver, prof, dl, xid, nid, mrx), (ver, prof, dl, xid, nid, mrx))
            self.assertEqual(self.py(wire.accept_encode, ver, dl, xid, nid, mrx),
                             self.c_accept_encode(ver, dl, xid, nid, mrx))
            h = bytes([ver, prof, dl]) + xid.to_bytes(2, "big") + nid.to_bytes(8, "big") + mrx.to_bytes(2, "big")
            a = bytes([ver, dl]) + xid.to_bytes(2, "big") + nid.to_bytes(8, "big") + mrx.to_bytes(2, "big")
            self.assertEqual(self.py(wire.hello_decode, h), self.c_hello_decode(h), h.hex())
            self.assertEqual(self.py(wire.accept_decode, a), self.c_accept_decode(a), a.hex())
        for n in (0, 13, 14, 16):
            self.assertEqual(self.py(wire.hello_decode, bytes(n)), self.c_hello_decode(bytes(n)))
            self.assertEqual(self.py(wire.accept_decode, bytes(n)), self.c_accept_decode(bytes(n)))

    def test_random_bytes_decode_agree(self):
        rnd = random.Random(4)
        for _ in range(3000):
            n = rnd.choice([6, 14, 15, 3, 9])
            raw = bytes(rnd.choice([0, 1, 2, 3, 0x10, 0x11, 0x7F, 0xFF, rnd.randrange(256)]) for _ in range(n))
            for name in ("beacon", "frame", "hello", "accept"):
                self.assertEqual(self.py(getattr(wire, name + "_decode"), raw),
                                 getattr(self, "c_%s_decode" % name)(raw), (name, raw.hex()))


if __name__ == "__main__":
    unittest.main()
