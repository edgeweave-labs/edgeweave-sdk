"""When an attempt that is associated and has no IP is over (firmware/ew_system/wifi_wait.c, pure, driven through ctypes).

The hole (0-2a): while the radio stays on (the owner is using the device: no 20 s window cap) the wait for Wi-Fi has no bound of its own, and an access point that associates but never gives a lease held
the connection cycle for good: `attempting` stayed 1, the next candidate was tried only on a disconnect event (and DHCP trouble sends none), nothing was recorded and Bluetooth never started. The cycle owns the
attempt's life, so it ends it, on a fact of the DHCP client: it has sent N requests and has no lease (the platform reads lwIP's counter; ESP-IDF v5.5.2: esp_netif_dhcpc_option(ESP_NETIF_IP_REQUEST_RETRY_TIME)).

The tests play the client the way lwIP with ESP-IDF's back-off (lwipopts.h DHCP_REQUEST_BACKOFF_SEQUENCE: 0.5, 1, 2, 4 s, then 4 s) behaves, with the connection cycle's side of it (leave the access point when the rule
says so, then the next candidate or "all tried"), and ask the verdicts at every 100 ms tick, as the platform does:
- associated, DHCP never answers: the attempt ends at the client's own count, the cycle goes to the next candidate, or to "all tried" (BLE, `no_ip` at `ip`), with no window cap and no timer in the rule;
- a window that ends first is still the window's end (window_timeout): the rule does not move it;
- an address that is offered but never acknowledged ends too (the client's request state restarts at 6 sends, so a limit above 6 could never be reached)."""
import ctypes
import unittest

from tests.support import build
from tests.test_ew_wifi_wait import ALL_TRIED, IP, PENDING, WINDOW_OVER, View

ON, NO_LEASE = 0, 1                                  # EW_WIFI_ATTEMPT_*
LIMIT = 6                                            # what the board passes (idf/main/wifi_main.cpp kDhcpSentLimit)
SENDS = [0, 500, 1500, 3500, 7500, 11500, 15500, 19500]   # when the client's n-th request leaves, ms after it started (ESP-IDF's back-off)


class Attempt(ctypes.Structure):
    _fields_ = [("associated", ctypes.c_int), ("got_ip", ctypes.c_int), ("dhcp_sent", ctypes.c_int), ("dhcp_sent_limit", ctypes.c_int)]


def _lib():
    L = ctypes.CDLL(str(build("build/libew_wifiwait.so")))
    L.ew_wifi_attempt_verdict.argtypes = [ctypes.POINTER(Attempt)]
    L.ew_wifi_attempt_verdict.restype = ctypes.c_int
    L.ew_wifi_wait_verdict.argtypes = [ctypes.POINTER(View)]
    L.ew_wifi_wait_verdict.restype = ctypes.c_int
    return L


def attempt(**f):
    base = dict(associated=1, got_ip=0, dhcp_sent=0, dhcp_sent_limit=LIMIT)
    base.update(f)
    return _lib().ew_wifi_attempt_verdict(ctypes.byref(Attempt(**base)))


def sent_by(ms_since_start):
    """The client's request counter, ms after it started (0 before the first request)."""
    return sum(1 for t in SENDS if t <= ms_since_start)


class Cycle:
    """The connection cycle of one radio session, as wifi_main.cpp does it: scan, candidates in order, an attempt at a time. `joins` is, per candidate, when it associates after its attempt began (None: never) and
    `leases` when the lease comes after the association (None: never). Every 100 ms the platform samples the DHCP counter and asks the SDK's two rules."""

    def __init__(self, joins, leases, window_ms=None, scan_ms=2400, limit=LIMIT, offers_only=False):
        self.joins, self.leases, self.window_ms, self.scan_ms, self.limit, self.offers_only = joins, leases, window_ms, scan_ms, limit, offers_only
        self.L = _lib()

    def run(self, until_ms):
        n = len(self.joins)
        k = -1                       # the candidate that is being tried
        t_start = None               # when its attempt began
        untried, attempting, scan_done, assoc, got_ip = n, 0, 0, 0, 0
        log = []
        for t in range(0, until_ms + 1, 100):
            if not scan_done and t >= self.scan_ms:
                scan_done = 1
            if scan_done and not attempting and untried > 0 and not got_ip:
                k += 1
                untried -= 1
                attempting, assoc, t_start = 1, 0, t
            if attempting:
                since = t - t_start
                j = self.joins[k]
                if j is not None and since >= j:
                    assoc = 1
                lease = self.leases[k]
                if assoc and lease is not None and since >= j + lease:
                    got_ip, attempting = 1, 0
                if assoc and attempting:
                    dhcp_t = since - j
                    sent = sent_by(dhcp_t) if not self.offers_only else min(sent_by(dhcp_t), 6)   # an offer was taken: the request state, which restarts after its 6th send
                    a = Attempt(associated=assoc, got_ip=got_ip, dhcp_sent=sent, dhcp_sent_limit=self.limit)
                    if self.L.ew_wifi_attempt_verdict(ctypes.byref(a)) == NO_LEASE:
                        attempting, assoc = 0, 0                 # the platform leaves the access point; the disconnect event makes the cycle go on
            v = View(got_ip=got_ip, window_over=1 if self.window_ms is not None and t >= self.window_ms else 0, known=n, scan_done=scan_done,
                     candidates=n, untried=untried, attempting=attempting, seen=1, associated=assoc)
            verdict = self.L.ew_wifi_wait_verdict(ctypes.byref(v))
            log.append((t, verdict))
            if verdict != PENDING:
                return t, verdict, log
        return None, PENDING, log


class Rule(unittest.TestCase):
    def test_it_ends_at_the_limit_and_not_before(self):
        for sent in range(0, LIMIT):
            self.assertEqual(attempt(dhcp_sent=sent), ON, sent)
        for sent in (LIMIT, LIMIT + 1, 255):
            self.assertEqual(attempt(dhcp_sent=sent), NO_LEASE, sent)

    def test_nothing_is_concluded_before_the_access_point_answered_or_when_an_ip_is_there_or_without_a_limit(self):
        self.assertEqual(attempt(associated=0, dhcp_sent=40), ON, "not associated: the client has not started, a stale counter says nothing")
        self.assertEqual(attempt(got_ip=1, dhcp_sent=40), ON)
        self.assertEqual(attempt(dhcp_sent=40, dhcp_sent_limit=0), ON, "a platform without the counter turns the rule off, it does not guess")

    def test_the_input_is_a_count_not_a_time(self):
        self.assertFalse([n for n, _ in Attempt._fields_ if "ms" in n or "time" in n or "sec" in n])


class Walk(unittest.TestCase):
    def test_associated_and_the_dhcp_never_answers_the_attempt_ends_and_all_tried_is_the_answer(self):
        """One candidate, scan 2.4 s, associated 2.5 s after its attempt began, no lease ever, no window cap (the owner is using the device): ALL_TRIED when the client has sent its 6th request, 11.5 s later."""
        t, v, log = Cycle(joins=[2500], leases=[None]).run(120000)
        self.assertEqual(v, ALL_TRIED)
        self.assertEqual(t, 2400 + 2500 + SENDS[LIMIT - 1], "the tick after the 6th request left, the platform leaves the access point at once")
        self.assertTrue(all(x == PENDING for at, x in log if at < t), "nothing ends it earlier: the access point is waited for until the client says it has no lease")

    def test_without_the_rule_the_same_walk_never_ends(self):
        """What the board did: no limit (0 turns the rule off), no window cap: still waiting after two minutes."""
        t, v, log = Cycle(joins=[2500], leases=[None], limit=0).run(120000)
        self.assertEqual((t, v), (None, PENDING))

    def test_the_next_candidate_is_tried_and_can_succeed(self):
        t, v, log = Cycle(joins=[2500, 1500], leases=[None, 1200]).run(120000)
        self.assertEqual(v, IP)
        self.assertLess(t, 2400 + 2500 + SENDS[LIMIT - 1] + 5000)

    def test_a_lease_that_is_slow_but_comes_before_the_limit_is_waited_for(self):
        """The IP 7 s after the association (the client's 5th request is out at 7.5 s): still an IP."""
        t, v, log = Cycle(joins=[2500], leases=[7000]).run(60000)
        self.assertEqual(v, IP)

    def test_a_window_that_ends_before_the_client_has_sent_enough_is_the_windows_end(self):
        """Locked: the window is 20 s. Associated at 12 s, the 6th request would leave at 23.5 s: the window ends the wait, as before (window_timeout)."""
        t, v, log = Cycle(joins=[9000], leases=[None], window_ms=20000).run(60000)
        self.assertEqual((t, v), (20000, WINDOW_OVER))

    def test_a_locked_window_with_a_normal_access_point_is_untouched(self):
        t, v, log = Cycle(joins=[2500], leases=[1000], window_ms=20000).run(60000)
        self.assertEqual(v, IP)

    def test_an_address_that_is_offered_and_never_acknowledged_ends_too(self):
        """The request state sends up to 6 and then restarts (lwIP dhcp_timeout): a limit of 6 is reached there, a larger one never would be."""
        t, v, log = Cycle(joins=[2500], leases=[None], offers_only=True).run(120000)
        self.assertEqual(v, ALL_TRIED)
        t7, v7, _ = Cycle(joins=[2500], leases=[None], offers_only=True, limit=7).run(120000)
        self.assertEqual((t7, v7), (None, PENDING), "7 is above what the request state can reach: the platform's limit must not exceed 6")


if __name__ == "__main__":
    unittest.main()
