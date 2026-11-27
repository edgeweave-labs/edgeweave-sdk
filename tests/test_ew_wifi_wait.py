"""What ends a sync window's wait for Wi-Fi (firmware/ew_system/wifi_wait.c, pure, driven through ctypes): the facts of the connection cycle decide, not a number of seconds.

The old rule was a timer (the platform waited 6 s for an IP, then gave up on Wi-Fi), and a normal connection takes 5 to 6.6 s (scan 2.4 s, join 4.9 s, IP 5.5 to 6.6 s): every window was a throw of the dice, and an
access point that was not there was found out after the whole 6 s. The tests play two whole windows as a timeline of facts and look at the verdict at every 100 ms tick, which is how a platform asks:
- a slow access point (the IP comes at 7 s, or at 18 s) is waited for as long as the window is open: nothing in the verdict depends on how long it has been, there is no clock in its arguments;
- no known network in range (the scan saw none, or nothing is known at all) is the answer at the scan, about 2.4 s, and the platform goes to Bluetooth then, not after a fixed wait;
- every candidate tried and failed is the answer when the last attempt fails; one still running is not;
- the window being over ends the wait; an IP that is there wins over a window that is just over."""
import ctypes
import unittest

from tests.support import build

PENDING, IP, NONE_IN_RANGE, ALL_TRIED, WINDOW_OVER = 0, 1, 2, 3, 4          # EW_WIFI_WAIT_*


class View(ctypes.Structure):
    _fields_ = [("got_ip", ctypes.c_int), ("window_over", ctypes.c_int), ("known", ctypes.c_int), ("scan_done", ctypes.c_int),
                ("candidates", ctypes.c_int), ("untried", ctypes.c_int), ("attempting", ctypes.c_int)]


def verdict(**facts):
    L = ctypes.CDLL(str(build("build/libew_wifiwait.so")))
    L.ew_wifi_wait_verdict.argtypes = [ctypes.POINTER(View)]
    L.ew_wifi_wait_verdict.restype = ctypes.c_int
    return L.ew_wifi_wait_verdict(ctypes.byref(View(**facts)))


def play(timeline, until_ms, step=100):
    """The verdict at every tick of a window. timeline: [(at_ms, facts that change)]; returns [(t, verdict)] and the first tick whose verdict is not PENDING."""
    facts = dict(got_ip=0, window_over=0, known=1, scan_done=0, candidates=0, untried=0, attempting=0)
    events = sorted(timeline)
    seen = []
    for t in range(0, until_ms + 1, step):
        while events and events[0][0] <= t:
            facts.update(events.pop(0)[1])
        v = verdict(**facts)
        seen.append((t, v))
        if v != PENDING:
            return seen, t, v
    return seen, None, PENDING


class Windows(unittest.TestCase):
    def test_an_access_point_that_gives_its_ip_at_7_seconds_is_waited_for(self):
        """Scan 2.4 s, join 4.9 s, the IP at 7 s: the old 6 s rule gave up on it."""
        seen, t, v = play([(2400, dict(scan_done=1, candidates=1, untried=1)), (4900, dict(untried=0, attempting=1)), (7000, dict(got_ip=1, attempting=0))], 19900)
        self.assertEqual((t, v), (7000, IP))
        self.assertTrue(all(x == PENDING for at, x in seen if at < 7000), "nothing but the IP ended the wait before 7 s")

    def test_a_slow_one_is_waited_for_up_to_the_end_of_the_window_and_no_further(self):
        seen, t, v = play([(2400, dict(scan_done=1, candidates=1, untried=1)), (4900, dict(untried=0, attempting=1)), (20000, dict(window_over=1))], 25000)
        self.assertEqual((t, v), (20000, WINDOW_OVER), "still waiting at 19.9 s: no timer in it, only the window's end")
        self.assertTrue(all(x == PENDING for at, x in seen if at < 20000))

    def test_an_access_point_that_is_not_there_is_known_at_the_scan_and_the_platform_goes_to_bluetooth_within_3_seconds(self):
        seen, t, v = play([(2400, dict(scan_done=1, candidates=0))], 19900)
        self.assertEqual(v, NONE_IN_RANGE)
        self.assertLessEqual(t, 3000)

    def test_nothing_known_at_all_is_the_answer_at_once(self):
        seen, t, v = play([(0, dict(known=0))], 19900)
        self.assertEqual((t, v), (0, NONE_IN_RANGE))

    def test_before_the_scan_is_back_there_is_no_answer(self):
        for at in range(0, 5000, 500):
            self.assertEqual(verdict(got_ip=0, window_over=0, known=2, scan_done=0, candidates=0, untried=0, attempting=0), PENDING)

    def test_all_tried_is_the_answer_when_the_last_attempt_has_failed_and_not_while_it_runs(self):
        # two candidates: the first fails at 6 s, the second is running until 11 s and fails
        seen, t, v = play([(2400, dict(scan_done=1, candidates=2, untried=2)), (2500, dict(untried=1, attempting=1)), (6000, dict(attempting=0)),
                           (6100, dict(untried=0, attempting=1)), (11000, dict(attempting=0))], 19900)
        self.assertEqual((t, v), (11000, ALL_TRIED))
        self.assertTrue(all(x == PENDING for at, x in seen if at < 11000), "between two attempts and during the last one it still waits")

    def test_a_scan_that_could_not_be_made_still_has_every_known_network_as_a_candidate(self):
        """The board says scan_done with all the known networks as candidates (the old rule: try them all, most recent first)."""
        self.assertEqual(verdict(got_ip=0, window_over=0, known=3, scan_done=1, candidates=3, untried=3, attempting=0), PENDING)

    def test_the_ip_wins_over_everything_and_the_window_over_wins_over_the_rest(self):
        self.assertEqual(verdict(got_ip=1, window_over=1, known=0, scan_done=1, candidates=0, untried=0, attempting=0), IP)
        self.assertEqual(verdict(got_ip=0, window_over=1, known=0, scan_done=1, candidates=0, untried=0, attempting=0), WINDOW_OVER)
        self.assertEqual(verdict(got_ip=0, window_over=1, known=2, scan_done=0, candidates=0, untried=0, attempting=0), WINDOW_OVER)

    def test_the_function_has_no_clock(self):
        """The whole input is the facts of the view: a struct of ints, no time."""
        names = [f[0] for f in View._fields_]
        self.assertFalse([n for n in names if "ms" in n or "time" in n or "sec" in n], names)


if __name__ == "__main__":
    unittest.main()
