"""link/http.py (the HTTP profile's head codec) against its definition: the golden vectors of PROTOCOL.md 9.1 and 9.2 and, through ctypes,
against deps/borrowlink/profiles/http.c (same answers, same error classes, on golden and random input)."""
import ctypes
import random
import unittest

from link import http, wire
from tests.support import build

GET_HEAD = bytes.fromhex("0100140" "00b" "687474703a2f2f6578616d706c652e636f6d2f61" "4163636570743a202a2f2a")
RESPONSE_HEAD = bytes.fromhex("00c80018" "436f6e74656e742d547970653a20746578742f706c61696e")
POST = bytes.fromhex("0200140018" "687474703a2f2f6578616d706c652e636f6d2f61" "436f6e74656e742d547970653a20746578742f706c61696e" "6869")
NOT_FOUND = bytes.fromhex("01940011" "436f6e74656e742d4c656e6774683a2032" "6e6f")
# PROTOCOL.md 9.2: the four frames of a whole GET exchange
F_HELLO = bytes.fromhex("000010" "01010012340102030405060708" "0200")
F_ACCEPT = bytes.fromhex("000011" "010012341112131415161718" "0200")
F_REQUEST = bytes.fromhex("000103") + GET_HEAD
F_RESPONSE = bytes.fromhex("000103") + RESPONSE_HEAD + b"ok"

LIM = http.Limits(64, 128, 64)
URL = "http://example.com/a"
HDR = "Accept: */*"


class Golden(unittest.TestCase):
    def test_get_head(self):
        self.assertEqual(http.encode_request(http.METHOD_CODES["GET"], URL, HDR, LIM), GET_HEAD)
        r = http.decode_request(GET_HEAD, LIM)
        self.assertEqual((r["method"], r["url"], r["headers"], r["body"]), (1, URL.encode(), HDR.encode(), b""))

    def test_response_head(self):
        self.assertEqual(http.encode_response(200, "Content-Type: text/plain"), RESPONSE_HEAD)
        r = http.decode_response(RESPONSE_HEAD, LIM)
        self.assertEqual((r["status"], r["headers"], r["body"]), (200, b"Content-Type: text/plain", b""))

    def test_post_with_body(self):
        head = http.encode_request(http.METHOD_CODES["POST"], URL, "Content-Type: text/plain", LIM)
        self.assertEqual(head + b"hi", POST)
        r = http.decode_request(POST, LIM)
        self.assertEqual((r["method"], r["body"]), (2, b"hi"))

    def test_404_is_a_response(self):
        self.assertEqual(http.encode_response(404, "Content-Length: 2") + b"no", NOT_FOUND)
        r = http.decode_response(NOT_FOUND, LIM)
        self.assertEqual((r["status"], r["body"]), (404, b"no"))

    def test_whole_exchange_frames(self):
        # the frames are the codecs of wire.py around the same bytes
        self.assertEqual(wire.frame_encode(0, wire.OP_HELLO, wire.hello_encode(1, wire.PROFILE_HTTP, 0, 0x1234, 0x0102030405060708, 0x200)), F_HELLO)
        self.assertEqual(wire.frame_encode(0, wire.OP_ACCEPT, wire.accept_encode(1, 0, 0x1234, 0x1112131415161718, 0x200)), F_ACCEPT)
        self.assertEqual(wire.frame_encode(1, wire.OP_DATA_END_MESSAGE_STREAM, GET_HEAD), F_REQUEST)
        self.assertEqual(wire.frame_encode(1, wire.OP_DATA_END_MESSAGE_STREAM, RESPONSE_HEAD + b"ok"), F_RESPONSE)


class Rules(unittest.TestCase):
    def test_limits_and_errors(self):
        e = lambda *a: self._code(http.encode_request, *a)  # noqa: E731
        self.assertEqual(e(1, "http://" + "a" * 70, "", LIM), "LIMIT_EXCEEDED")
        self.assertEqual(e(1, URL, "X: " + "v" * 130, LIM), "LIMIT_EXCEEDED")
        self.assertEqual(e(9, URL, "", LIM), "MALFORMED")
        self.assertEqual(e(1, "", "", LIM), "MALFORMED")
        self.assertEqual(e(1, "http://a/\n", "", LIM), "MALFORMED")
        self.assertEqual(e(1, URL, "bad header", LIM), "MALFORMED")
        self.assertEqual(e(1, URL, "A: b\r\n\r\nC: d", LIM), "MALFORMED")
        self.assertEqual(e(1, URL, "A: b\nC: d", LIM), "MALFORMED")
        self.assertEqual(self._code(http.encode_response, 99, ""), "MALFORMED")
        self.assertEqual(self._code(http.encode_response, 600, ""), "MALFORMED")
        self.assertEqual(self._code(http.decode_request, GET_HEAD[:20], LIM), "MALFORMED")
        self.assertEqual(self._code(http.decode_request, GET_HEAD + b"x" * 65, LIM), "LIMIT_EXCEEDED")
        self.assertEqual(self._code(http.decode_response, b"\x00\xc8\x00\x81" + b"X" * 129, LIM), "LIMIT_EXCEEDED")

    def test_optional_crlf_after_the_last_header_and_empty_headers(self):
        http.encode_request(1, URL, "A: b\r\n", LIM)
        http.encode_request(1, URL, "", LIM)
        http.encode_request(1, URL, "A: b\r\nC: d", LIM)

    @staticmethod
    def _code(fn, *a):
        try:
            fn(*a)
        except http.HttpError as e:
            return e.code
        return "OK"


class _Lim(ctypes.Structure):
    _fields_ = [("max_url", ctypes.c_size_t), ("max_headers", ctypes.c_size_t), ("max_body", ctypes.c_size_t)]


class _ReqView(ctypes.Structure):
    _fields_ = [("method", ctypes.c_uint8), ("url", ctypes.c_void_p), ("url_len", ctypes.c_size_t), ("headers", ctypes.c_void_p),
                ("headers_len", ctypes.c_size_t), ("body", ctypes.c_void_p), ("body_len", ctypes.c_size_t)]


class _ResView(ctypes.Structure):
    _fields_ = [("status", ctypes.c_uint16), ("headers", ctypes.c_void_p), ("headers_len", ctypes.c_size_t),
                ("body", ctypes.c_void_p), ("body_len", ctypes.c_size_t)]


C_ERRORS = {0: "OK", 1: "ARGUMENT", 2: "BUFFER_TOO_SMALL", 3: "MALFORMED", 10: "LIMIT_EXCEEDED"}
U8P = ctypes.POINTER(ctypes.c_uint8)


def _buf(b):
    return (ctypes.c_uint8 * max(len(b), 1)).from_buffer_copy(bytes(b) or b"\0")


class AgainstC(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        L = ctypes.CDLL(str(build("build/libborrowlink_http.so")))
        L.bl_http_encode_request.argtypes = [U8P, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t), ctypes.c_uint8, ctypes.c_char_p,
                                             ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t, ctypes.POINTER(_Lim)]
        L.bl_http_decode_request.argtypes = [U8P, ctypes.c_size_t, ctypes.POINTER(_ReqView), ctypes.POINTER(_Lim)]
        L.bl_http_encode_response.argtypes = [U8P, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t), ctypes.c_uint16, ctypes.c_char_p,
                                              ctypes.c_size_t]
        L.bl_http_decode_response.argtypes = [U8P, ctypes.c_size_t, ctypes.POINTER(_ResView), ctypes.POINTER(_Lim)]
        cls.lib = L
        cls.lim = _Lim(*LIM)

    def c_encode_request(self, method, url, headers):
        out = (ctypes.c_uint8 * 400)()
        n = ctypes.c_size_t(0)
        r = self.lib.bl_http_encode_request(out, 400, ctypes.byref(n), method, url, len(url), headers, len(headers), ctypes.byref(self.lim))
        return C_ERRORS[r], bytes(out[:n.value]) if r == 0 else None

    def c_decode_request(self, data):
        v = _ReqView()
        keep = _buf(data)
        r = self.lib.bl_http_decode_request(keep, len(data), ctypes.byref(v), ctypes.byref(self.lim))
        if r != 0:
            return C_ERRORS[r], None
        return "OK", {"method": v.method, "url": ctypes.string_at(v.url, v.url_len) if v.url_len else b"",
                      "headers": ctypes.string_at(v.headers, v.headers_len) if v.headers_len else b"",
                      "body": ctypes.string_at(v.body, v.body_len) if v.body_len else b""}

    def c_encode_response(self, status, headers):
        out = (ctypes.c_uint8 * 400)()
        n = ctypes.c_size_t(0)
        r = self.lib.bl_http_encode_response(out, 400, ctypes.byref(n), status, headers, len(headers))
        return C_ERRORS[r], bytes(out[:n.value]) if r == 0 else None

    def c_decode_response(self, data):
        v = _ResView()
        keep = _buf(data)
        r = self.lib.bl_http_decode_response(keep, len(data), ctypes.byref(v), ctypes.byref(self.lim))
        if r != 0:
            return C_ERRORS[r], None
        return "OK", {"status": v.status, "headers": ctypes.string_at(v.headers, v.headers_len) if v.headers_len else b"",
                      "body": ctypes.string_at(v.body, v.body_len) if v.body_len else b""}

    @staticmethod
    def py(fn, *a):
        try:
            return "OK", fn(*a)
        except http.HttpError as e:
            return e.code, None

    def test_golden_through_c(self):
        self.assertEqual(self.c_encode_request(1, URL.encode(), HDR.encode()), ("OK", GET_HEAD))
        self.assertEqual(self.c_decode_request(POST)[1]["body"], b"hi")
        self.assertEqual(self.c_encode_response(200, b"Content-Type: text/plain"), ("OK", RESPONSE_HEAD))
        self.assertEqual(self.c_decode_response(NOT_FOUND)[1]["status"], 404)

    def test_requests_match_c(self):
        rnd = random.Random(7)
        urls = [b"http://example.com/a", b"", b"http://a/\n", b"http://" + b"a" * 70, "http://例え.jp/".encode(), b"http://\xff/", b"http://a/\x7f",
                b"https://x/y?z=1"]
        hdrs = [b"", b"A: b", b"A: b\r\n", b"A: b\r\nC: d", b"A: b\nC: d", b"A b", b": x", b"A: b\r\n\r\nC: d", b"A: \xff", b"X: " + b"v" * 130,
                b"Name With Space: v", "X: 值".encode(), b"A: b\x00"]
        for _ in range(1500):
            m = rnd.choice([0, 1, 2, 3, 7, 8, 255])
            u, h = rnd.choice(urls), rnd.choice(hdrs)
            self.assertEqual(self.py(http.encode_request, m, u, h, LIM), self.c_encode_request(m, u, h), (m, u, h))
        for _ in range(3000):
            head = bytes([rnd.choice([0, 1, 2, 7, 8])]) + bytes(rnd.randrange(256) if rnd.random() < 0.3 else rnd.choice([0, 1, 0x14, 0x0b, 0x41]) for _ in range(4))
            data = head + bytes(rnd.choice(b"http://example.com/a Accept: */*\r\n") for _ in range(rnd.choice([0, 3, 40, 70])))
            self.assertEqual(self.py(http.decode_request, data, LIM), self.c_decode_request(data), data.hex())
        for n in range(0, 40):
            data = GET_HEAD[:n]
            self.assertEqual(self.py(http.decode_request, data, LIM), self.c_decode_request(data), n)

    def test_responses_match_c(self):
        rnd = random.Random(8)
        for _ in range(1500):
            st = rnd.choice([0, 99, 100, 200, 404, 599, 600, 0xFFFF])
            h = rnd.choice([b"", b"A: b", b"A: b\r\nC: d", b"A\r\n", b"A: " + b"v" * 130, b"A: \xc0\xaf"])
            self.assertEqual(self.py(http.encode_response, st, h), self.c_encode_response(st, h), (st, h))
        for _ in range(3000):
            data = bytes(rnd.choice([0, 1, 0x00, 0x18, 0xc8, 0x63, 0x58, 0x80, 0xff]) for _ in range(4)) + bytes(
                rnd.choice(b"Content-Type: text/plain\r\nok") for _ in range(rnd.choice([0, 5, 30, 90])))
            self.assertEqual(self.py(http.decode_response, data, LIM), self.c_decode_response(data), data.hex())


if __name__ == "__main__":
    unittest.main()
