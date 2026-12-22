"""The rescue combo (firmware/ew_system/rescue.c through tests/c/rescue_test.c): the rescue key, pressed in the first seconds after the boot and held, switches the device to its factory image.
It is the last way out, so it has to work; and it replaces what the device runs, so nothing but that hold may start it."""
import json
import subprocess
import unittest

from tests.support import build

WINDOW, HOLD = 10_000, 5_000


class Device:
    def __init__(self, test, boot=0):
        self.p = subprocess.Popen([str(build("build/fw/rescue-test"))], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        test.addCleanup(self.close)
        self("boot %d" % boot)

    def __call__(self, line):
        self.p.stdin.write(line + "\n")
        self.p.stdin.flush()
        return json.loads(self.p.stdout.readline())

    def close(self):
        self.p.stdin.close()
        self.p.stdout.close()
        self.p.wait(10)


class TheHold(unittest.TestCase):
    def test_held_long_enough_it_switches_once(self):
        d = Device(self)
        d("now 2000")
        self.assertEqual(d("down"), {"rescues": 0, "held": 1, "wait": HOLD})
        d("now %d" % (2000 + HOLD - 1))
        self.assertEqual(d("step")["rescues"], 0)
        d("now %d" % (2000 + HOLD))
        self.assertEqual(d("step")["rescues"], 1)
        d("now 30000")
        self.assertEqual(d("step"), {"rescues": 1, "held": 0, "wait": -1})

    def test_a_key_that_is_let_go_switches_nothing(self):
        d = Device(self)
        d("now 2000")
        d("down")
        d("now 2150")
        d("up")
        d("now 9000")
        self.assertEqual(d("step"), {"rescues": 0, "held": 0, "wait": -1})

    def test_another_key_and_a_press_after_the_first_seconds_are_not_it(self):
        d = Device(self)
        d("now 2000")
        self.assertEqual(d("other")["held"], 0)
        d("now %d" % (WINDOW + 1))
        self.assertEqual(d("down")["held"], 0)
        d("now 60000")
        self.assertEqual(d("step")["rescues"], 0)


class ATapWhileTheSystemIsBusy(unittest.TestCase):
    def test_a_key_that_went_down_during_a_step_has_not_been_held_at_its_end(self):
        """The step of the ui task took the time when it began and judged the hold with it at its end. A key that went down in between (the input task writes when) lay in the future of that time:
        the difference wrapped to 49 days, and a tap during a busy step right after the boot (an app starting, the panel refreshing) was a hold, and the device went to its factory image."""
        d = Device(self)
        d("now 2300")
        d("down")                                           # 300 ms into a step that began at 2000
        self.assertEqual(d("late 300")["rescues"], 0)
        d("now 2450")
        d("up")
        self.assertEqual(d("step"), {"rescues": 0, "held": 0, "wait": -1})

    def test_and_a_real_hold_is_still_seen_by_a_step_that_is_late(self):
        d = Device(self)
        d("now 2000")
        d("down")
        d("now %d" % (2000 + HOLD + 400))
        self.assertEqual(d("late 300")["rescues"], 1)

    def test_a_hold_that_was_long_enough_counts_whatever_the_step_did_meanwhile(self):
        """The other way round is worse: the device does not go to its rescue image although the user held the key as long as the screen says. The hold was judged only at the end of a step, with the time
        at which that step had begun, so a step that was busy through the whole hold saw a hold that was too short, and when the key was let go before the next one there was nothing left to see."""
        d = Device(self)
        d("now 2000")
        d("down")
        d("now 8000")                                       # held for 6 s; the step that ends now began 6.1 s ago
        self.assertEqual(d("late 6100")["rescues"], 1)

    def test_a_hold_that_ended_before_the_next_step_counts(self):
        d = Device(self)
        d("now 3000")
        d("down")
        d("now 9000")
        self.assertEqual(d("up")["wait"], 0)                # the ui task has something to do at once
        d("now 9500")
        self.assertEqual(d("step"), {"rescues": 1, "held": 0, "wait": -1})

    def test_a_press_after_a_hold_that_was_long_enough_does_not_undo_it(self):
        d = Device(self)
        d("now 1000")
        d("down")
        d("now %d" % (1000 + HOLD))
        d("up")
        d("now %d" % (1100 + HOLD))
        d("down")
        d("up")
        self.assertEqual(d("step")["rescues"], 1)

    def test_a_hold_one_millisecond_short_does_not_count_at_its_end_either(self):
        d = Device(self)
        d("now 1000")
        d("down")
        d("now %d" % (999 + HOLD))
        d("up")
        d("now 20000")
        self.assertEqual(d("step"), {"rescues": 0, "held": 0, "wait": -1})


class TheClockWraps(unittest.TestCase):
    def test_the_first_seconds_do_not_come_back_after_49_days(self):
        d = Device(self, boot=5000)
        d("now 20000")
        self.assertEqual(d("step")["rescues"], 0)           # the first seconds are over
        d("now 8000")                                       # 2^32 ms later the clock shows a time inside them again
        self.assertEqual(d("down")["held"], 0)
        d("now 13000")
        self.assertEqual(d("step")["rescues"], 0)

    def test_a_hold_across_the_wrap_of_the_clock_counts(self):
        d = Device(self, boot=2 ** 32 - 3000)
        d("now %d" % (2 ** 32 - 1000))
        self.assertEqual(d("down")["held"], 1)
        d("now 3999")
        self.assertEqual(d("step")["rescues"], 0)
        d("now 4000")
        self.assertEqual(d("step")["rescues"], 1)


if __name__ == "__main__":
    unittest.main()
