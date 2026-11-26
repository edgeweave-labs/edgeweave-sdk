"""firmware/ew_system/borrow_net.c, the device side of borrowing a network (docs/reference/borrow-http-auth.md).

- build/fw/borrow-net-test (tests/c/borrow_net_test.c) runs the real client against BorrowLink's scripted fake host: the cold start (a probe, a 407, the
  real request), the golden request line (the same bytes tests/test_link_borrow_auth.py computes in Python), nonce reuse and expiry, one retry after a stale
  nonce, every refusal mapped to the codes of the Wi-Fi route, truncation, the limit, cancel, a dropped link, a host that never answers;
- the proof itself is compared with link/borrow_auth.py (ctypes, random inputs): the device and the Hub cannot drift apart without a test saying so.
"""
import ctypes
import random
import subprocess
import unittest

from link import borrow_auth as A
from tests.support import build

ALLOC = ctypes.CFUNCTYPE(ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t)
NOW = ctypes.CFUNCTYPE(ctypes.c_uint32, ctypes.c_void_p)
LIBC = ctypes.CDLL(None)
LIBC.realloc.restype = ctypes.c_void_p
LIBC.realloc.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
LIBC.free.argtypes = [ctypes.c_void_p]


class Env(ctypes.Structure):
    _fields_ = [("ctx", ctypes.c_void_p), ("now_ms", NOW), ("alloc", ALLOC)]


def _alloc(ctx, ptr, n):
    if n == 0:
        LIBC.free(ptr)
        return None
    return LIBC.realloc(ptr, n)


_ALLOC, _NOW = ALLOC(_alloc), NOW(lambda ctx: 0)


class Scripted(unittest.TestCase):
    def test_client_against_a_scripted_host(self):
        exe = build("build/fw/borrow-net-test")
        r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("borrow_net_test ok", r.stdout)


class ProofMatchesPython(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lib = ctypes.CDLL(str(build("build/libew_borrow.so")))
        cls.lib.ew_borrow_proof.argtypes = [ctypes.POINTER(Env), ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint64, ctypes.c_uint64, ctypes.c_char_p,
                                            ctypes.c_uint8, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p,
                                            ctypes.c_size_t, ctypes.POINTER(ctypes.c_uint8)]
        cls.env = Env(None, _NOW, _ALLOC)

    def c_proof(self, key, node_id, hub_id, params, method, url, rest, body):
        out = (ctypes.c_uint8 * 32)()
        r = self.lib.ew_borrow_proof(ctypes.byref(self.env), key, len(key), node_id, hub_id, params.encode(), method, url.encode(), len(url.encode()),
                                     rest, len(rest), body, len(body), out)
        self.assertEqual(r, 0)
        return bytes(out)

    def test_golden(self):
        params = A.params_text("metalio-1", "brief", "auto", 8192, 10, bytes(range(0xA0, 0xB0)))
        got = self.c_proof(bytes(range(32)), 0x1122334455667788, 0x99AABBCCDDEEFF00, params, 1, "http://example.com/a", b"Accept: */*", b"")
        self.assertEqual(got.hex(), "c1bc223b8a9cf0ba72771362709ebb8367d81ff1dc9c32f585753ca7e3c432a0")

    def test_random_inputs(self):
        rnd = random.Random(11)
        for _ in range(300):
            key = bytes(rnd.randrange(256) for _ in range(rnd.choice([16, 32, 64, 100])))
            node_id, hub_id = rnd.getrandbits(64), rnd.getrandbits(64)
            params = A.params_text("n%d" % rnd.randrange(99), "app.%d" % rnd.randrange(99), rnd.choice(A.NET_MODES), rnd.randrange(1, 32769),
                                   rnd.randrange(1, 31), bytes(rnd.randrange(256) for _ in range(16)))
            method = rnd.randrange(1, 8)
            url = "http://h%d.example/%s" % (rnd.randrange(99), "p" * rnd.randrange(0, 300))
            rest = bytes(rnd.randrange(32, 127) for _ in range(rnd.choice([0, 1, 40, 900])))
            body = bytes(rnd.randrange(256) for _ in range(rnd.choice([0, 1, 100, 3000])))
            self.assertEqual(self.c_proof(key, node_id, hub_id, params, method, url, rest, body),
                             A.proof(key, node_id, hub_id, params, method, url, rest, body))


if __name__ == "__main__":
    unittest.main()
