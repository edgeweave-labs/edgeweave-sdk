"""A panel that moves on its own while the caller goes on (node_present_nowait): the real node_core over a fake panel (tests/c/node_panel_test.c).

A refresh of electronic paper takes 0.5 to 1 s. While somebody operates the screen nobody waits for it: a picture is handed over, what is drawn meanwhile stays in the framebuffer, and the newest one goes out when
the panel has stopped. What must not be lost on the way: the newest picture, a refresh that failed, the strongest refresh that was asked for, and the order before a restart or a sleep."""
import json
import subprocess
import unittest

from contract import cbor
from tests.support import build

WHITE, BLACK = "white", "black"


class Node:
    def __init__(self):
        self.proc = subprocess.Popen([str(build("build/fw/node-panel-test"))], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def __call__(self, line):
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        r = json.loads(self.proc.stdout.readline())
        if "OVERLAP" in r["did"]:
            raise AssertionError("a refresh began while the panel was moving: %s" % r)
        return r

    def show(self, background, refresh=None, dot=None):
        """`dot`: a small black square at that x, so that two pictures of one background differ."""
        scene = {"background": background, "elements": [] if dot is None else [{"kind": "rect", "x": dot, "y": 40, "w": 8, "h": 8, "color": "black", "filled": True}]}
        return self("show " + cbor.dumps(dict({"scene": scene}, **({"refresh": refresh} if refresh else {}))).hex())

    def close(self):
        self.proc.stdin.close()
        self.proc.stdout.close()
        self.proc.wait(10)


class Base(unittest.TestCase):
    def setUp(self):
        self.n = Node()
        self.addCleanup(self.n.close)

    def first(self):
        """A picture on a panel that stands still, and from then on nobody waits."""
        self.n.show(WHITE)
        self.n("nowait 1")


class NobodyWaits(Base):
    def test_off_is_the_default_and_every_show_returns_when_the_panel_is_done(self):
        r = self.n.show(WHITE)
        self.assertEqual((r["did"], r["due"], r["open"]), (["present"], 0, 0))
        self.assertGreaterEqual(r["took"], 500)

    def test_a_picture_is_handed_over_and_the_caller_goes_on(self):
        self.first()
        r = self.n.show(WHITE, dot=8)
        self.assertEqual((r["did"], r["open"], r["due"]), (["present_nowait"], 1, 0))
        self.assertLess(r["took"], 100)                             # not over yet: the time is that of the hand-over
        self.assertEqual(self.n("moving")["rc"], 1)
        self.n("stop")
        r = self.n("moving")
        self.assertEqual((r["rc"], r["open"]), (0, 0))
        self.assertGreaterEqual(r["took"], 500)                     # ... and now it is the panel's

    def test_a_platform_that_cannot_tell_when_the_panel_stops_is_waited_for(self):
        self.n("no_settle")
        self.n("boot")
        self.first()
        self.assertEqual(self.n.show(WHITE, dot=8)["did"], ["present"])


class WhatIsDrawnMeanwhile(Base):
    def test_the_newest_picture_goes_out_once_when_the_panel_has_stopped(self):
        self.first()
        self.n.show(WHITE, dot=8)
        for dot in (16, 24):
            r = self.n.show(WHITE, dot=dot)
            self.assertEqual((r["did"], r["due"]), ([], 1))
        r = self.n.show(BLACK)
        self.assertEqual((r["did"], r["due"], r["panel"] == r["fb"]), ([], 1, False))
        self.assertEqual(self.n("due_now")["did"], [])              # the panel still moves
        self.n("stop")
        r = self.n("due_now")
        self.assertEqual((r["did"], r["due"], r["panel"] == r["fb"]), (["present_nowait"], 0, True))
        self.n("stop")
        self.assertEqual(self.n("due_now")["did"], [])              # and nothing is left

    def test_a_full_refresh_that_was_asked_for_is_not_lost_under_a_later_picture(self):
        self.first()
        self.n.show(WHITE, dot=8)
        self.n.show(WHITE, dot=16, refresh="full")
        self.n.show(WHITE, dot=24)
        self.n("stop")
        r = self.n("due_now")
        self.assertEqual((r["did"], r["mode"]), (["present_nowait"], "full"))
        self.n("stop")
        self.assertEqual(self.n.show(WHITE, dot=32)["mode"], "partial")     # once

    def test_a_refresh_that_failed_makes_the_next_one_a_full_one(self):
        self.first()
        self.assertEqual(self.n.show(WHITE, dot=8)["mode"], "partial")
        self.n("fail")
        self.assertEqual(self.n.show(WHITE, dot=16)["mode"], "full")
        self.n("stop")
        self.assertEqual(self.n.show(WHITE, dot=24)["mode"], "partial")

    def test_a_show_that_waits_ends_the_one_in_flight_first(self):
        self.first()
        self.n.show(WHITE, dot=8)
        self.n("nowait 0")
        r = self.n.show(BLACK)
        self.assertEqual((r["did"], r["panel"] == r["fb"], r["open"]), (["wait", "present"], True, 0))


class BeforeTheDeviceGoes(Base):
    def drawn_while_moving(self):
        self.first()
        self.n.show(WHITE, dot=8)
        self.n.show(BLACK)

    def test_finish_shows_what_was_drawn_last(self):
        self.drawn_while_moving()
        r = self.n("finish")
        self.assertEqual((r["did"], r["panel"] == r["fb"], r["due"], r["open"]), (["wait", "present"], True, 0, 0))
        self.assertEqual(self.n("finish")["did"], [])

    def test_a_restart_waits_for_the_panel_and_then_the_picture_is_stored(self):
        self.drawn_while_moving()
        r = self.n("revert")
        self.assertEqual((r["did"], r["panel"] == r["fb"]), (["wait", "present", "flush", "restart"], True))

    def test_the_restart_into_the_rescue_image_too(self):
        """The picture was stored first and the panel waited for after: what was drawn last was on the panel and not in the store, so the next start did not know the panel."""
        self.drawn_while_moving()
        r = self.n("rescue")
        self.assertEqual((r["did"], r["panel"] == r["fb"]), (["wait", "present", "flush", "boot_factory", "restart"], True))

    def test_the_restart_at_the_end_of_a_trial_too(self):
        self.n("trial")
        self.n("boot")
        self.drawn_while_moving()
        r = self.n("cycle")
        i = r["did"].index("restart")                               # on a device it does not return
        self.assertEqual((r["did"][i - 1], r["due"], r["open"]), ("flush", 0, 0), r)
        self.assertLess(r["did"].index("present"), r["did"].index("flush"))

    def test_a_sleep_does_too(self):
        self.drawn_while_moving()
        r = self.n("cycle")
        self.assertEqual(r["did"][-2:], ["flush", "deep_sleep"])
        self.assertIn("present", r["did"])
        self.assertEqual((r["due"], r["open"]), (0, 0))


if __name__ == "__main__":
    unittest.main()
