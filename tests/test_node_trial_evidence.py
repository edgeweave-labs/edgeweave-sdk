"""A new image goes back by itself only on evidence, and the owner can decide (node_core; contract sys.update accept and revert).

The old rule counted rounds and minutes (3 failed rounds and 30 minutes of uptime) and was wrong in both directions: rounds of nothing (the radio was off) and minutes of an environment that was not there sent a good image
back (v0.2.34's trial on 2026-11-27, one hour after it was pushed), and none of it said whether the *image* was the problem. The rule now (the owner's decision, "only count what the image fails at although the environment is
there"): a failed round is evidence when the network was there and the image could not use it, i.e. it got as far as joining a known access point that the scan saw (and the password was not the reason), getting an IP, the
session, the authentication or the announcement; it is not evidence when nothing was in range, when the host was not reachable (off, refused, no answer), or when it cannot be told. Evidence is counted in WINDOWS, not
rounds (the platform says which window a round was in: net_window; without it every round is its own window), and `trial_windows` of them send the image back. Time does not enter into it.

Driven through build/fw/node-trial-test (tests/c/node_trial_test.c). What these tests pin down (each fails on a node that still counts rounds and minutes):
- the table of what is evidence and what is not;
- a good image whose environment is gone for hours stays; three windows of evidence send it back, two do not, and several rounds of one window are one window;
- the owner using the device postpones it, a validated image is never sent back, the default is never;
- the owner's answer: accept marks the image valid, revert restarts into the old one, and both refuse an image that is not on trial."""
import json
import subprocess
import unittest

import contract
from contract import cbor
from tests.support import build

DRIVER = "build/fw/node-trial-test"
HOUR = 60 * 60 * 1000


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
        if self.proc.stdin.closed:
            return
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

    def boot(self, windows=3, busy=0, pending=1, window_hook=True):
        n = self.n
        n.ask("trialcfg %d %d" % (windows, busy), "trialcfg")
        n.ask("pending %d" % pending, "pending")
        n.ask("detail 1", "detail")
        if window_hook:
            n.ask("window 1", "window")
        n.ask("now 1", "now")
        n.ask("boot hooks power_on", "boot")

    def failure(self, code, step, window=None, at=1000, raw=0):
        n = self.n
        n.ask("now %d" % at, "now")
        if window is not None:
            n.ask("window %d" % window, "window")
        n.ask("reason %s" % code, "reason")
        n.ask("step %s" % step, "step")
        n.ask("raw %d" % raw, "raw")
        return n.ask("cycle", "cycle")

    def trial_lines(self):
        self.n.ask("pending 0", "pending")                                      # the old image is back: not a trial
        self.n.ask("boot hooks software", "boot")
        e = self.n.ask("trial 0", "trial")
        return cbor.loads(bytes.fromhex(e["reply"])).get("lines", [])


class Evidence(Base):
    COUNTS = [("no_ip", "ip"), ("window_timeout", "ip"), ("no_ip", "join"), ("window_timeout", "join"), ("session", "session"), ("hub_auth", "auth"), ("hub_nak", "announce")]
    NOT = [("wifi_no_ap", "scan"), ("window_timeout", "scan"), ("wifi_auth", "join"), ("wifi_auth", "ip"), ("hub_refused", "hub_connect"), ("hub_timeout", "hub_connect"), ("hub_dns", "hub_connect"),
           ("link_lost", "link"), ("other", "unknown"), ("no_ip", "unknown")]

    def test_what_is_evidence_that_the_network_was_there_and_the_image_could_not_use_it(self):
        for code, step in self.COUNTS:
            with self.subTest(code=code, step=step):
                self.n.close()
                self.setUp()
                self.boot()
                self.assertEqual(self.failure(code, step, window=1)["trial_bad"], 1, (code, step))

    def test_what_is_not_evidence_the_environment_was_not_there_or_it_cannot_be_told(self):
        for code, step in self.NOT:
            with self.subTest(code=code, step=step):
                self.n.close()
                self.setUp()
                self.boot()
                self.assertEqual(self.failure(code, step, window=1)["trial_bad"], 0, (code, step))


class Rule(Base):
    def test_a_good_image_whose_environment_is_gone_for_hours_stays(self):
        """The first v0.2.34 push: no access point in range, or the host off, for two hours of windows every 15 minutes."""
        self.boot()
        r = None
        for k in range(8):
            r = self.failure("wifi_no_ap" if k % 2 else "hub_refused", "scan" if k % 2 else "hub_connect", window=k + 1, at=1000 + k * 15 * 60 * 1000)
        self.assertEqual((r["restarts"], r["trial_bad"], r["valid"]), (0, 0, 0), r)

    def test_three_windows_of_evidence_send_it_back_two_do_not(self):
        self.boot()
        self.assertEqual(self.failure("no_ip", "ip", window=1)["restarts"], 0)
        self.assertEqual(self.failure("no_ip", "ip", window=2)["restarts"], 0)
        r = self.failure("no_ip", "ip", window=3)
        self.assertEqual((r["restarts"], r["trial_bad"]), (1, 3))

    def test_several_rounds_of_one_window_are_one_window(self):
        self.boot()
        for k in range(10):
            r = self.failure("no_ip", "ip", window=1, at=1000 + k * 30000)
        self.assertEqual((r["restarts"], r["trial_bad"]), (0, 1), r)

    def test_evidence_and_no_evidence_mixed_count_only_the_evidence(self):
        self.boot()
        self.failure("no_ip", "ip", window=1)
        for k in range(6):
            self.failure("wifi_no_ap", "scan", window=2 + k)
        self.failure("no_ip", "join", window=10)
        self.assertEqual(self.failure("wifi_no_ap", "scan", window=11)["restarts"], 0)
        self.assertEqual(self.failure("session", "session", window=12)["restarts"], 1)

    def test_it_does_not_matter_how_long_it_takes(self):
        """No clock: the third window of evidence a day later sends it back at once, and two windows a day apart are still two."""
        self.boot()
        self.failure("no_ip", "ip", window=1, at=1000)
        self.failure("no_ip", "ip", window=2, at=24 * HOUR)
        self.assertEqual(self.failure("no_ip", "ip", window=3, at=48 * HOUR)["restarts"], 1)

    def test_a_platform_without_windows_counts_every_round_as_one(self):
        self.boot(window_hook=False)
        for k in range(2):
            self.assertEqual(self.failure("no_ip", "ip", at=1000 + k)["restarts"], 0)
        self.assertEqual(self.failure("no_ip", "ip", at=1002)["restarts"], 1)

    def test_the_reason_is_in_the_log_the_hub_reads(self):
        self.boot()
        for w in (1, 2, 3):
            self.failure("no_ip", "ip", window=w)
        lines = self.trial_lines()
        self.assertTrue(any("trial: back why=" in l and "3 sync windows" in l for l in lines), lines)
        self.assertTrue(all(len(l) < 96 for l in lines if l.startswith("trial:")), "a line of the remote log is short enough to arrive whole")

    def test_a_validated_image_is_never_sent_back_and_neither_is_the_default(self):
        self.boot(pending=0)
        for w in range(1, 7):
            self.assertEqual(self.failure("no_ip", "ip", window=w)["restarts"], 0)
        self.n.close()
        self.setUp()
        self.boot(windows=0)
        for w in range(1, 7):
            self.assertEqual(self.failure("no_ip", "ip", window=w)["restarts"], 0)

    def test_the_owner_using_the_device_postpones_it_and_the_next_round_of_evidence_asks_again(self):
        self.boot(busy=1)
        for w in (1, 2, 3):
            self.assertEqual(self.failure("no_ip", "ip", window=w)["restarts"], 0)
        self.assertEqual(self.failure("no_ip", "ip", window=3)["restarts"], 0, "in use: not under his finger")
        self.n.ask("busy 0", "busy")
        self.assertEqual(self.failure("no_ip", "ip", window=4)["restarts"], 1)


class ANodeThatSleeps(Base):
    """A node that sleeps between two rounds wakes with a restart, and the bootloader answers the restart of an image on trial with the old one. So it does not sleep before the trial is decided; and the trial is not for
    ever, because being awake costs the battery."""

    def boot(self, awake=600, wait=1, round_ms=5000, **kw):
        self.n.ask("sleeper %d %d %d" % (awake, wait, round_ms), "sleeper")
        super().boot(**dict({"windows": 0, "window_hook": False}, **kw))

    def fails(self, code="hub_refused", step="hub_connect", **kw):
        return self.failure(code, step, at=1, **kw)

    def back(self):
        self.n.ask("pending 0", "pending")
        self.n.ask("boot hooks software", "boot")
        return self.n.ask("back", "back")

    def test_one_round_that_failed_does_not_decide(self):
        self.boot()
        r = self.fails()
        self.assertGreater(r["connects"], 5)
        self.assertEqual((r["end"], r["restarts"]), ("restart", 1))                  # a planned one, not the restart that a sleep ends with, ...
        self.assertTrue(600000 <= r["at"] < 670000, r)                               # ... at the end of what the trial may cost

    def test_the_hub_is_there_a_little_later(self):
        self.boot()
        self.n.ask("valid_after 3", "valid_after")
        r = self.fails()
        self.assertEqual((r["end"], r["restarts"], r["valid"], r["connects"]), ("deep_sleep", 0, 1, 4), r)

    def test_why_it_went_back_is_told(self):
        self.boot()
        self.fails("no_ip", "join")
        self.assertEqual(self.back()["why"], "ap")
        self.n.close()
        self.setUp()
        self.boot()
        self.fails()
        b = self.back()
        self.assertEqual((b["rc"], b["why"]), (1, "host"), b)

    def test_evidence_does_not_wait_for_the_time(self):
        self.boot(windows=3)
        r = self.fails("no_ip", "ip")
        self.assertEqual((r["restarts"], r["connects"]), (1, 3))
        self.assertLess(r["at"], 200000)

    def test_a_platform_that_cannot_wait_has_a_few_rounds(self):
        self.boot(wait=0)
        r = self.fails()
        self.assertEqual((r["restarts"], r["connects"], r["waits"]), (1, 3, 0))

    def test_no_time_at_all_is_one_round_and_still_a_reason(self):
        self.boot(awake=0)
        r = self.fails()
        self.assertEqual((r["restarts"], r["connects"]), (1, 1))
        self.assertEqual(self.back()["why"], "host")

    def test_a_valid_image_sleeps_after_its_round(self):
        self.boot(pending=0)
        r = self.fails()
        self.assertEqual((r["end"], r["restarts"], r["connects"], r["waits"]), ("deep_sleep", 0, 1, 0))

    def test_on_trial_is_what_the_power_policy_asks(self):
        self.boot()
        self.assertEqual(self.n.ask("ontrial", "ontrial")["on"], 1)
        self.n.ask("accept", "accept")
        self.assertEqual(self.n.ask("ontrial", "ontrial")["on"], 0)


class AwayFromHome(Base):
    def test_a_good_image_whose_windows_all_end_in_a_direct_attempt_that_nobody_confirmed_is_not_sent_back(self):
        """The remembered access point is not there (the device is away from home): every window joins it directly, without a scan, and the window ends in the middle of the attempt. The step the connection cycle's facts
        make of it (ew_wifi_wait_step) is SCAN, and three such windows are no evidence; the same windows with the access point seen by the scan, or associated, are."""
        from tests.test_ew_wifi_wait import DIRECT, STEP_NAME, end_of_window

        self.boot()
        for w in (1, 2, 3, 4):
            verdict, at = end_of_window(DIRECT)
            r = self.failure("window_timeout", STEP_NAME[at], window=w)
        self.assertEqual((STEP_NAME[at], r["restarts"], r["trial_bad"]), ("scan", 0, 0), r)

    def test_the_same_windows_with_the_access_point_confirmed_do_send_it_back(self):
        from tests.test_ew_wifi_wait import DIRECT, STEP_NAME, end_of_window

        self.boot()
        for w in (1, 2, 3):
            verdict, at = end_of_window(DIRECT + [(4000, dict(associated=1))])
            r = self.failure("no_ip", STEP_NAME[at], window=w)
        self.assertEqual((STEP_NAME[at], r["restarts"], r["trial_bad"]), ("ip", 1, 3), r)


class WhyItWentBack(Base):
    """The old image says why the new one went back (0-5b): the new image's last line before its planned restart carries a word, `ap` (the network was there and the image could not join it or get an address) or
    `host` (anything else), and the old image reads it back from the trial boot log with node_trial_back. The owner's own answer is `host` unless evidence already said more. Without that line (a crash, a power
    loss, a log that was acknowledged) there is nothing to say."""

    def back(self):
        self.n.ask("pending 0", "pending")                                       # the bootloader has gone back: the old image is not on trial
        self.n.ask("boot hooks software", "boot")
        return self.n.ask("back", "back")

    def test_three_windows_where_the_access_point_was_seen_and_the_image_failed_say_ap(self):
        self.boot()
        for w in (1, 2, 3):
            self.failure("no_ip", "join", window=w)
        b = self.back()
        self.assertEqual((b["rc"], b["why"]), (1, "ap"), b)
        self.assertNotEqual(b["id"], 0)

    def test_an_address_that_never_came_is_the_access_point_side_too(self):
        self.boot()
        for w in (1, 2, 3):
            self.failure("no_ip", "ip", window=w)
        self.assertEqual(self.back()["why"], "ap")

    def test_the_session_the_authentication_and_the_announcement_are_the_host(self):
        for step, code in (("session", "session"), ("auth", "hub_auth"), ("announce", "hub_nak")):
            with self.subTest(step=step):
                self.n.close()
                self.setUp()
                self.boot()
                for w in (1, 2, 3):
                    self.failure(code, step, window=w)
                self.assertEqual(self.back()["why"], "host")

    def test_the_last_piece_of_evidence_is_the_one_that_is_told(self):
        self.boot()
        self.failure("no_ip", "join", window=1)
        self.failure("no_ip", "join", window=2)
        self.failure("session", "session", window=3)
        self.assertEqual(self.back()["why"], "host")

    def test_the_owner_choosing_the_old_image_says_host_when_nothing_had_been_counted_and_ap_when_it_had(self):
        self.boot()
        self.assertEqual(self.n.ask("revert", "revert")["restarts"], 1)
        self.assertEqual(self.back()["why"], "host")
        self.n.close()
        self.setUp()
        self.boot()
        self.failure("no_ip", "join", window=1)
        self.n.ask("revert", "revert")
        self.assertEqual(self.back()["why"], "ap")

    def test_the_line_is_found_when_the_log_is_many_pages_long(self):
        """A log of several pages (a page of the read is 2400 bytes): the line at the end is the one that is read."""
        self.boot()
        self.n.ask("log 120 noise-noise-noise-noise-noise-noise", "log")
        for w in (1, 2, 3):
            self.failure("no_ip", "join", window=w)
        self.assertEqual(self.back()["why"], "ap")

    def test_no_line_no_reason(self):
        """An image that was sent back by the bootloader without a planned restart of ours (a crash, the watchdog) left evidence but no such line."""
        self.boot()
        self.failure("no_ip", "join", window=1)
        b = self.back()
        self.assertEqual((b["rc"], b["why"]), (0, ""), b)

    def test_an_acknowledged_log_says_nothing(self):
        self.boot()
        for w in (1, 2, 3):
            self.failure("no_ip", "join", window=w)
        first = self.back()
        self.assertEqual(first["rc"], 1)
        self.n.ask("ack %d" % first["id"], "ack")
        b = self.n.ask("back", "back")
        self.assertEqual((b["rc"], b["why"]), (0, ""), b)

    def test_a_valid_image_leaves_no_reason(self):
        self.boot()
        self.n.ask("accept", "accept")
        b = self.back()
        self.assertEqual(b["rc"], 0, b)


class OwnersAnswer(Base):
    def test_accept_marks_the_image_valid_and_it_is_never_sent_back_after(self):
        self.boot()
        self.failure("no_ip", "ip", window=1)
        a = self.n.ask("accept", "accept")
        self.assertEqual((a["rc"], a["valid"], a["marks"]), (0, 1, 1))
        for w in (2, 3, 4):
            self.assertEqual(self.failure("no_ip", "ip", window=w)["restarts"], 0)

    def test_an_image_the_bootloader_would_not_keep_is_still_on_trial(self):
        """The owner said yes and the boot record could not be written: the next restart takes the image back, so nobody may say that it was kept, and the owner can say it again."""
        self.boot()
        self.n.ask("mark_fails 1", "mark_fails")
        a = self.n.ask("accept", "accept")
        self.assertEqual((a["rc"], a["valid"], a["marks"]), (-2, 0, 1))
        self.assertEqual(self.n.ask("ontrial", "ontrial")["on"], 1)
        a = self.n.ask("accept", "accept")
        self.assertEqual((a["rc"], a["valid"], a["marks"]), (0, 1, 2))

    def test_revert_restarts_into_the_old_image_and_says_why(self):
        self.boot()
        r = self.n.ask("revert", "revert")
        self.assertEqual((r["rc"], r["restarts"]), (0, 1))
        self.assertTrue(any("owner" in l and "old" in l for l in self.trial_lines()))

    def test_both_refuse_an_image_that_is_not_on_trial(self):
        self.boot(pending=0)
        a = self.n.ask("accept", "accept")
        self.assertEqual((a["rc"], a["marks"]), (-1, 0))
        r = self.n.ask("revert", "revert")
        self.assertEqual((r["rc"], r["restarts"]), (-1, 0))

    def test_the_contract_has_the_two_methods_for_the_system_app_only(self):
        C = contract.load()
        m = C["capabilities"]["sys.update"]["methods"]
        for name in ("accept", "revert"):
            self.assertIn(name, m)
        self.assertTrue(C["capabilities"]["sys.update"]["local"])


if __name__ == "__main__":
    unittest.main()
