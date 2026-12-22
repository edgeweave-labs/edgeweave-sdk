"""The GATT carriage when the central changes under a session (firmware/idf/common/ew_ble_gatt, driven by tests/c/ble_gatt_test.cpp on a small FreeRTOS and NimBLE).

NimBLE's task sees at once that one central went and another came; the node's task finds out at its next call. What was agreed on with the first (a session, the proof that it knows the key) must not carry over
to the second. The change happens once at every place where NimBLE's task can come in, so each run is the whole list of what can happen between two calls, and no run depends on timing."""
import json
import subprocess
import unittest

from tests.support import build

RECORDS, FROM_PEER = 12, 3


def runs(scenario):
    p = subprocess.run([str(build("build/fw/ble-gatt-test")), scenario], capture_output=True, text=True, timeout=120)
    if p.returncode != 0:
        raise AssertionError((p.returncode, p.stderr))
    return [json.loads(l) for l in p.stdout.splitlines()]


class TheCentralChanges(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.swap = runs("swap")

    def test_it_was_tried_in_the_middle_of_everything(self):
        self.assertGreater(len(self.swap), 100)
        self.assertEqual([r["hit"] for r in self.swap if r["end"] == "ok"][-1], 0)          # the last run is the one in which nothing happened

    def test_nothing_breaks(self):
        self.assertEqual([(r["n"], r["end"]) for r in self.swap if r["end"] != "ok"], [])

    def test_a_session_talks_to_one_central(self):
        bad = []
        for r in self.swap:
            links = {}                                                      # session -> the centrals it sent to or heard from
            for x in r.get("sent", []):
                link, rec = x.split(":")
                links.setdefault(rec.split(".")[0], set()).add(link)
            for x in r.get("got", []):
                session, rec = x.split(":")
                links.setdefault(session, set()).add(rec.split(".")[0])
            if any(len(v) > 1 for v in links.values()):
                bad.append((r["n"], links))
        self.assertEqual(bad, [])

    def test_what_a_central_hears_begins_with_a_session_and_has_no_gap(self):
        bad = []
        for r in self.swap:
            for link in "AB":
                heard = [x.split(":")[1].split(".") for x in r.get("sent", []) if x.startswith(link)]
                want = {}
                for session, k in heard:
                    if int(k) != want.get(session, 0):
                        bad.append((r["n"], link, session, k))
                    want[session] = int(k) + 1
        self.assertEqual(bad, [])

    def test_the_new_central_gets_a_whole_session_and_nothing_it_wrote_is_lost(self):
        for r in self.swap:
            with self.subTest(n=r["n"]):
                self.assertGreater(r.get("done", 0), 0, r)
                last = "B" if r["hit"] else "A"
                self.assertEqual([x for x in r["sent"] if x.startswith("%s:%d." % (last, r["done"]))], ["%s:%d.%d" % (last, r["done"], k) for k in range(RECORDS)])
                self.assertEqual([x for x in r["got"] if x.startswith("%d:" % r["done"])], ["%d:%s.%d" % (r["done"], last, k) for k in range(FROM_PEER)])


class TheLargestFrame(unittest.TestCase):
    def test_a_buffer_of_the_announced_payload_and_six_takes_it(self):
        """What ew_ble_max_frame() says and what a receive needs belong together: a caller with less room than that loses the session at the first full frame."""
        last = runs("full")[-1]
        self.assertEqual((last["hit"], last["end"], last["done"]), (0, "ok", 1))
        self.assertEqual([len(x.split(":", 1)[1]) for x in last["got"]], [508, 509, 509])          # ATT_MTU 512: a value is at most 509


class TheCentralGoes(unittest.TestCase):
    def test_the_session_ends_and_nothing_breaks(self):
        rows = runs("drop")
        self.assertGreater(len(rows), 100)
        self.assertEqual([(r["n"], r["end"]) for r in rows if r["end"] != "ok"], [])
        for r in rows:
            self.assertEqual({x.split(":")[0] for x in r["sent"]} - {"A"}, set(), r)


if __name__ == "__main__":
    unittest.main()
