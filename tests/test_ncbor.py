"""node_cbor.c writer/reader symmetry: exact wire bytes per writer (incl. negative-int
boundaries), round-trips (r_int clamping, r_num over float16/32/64), r_skip per type,
truncated input locking err for later reads, and ncbor_text_is lengths.

Driven through build/fw/ncbor-test (tests/c/ncbor_test.c).
"""
import subprocess
import unittest

from tests.support import build


class NcborSymmetry(unittest.TestCase):
    def test_writers_readers_skip_and_truncation(self):
        exe = build("build/fw/ncbor-test")
        r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("ncbor_test ok", r.stdout)


if __name__ == "__main__":
    unittest.main()
