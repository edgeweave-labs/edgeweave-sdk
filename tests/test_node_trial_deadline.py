"""A new image that boots but never becomes valid goes back by itself, and a round that did not connect says why (node_core; the trial deadline is node_config.trial_min_failures / trial_min_s).

Driven through build/fw/node-trial-test (tests/c/node_trial_test.c): the real node_core and the real trial log store, with the platform's clocks, its answer to "may I restart now" and its reason for a failed
connect scripted. What these tests pin down (each fails on a node without the feature: a trial image stayed on trial for ever as long as it neither crashed nor restarted):
- an image on trial that has failed enough rounds and has been unconfirmed long enough restarts once (the planned path: the restart hook the board wraps, so the trial boot log is written first), and says why in the log;
- both conditions are needed: failures without the time (a router that restarts) and time without failures (nothing was tried) do not restart it;
- an image that is not on trial (confirmed, or a board without rollback) is never restarted by it, and the default (0) is "never";
- the owner using the device postpones it (the next failed round asks again); a platform that only has a clock without sleep gives the uptime hook and that is what is measured;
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

    def boot(self, failures=3, seconds=30 * 60, busy=0, pending=1, uptime="off"):
        n = self.n
        n.ask("trialcfg %d %d %d" % (failures, seconds, busy), "trialcfg")
        n.ask("pending %d" % pending, "pending")
        n.ask("uptime %s" % uptime, "uptime")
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


class Deadline(Base):
    def test_enough_failed_rounds_after_enough_time_restart_once_and_the_log_says_why(self):
        self.boot()
        self.assertEqual(self.fail_at(1 * MIN)["restarts"], 0)                  # the attempt of the boot
        self.assertEqual(self.fail_at(16 * MIN)["restarts"], 0)                 # a sync window
        self.assertEqual(self.fail_at(29 * MIN)["restarts"], 0, "three failed rounds but only 29 minutes: not yet")
        r = self.fail_at(31 * MIN)
        self.assertEqual((r["restarts"], r["trial_failed"]), (1, 4))
        lines = self.trial_lines()
        self.assertTrue(any(l.startswith("trial: 4 rounds failed to connect in 1859 s") for l in lines), lines)       # the planned restart wrote its reason into the trial boot log before it went

    def test_failures_alone_do_not_restart_it_even_when_there_are_many(self):
        self.boot()
        for k in range(20):
            self.assertEqual(self.fail_at(1000 + k * 1000)["restarts"], 0)

    def test_time_alone_does_not_restart_it(self):
        self.boot()
        self.assertEqual(self.fail_at(3 * 60 * MIN)["restarts"], 0, "one failed round, three hours: nothing says it cannot connect")
        self.assertEqual(self.fail_at(3 * 60 * MIN + 1)["restarts"], 0)

    def test_an_image_that_is_not_on_trial_is_never_restarted(self):
        self.boot(pending=0)
        for k in range(6):
            self.assertEqual(self.fail_at((1 + k * 20) * MIN)["restarts"], 0)

    def test_the_default_is_never(self):
        self.boot(failures=0, seconds=0)
        for k in range(6):
            self.assertEqual(self.fail_at((1 + k * 20) * MIN)["restarts"], 0)

    def test_the_owner_using_the_device_postpones_it_and_the_next_failed_round_asks_again(self):
        self.boot(failures=2, seconds=10 * 60, busy=1)
        self.fail_at(1 * MIN)
        self.assertEqual(self.fail_at(20 * MIN)["restarts"], 0, "in use: not under his finger")
        self.assertEqual(self.fail_at(21 * MIN)["restarts"], 0)
        self.n.ask("busy 0", "busy")                                            # he put it down (the lock screen): the next failed round restarts it
        self.assertEqual(self.fail_at(22 * MIN)["restarts"], 1)

    def test_now_ms_need_not_start_at_boot(self):
        """The host's now_ms is the time since the machine started: the uptime of this boot is measured from node_init."""
        self.boot()
        self.n.ask("now 500000000", "now")
        self.n.ask("boot hooks power_on", "boot")                              # node_init at 500000 s on the clock
        self.assertEqual(self.fail_at(500000000 + 1 * MIN)["restarts"], 0)
        self.assertEqual(self.fail_at(500000000 + 2 * MIN)["restarts"], 0)
        self.assertEqual(self.fail_at(500000000 + 3 * MIN)["restarts"], 0, "three failed rounds, three minutes into this boot: not 30 minutes")
        self.assertEqual(self.fail_at(500000000 + 31 * MIN)["restarts"], 1)

    def test_the_clock_that_counts_sleep_is_the_one_that_is_measured(self):
        """A board whose now_ms stops in light sleep gives uptime_ms: three failed rounds after 31 minutes of sleep-inclusive uptime restart it although now_ms says one minute."""
        self.boot(uptime=0)
        self.n.ask("uptime %d" % (1 * MIN), "uptime")
        self.fail_at(1 * MIN)
        self.n.ask("uptime %d" % (16 * MIN), "uptime")
        self.fail_at(1 * MIN + 100)
        self.n.ask("uptime %d" % (31 * MIN), "uptime")
        self.assertEqual(self.fail_at(1 * MIN + 200)["restarts"], 1)


class Reasons(Base):
    def woke(self):
        e = self.n.ask("woke", "woke")
        return cbor.loads(bytes.fromhex(e["hex"])) if e["hex"] else None, e

    def test_each_failed_round_is_noted_with_the_platforms_reason_and_how_long_it_ran(self):
        self.boot(failures=0)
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
        self.boot(failures=0)
        self.n.ask("reason other", "reason")
        self.n.ask("cycle", "cycle")
        v, _ = self.woke()
        self.assertEqual([e["code"] for e in v["fail_log"]], ["other"])

    def test_at_most_eight_are_kept_and_the_oldest_goes_first(self):
        self.boot(failures=0)
        order = ["wifi_no_ap", "wifi_auth", "no_ip", "hub_dns", "hub_refused", "hub_timeout", "window_timeout", "session", "hub_auth", "hub_nak"]
        for k, name in enumerate(order):
            self.n.ask("reason %s" % name, "reason")
            self.n.ask("now %d" % (1000 + k), "now")
            self.n.ask("cycle", "cycle")
        v, _ = self.woke()
        self.assertEqual([e["code"] for e in v["fail_log"]], order[-8:])

    def test_without_a_failure_the_woke_has_no_fail_log(self):
        self.boot(failures=0)
        v, _ = self.woke()
        self.assertNotIn("fail_log", v)

    def test_the_payload_is_what_the_contract_says(self):
        self.boot(failures=0)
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
