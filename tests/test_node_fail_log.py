"""A round that did not connect says why (node_core, woke.fail_log). The rule that sends a new image back is tests/test_node_trial_evidence.py; the step and the raw code are tests/test_node_fail_detail.py.

Driven through build/fw/node-trial-test (tests/c/node_trial_test.c): the real node_core, the platform's reason for a failed connect scripted. What these tests pin down:
- every failed round is noted with the reason the platform gave (or `other`) and how long it ran; at most 8, the oldest dropped; the woke carries them and the contract accepts the payload.
"""
import json
import subprocess
import unittest

import contract
from contract import cbor
from tests.support import build

DRIVER = "build/fw/node-trial-test"
MIN = 60 * 1000


class Node:
    def __init__(self):
        self.proc = subprocess.Popen([str(build(DRIVER))], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def ask(self, line, until=None):
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        row = self.proc.stdout.readline()
        if not row:
            raise RuntimeError("node-trial-test ended (%s)" % self.proc.poll())
        e = json.loads(row)
        if until is not None and e["event"] != until:
            raise RuntimeError("expected %s, got %s" % (until, e))
        return e

    def close(self):
        try:
            self.proc.stdin.write("quit\n")
            self.proc.stdin.flush()
        except OSError:
            pass
        self.proc.wait(timeout=10)
        self.proc.stdout.close()
        self.proc.stdin.close()


class Base(unittest.TestCase):
    def setUp(self):
        self.n = Node()
        self.addCleanup(self.n.close)
        self.C = contract.load()

    def boot(self, failures=0, busy=0, pending=1):
        n = self.n
        n.ask("trialcfg %d %d" % (failures, busy), "trialcfg")
        n.ask("pending %d" % pending, "pending")
        n.ask("now 1", "now")
        n.ask("boot hooks power_on", "boot")

    def fail_at(self, ms, reason=None):
        self.n.ask("now %d" % ms, "now")
        if reason:
            self.n.ask("reason %s" % reason, "reason")
        return self.n.ask("cycle", "cycle")

    def trial_lines(self):
        """The log of the trial boot, as the Hub reads it after the old image is back."""
        self.n.ask("pending 0", "pending")                                      # the old image is back: not a trial
        self.n.ask("boot hooks software", "boot")
        e = self.n.ask("trial 0", "trial")
        return cbor.loads(bytes.fromhex(e["reply"])).get("lines", [])


class Reasons(Base):
    def woke(self):
        e = self.n.ask("woke", "woke")
        return cbor.loads(bytes.fromhex(e["hex"])) if e["hex"] else None, e

    def test_each_failed_round_is_noted_with_the_platforms_reason_and_how_long_it_ran(self):
        self.boot()
        self.n.ask("now 1000", "now")
        self.n.ask("reason wifi_no_ap", "reason")
        self.n.ask("cycle", "cycle")
        self.n.ask("now 21000", "now")
        self.n.ask("reason hub_timeout", "reason")
        self.n.ask("cycle", "cycle")
        v, _ = self.woke()
        self.assertEqual([e["code"] for e in v["fail_log"]], ["wifi_no_ap", "hub_timeout"])
        self.assertTrue(all(isinstance(e["ms"], int) and e["ms"] >= 0 for e in v["fail_log"]))

    def test_a_platform_that_gives_no_reason_is_other(self):
        self.boot()
        self.n.ask("reason other", "reason")
        self.n.ask("cycle", "cycle")
        v, _ = self.woke()
        self.assertEqual([e["code"] for e in v["fail_log"]], ["other"])

    def test_at_most_eight_are_kept_and_the_oldest_goes_first(self):
        self.boot()
        order = ["wifi_no_ap", "wifi_auth", "no_ip", "hub_dns", "hub_refused", "hub_timeout", "window_timeout", "session", "hub_auth", "hub_nak"]
        for k, name in enumerate(order):
            self.n.ask("reason %s" % name, "reason")
            self.n.ask("now %d" % (1000 + k), "now")
            self.n.ask("cycle", "cycle")
        v, _ = self.woke()
        self.assertEqual([e["code"] for e in v["fail_log"]], order[-8:])

    def test_without_a_failure_the_woke_has_no_fail_log(self):
        self.boot()
        v, _ = self.woke()
        self.assertNotIn("fail_log", v)

    def test_the_payload_is_what_the_contract_says(self):
        self.boot()
        for name in ("wifi_auth", "no_ip"):
            self.n.ask("reason %s" % name, "reason")
            self.n.ask("cycle", "cycle")
        v, _ = self.woke()
        contract.checker().check("Wake", v)
        self.assertEqual(self.C["types"]["Wake"]["fail_log"], "list<FailEntry>?")
        self.assertEqual({k: v for k, v in self.C["types"]["FailEntry"].items() if k in ("code", "ms")}, {"code": "FailCode", "ms": "int"})      # step and raw came with contract_version 4: tests/test_node_fail_detail.py
        self.assertIn("window_timeout", self.C["enums"]["FailCode"])
        self.assertEqual(self.C["enums"]["FailCode"][0], "other")


if __name__ == "__main__":
    unittest.main()
