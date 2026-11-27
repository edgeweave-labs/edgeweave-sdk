"""The connection has one owner: the platform's radio (node_platform.net_gate). A round starts only while the platform says the link may be used.

Driven through build/fw/node-trial-test (tests/c/node_trial_test.c) with net_connect always failing, which is what a round does when the radio is off: before this, node_core started a round of its own every
few seconds whether the radio was on or not, counted every one of them as a failed connection (`failures`, woke.fail_log, the trial image's failed rounds) and a locked device that slept two hours with the radio
off came back with dozens of "could not connect" that nothing had tried. What these tests pin down (each fails on a node that ignores the gate):
- gate closed: no round is started (net_connect is never called), nothing is counted, no fail_log entry, and a trial image is not sent back for it, however long it lasts;
- gate open: the round runs and a real failure is counted once, with its reason;
- the gate opening again is the only thing that starts the next round;
- a platform without the hook (the default) behaves as before.
"""
import json
import subprocess
import unittest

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


class Gate(unittest.TestCase):
    def setUp(self):
        self.n = Node()
        self.addCleanup(self.n.close)

    def boot(self, pending=0, failures=0, seconds=0):
        n = self.n
        n.ask("trialcfg %d %d 0" % (failures, seconds), "trialcfg")
        n.ask("pending %d" % pending, "pending")
        n.ask("uptime off", "uptime")
        n.ask("now 1", "now")
        n.ask("boot hooks power_on", "boot")

    def cycle(self, at_ms):
        self.n.ask("now %d" % at_ms, "now")
        return self.n.ask("cycle", "cycle")

    def test_a_locked_device_that_sleeps_two_hours_with_the_radio_off_counts_nothing(self):
        self.boot()
        self.n.ask("gate 0", "gate")
        r = None
        for k in range(240):                                                    # the main task asks every 30 s for two hours
            r = self.cycle(1000 + k * 30 * 1000)
        self.assertEqual((r["connects"], r["failures"], r["fail_n"]), (0, 0, 0), r)
        woke = self.n.ask("woke", "woke")
        self.assertEqual(woke["fail_n"], 0)

    def test_a_trial_image_is_not_sent_back_for_rounds_that_nobody_tried(self):
        """The old rule counted the ghost rounds: three of them and thirty minutes of locked sleep sent a good image back."""
        self.boot(pending=1, failures=3, seconds=30 * 60)
        self.n.ask("gate 0", "gate")
        r = None
        for k in range(240):
            r = self.cycle(1000 + k * 30 * 1000)
        self.assertEqual((r["restarts"], r["trial_failed"], r["connects"]), (0, 0, 0), r)

    def test_an_open_gate_runs_the_round_and_counts_one_real_failure_with_its_reason(self):
        self.boot()
        self.n.ask("reason wifi_no_ap", "reason")
        r = self.cycle(1000)
        self.assertEqual((r["connects"], r["failures"], r["fail_n"]), (1, 1, 1), r)

    def test_only_the_gate_opening_starts_the_next_round(self):
        self.boot()
        self.n.ask("gate 0", "gate")
        for k in range(10):
            self.cycle(1000 + k * 30 * 1000)
        self.n.ask("gate 1", "gate")
        r = self.cycle(400000)
        self.assertEqual((r["connects"], r["failures"]), (1, 1), r)
        self.n.ask("gate 0", "gate")
        r = self.cycle(430000)
        self.assertEqual((r["connects"], r["failures"]), (1, 1), "closing the gate again: no round, no new count")

    def test_a_platform_without_the_hook_is_as_before(self):
        """trialcfg is what gives the driver's board its hooks; a plain boot has none, and the round runs."""
        n = self.n
        n.ask("now 1", "now")
        n.ask("boot hooks power_on", "boot")
        n.ask("now 1000", "now")
        r = n.ask("cycle", "cycle")
        self.assertEqual((r["connects"], r["failures"]), (1, 1), r)


if __name__ == "__main__":
    unittest.main()
