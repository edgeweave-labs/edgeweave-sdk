"""Who may command a node (tests/c/node_auth_test.c): a node that has a key serves the requests of a peer only after that peer has proved the key.

An open BorrowLink session is not a proof: anybody who answers at the Hub's address can open one. The authentication waits for the hello's ACK and for the challenge with the same pump that delivers requests,
so every request that arrives in those seconds has to be left alone: firmware, apps, Debug Mode, the log, the answers and data points the device's own apps wait for."""
import json
import subprocess
import unittest

from contract import cbor
from tests.support import build

DONE = ("debug_enable", "ota_begin", "log_tail", "ext_call", "data")


def run(*modes):
    r = subprocess.run([str(build("build/fw/node-auth-test")), *modes], capture_output=True, text=True, timeout=60)
    if r.returncode != 0:
        raise AssertionError((modes, r.returncode, r.stderr))
    return json.loads(r.stdout)


class APeerThatDoesNotKnowTheKey(unittest.TestCase):
    def check(self, *modes):
        r = run(*modes)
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

    def test_a_proof_is_for_one_connection(self):
        """The node met its Hub a moment ago. Who answers at that address the next time has proved nothing yet."""
        self.assertEqual(run("good")["replies"], 4)
        for mode in ("noproof", "noack", "badproof"):
            with self.subTest(mode=mode):
                self.check("good", mode)


class APeerThatMayCommandTheNode(unittest.TestCase):
    def check(self, mode):
        r = run(mode)
        self.assertEqual((r["connected"], r["requests_sent"]), (1, 1), r)
        self.assertEqual({k: r[k] for k in DONE}, dict.fromkeys(DONE, 1), r)
        self.assertEqual(r["replies"], 4, r)                                   # one for each of the four requests

    def test_the_hub_that_proved_the_key(self):
        self.check("good")

    def test_over_a_link_that_carries_whole_records(self):
        """Bluetooth hands out one record a receive and ends the session when it does not fit: the node must not announce more than it can take in one receive, whatever the link says it carries."""
        for carries in (17, 100, 505, 506, 507, 512, 521, 1018, 1024, 4000):
            with self.subTest(carries=carries):
                r = run("records=%d" % carries, "good")
                self.assertEqual((r["connected"], r["replies"], r["data"]), (1, 4, 1), r)
                self.assertLessEqual(r["max_rx"], carries)
                self.assertGreaterEqual(r["max_rx"], min(carries, 506))        # 506 is what an ATT_MTU of 512 gives
                self.assertEqual(r["largest"], r["max_rx"] + 6, r)             # the peer did send frames of that size

    def test_and_again_after_somebody_who_did_not(self):
        r = run("noproof", "good")
        self.assertEqual((r["connected"], r["replies"]), (1, 4), r)

    def test_a_node_without_a_key_serves_its_peer_when_it_was_told_to(self):
        self.check("nokey_open")


WRITES = {"fw": {"begin", "chunk", "finish", "abort", "restart", "rescue"}, "debug": {"enable", "disable", "log", "ack_log"}}


def announced(r):
    """capability id -> the methods the manifest of this round declared"""
    return {c["id"]: set(c["methods"]) for c in cbor.loads(bytes.fromhex(r["manifest"]))["caps"]}


class ANodeWithoutAKey(unittest.TestCase):
    """Its peer is whoever answers at the address of the Hub: nothing was proved. Such a peer gets what a Hub on the same machine needs (the screen, the keys, the apps) and not the firmware or
    Debug Mode: those are neither announced to it nor done for it. A simulation or a test says so when it wants them (node_config.trust_unproven_hub)."""

    def test_firmware_and_debug_mode_are_not_announced_and_not_done(self):
        r = run("nokey")
        self.assertEqual(r["connected"], 1, r)
        m = announced(r)
        self.assertEqual((m["fw"] & WRITES["fw"], m["debug"] & WRITES["debug"]), (set(), set()))
        self.assertLessEqual({"status"}, m["fw"])                              # what it reads stays: the version, the record of a crash
        self.assertEqual(m["debug"], {"status"})
        self.assertEqual((r["ota_begin"], r["debug_enable"]), (0, 0), r)       # asked all the same: refused
        self.assertEqual((r["log_tail"], r["ext_call"], r["data"]), (1, 1, 1), r)
        self.assertEqual(r["replies"], 4, r)                                   # every request has its answer, two of them a refusal

    def test_with_the_switch_and_with_a_key_they_are(self):
        for mode in ("nokey_open", "good"):
            m = announced(run(mode))
            self.assertLessEqual({"begin", "chunk", "finish", "abort"}, m["fw"], mode)
            self.assertLessEqual({"enable", "disable"}, m["debug"], mode)


class ANodeThatNeverSleeps(unittest.TestCase):
    """A board on a cable (the kit's stay_awake) with a framebuffer and no app of its own answered `ok` to the Hub's pictures and never put one on its panel: the panel was driven at the end of a round, and its round has none."""

    def test_a_picture_reaches_the_panel_while_the_connection_is_open(self):
        r = run("shows=1", "nokey")
        self.assertEqual((r["connected"], r["replies"]), (1, 1), r)
        self.assertEqual((r["presents"], r["presents_after"], r["on_panel"]), (1, 1, 1), r)

    def test_pictures_that_follow_each_other_are_one_refresh_with_the_last(self):
        r = run("shows=6", "nokey")
        self.assertEqual((r["replies"], r["presents"], r["presents_after"], r["on_panel"]), (6, 1, 1, 0), r)

    def test_a_connection_that_ends_right_after_the_picture_does_not_lose_it(self):
        r = run("shows=1", "hurry", "nokey")
        self.assertEqual((r["replies"], r["presents"], r["presents_after"], r["on_panel"]), (1, 0, 1, 1), r)


if __name__ == "__main__":
    unittest.main()
