"""Who may command a node (tests/c/node_auth_test.c): a node that has a key serves the requests of a peer only after that peer has proved the key.

An open BorrowLink session is not a proof: anybody who answers at the Hub's address can open one. The authentication waits for the hello's ACK and for the challenge with the same pump that delivers requests,
so every request that arrives in those seconds has to be left alone: firmware, apps, Debug Mode, the log, the answers and data points the device's own apps wait for."""
import json
import subprocess
import unittest

from tests.support import build

DONE = ("debug_enable", "ota_begin", "log_tail", "ext_call", "data")


def run(mode):
    r = subprocess.run([str(build("build/fw/node-auth-test")), mode], capture_output=True, text=True, timeout=60)
    if r.returncode != 0:
        raise AssertionError((mode, r.returncode, r.stderr))
    return json.loads(r.stdout)


class APeerThatDoesNotKnowTheKey(unittest.TestCase):
    def check(self, mode):
        r = run(mode)
        self.assertEqual((r["hello"], r["requests_sent"]), (1, 1), r)          # the peer did get its requests in before the round ended
        self.assertEqual(r["connected"], 0, r)
        self.assertEqual({k: r[k] for k in DONE}, dict.fromkeys(DONE, 0), r)   # nothing was done for it
        self.assertEqual(r["replies"], 0, r)                                   # and nothing was told to it

    def test_it_sends_requests_instead_of_its_challenge(self):
        self.check("noproof")

    def test_it_does_not_even_take_the_hello(self):
        self.check("noack")

    def test_its_proof_is_wrong(self):
        self.check("badproof")


class APeerThatMayCommandTheNode(unittest.TestCase):
    def check(self, mode):
        r = run(mode)
        self.assertEqual((r["connected"], r["requests_sent"]), (1, 1), r)
        self.assertEqual({k: r[k] for k in DONE}, dict.fromkeys(DONE, 1), r)
        self.assertEqual(r["replies"], 4, r)                                   # one for each of the four requests

    def test_the_hub_that_proved_the_key(self):
        self.check("good")

    def test_a_node_without_a_key_serves_its_local_hub(self):
        self.check("nokey")


if __name__ == "__main__":
    unittest.main()
