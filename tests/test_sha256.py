"""node_sha256.c known answers: SHA-256 vectors (empty, "abc", a million 'a' fed in chunks,
1-byte-at-a-time feeding equals one-shot), HMAC-SHA256 RFC 4231 cases 1/2/6 (6 has a key longer
than the block), and node_ct_equal (equal, first/middle/last byte differ, length 0).

Driven through build/fw/sha256-test (tests/c/sha256_test.c), compiled straight from
firmware/node_core/node_sha256.c like the borrow-net-test target.
"""
import subprocess
import unittest

from tests.support import build


class Sha256KnownAnswers(unittest.TestCase):
    def test_sha256_hmac_and_ct_equal(self):
        exe = build("build/fw/sha256-test")
        r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("sha256_test ok", r.stdout)


if __name__ == "__main__":
    unittest.main()
