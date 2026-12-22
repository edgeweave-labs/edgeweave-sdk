"""The log of a trial boot stays on the device until the Hub has saved it: sys.firmware.trial_log reads it without clearing anything, ack_trial_log clears exactly that one, and an image
that has been marked valid writes nothing more and leaves nothing to read.

Driven through build/fw/node-trial-test (tests/c/node_trial_test.c): the real node_core and the real store (firmware/ew_system/ew_triallog.c) on a NOR flash model that lives outside the
node, like the flash of a board ("boot" makes a new node on top of it). What these tests pin down (each of them fails without the feature: the methods did not exist, and a restart of a new image
that never became valid left nothing behind once the remote log's 4 KB ring buffer was overwritten):
- a trial boot that restarts without a panic leaves its log for the next boot, with the version, the image and how the trial ended;
- reading is not clearing: the same log is there on the second read and after a reboot; the flash is not touched by a read;
- ack clears the log it names and nothing else, and costs no erase;
- an image marked valid writes nothing more and its log is not offered;
- a board without the hooks (or one of the version before this) does not declare the two methods (an older Hub rejects a whole capability that declares a method it does not know)
  and says not_supported if called;
- a log that cannot be read or cleared is an error, never "nothing there".
"""
import json
import subprocess
import unittest

import contract
from contract import cbor
from tests.support import build

DRIVER = "build/fw/node-trial-test"
OLD = ["status", "begin", "chunk", "finish", "abort", "restart", "rescue"]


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

    def reply(self, line, until):
        e = self.ask(line, until)
        self.rc = e["rc"]
        return cbor.loads(bytes.fromhex(e["reply"]))

    def close(self):
        try:
            self.proc.stdin.write("quit\n")
            self.proc.stdin.flush()
        except OSError:
            pass
        self.proc.wait(timeout=10)
        self.proc.stdout.close()
        self.proc.stdin.close()


class TrialEvidence(unittest.TestCase):
    def setUp(self):
        self.n = Node()
        self.addCleanup(self.n.close)
        self.C = contract.load()

    def trial(self, offset=0):
        r = self.n.reply("trial %d" % offset, "trial")
        self.assertEqual(self.n.rc, 0)
        return r

    def ack(self, i):
        r = self.n.reply("ack %d" % i, "ack")
        self.assertEqual(self.n.rc, 0)
        return r

    def flash(self):
        return self.n.ask("flash", "flash")

    def failed_trial(self, lines=30, reset="software", version="v0.2.32", app="1a2b3c4d"):
        """A trial boot that logs, restarts without ever being marked valid, and the next boot (the image that was rolled back to)."""
        n = self.n
        n.ask("boot hooks power_on", "boot")
        n.ask("begin %s %s" % (version, app), "begin")
        n.ask("log %d wifi" % lines, "log")
        n.ask("pump 100 1", "pump")                         # the planned restart flushes the rest
        n.ask("boot hooks %s" % reset, "boot")              # the old image comes back; the reason it came back is how the trial ended

    def test_nothing_says_so(self):
        self.assertEqual(self.trial(), {"present": False})

    def test_a_trial_boot_that_restarts_without_a_panic_leaves_its_log(self):
        self.failed_trial(reset="task_wdt")
        r = self.trial()
        self.assertTrue(r["present"])
        self.assertNotEqual(r["id"], 0)
        self.assertEqual((r["version"], r["app"], r["reset"]), ("v0.2.32", "1a2b3c4d", "task_wdt"))
        self.assertEqual(r["lines"][0], "=== boot #7 reset=software kept=0 ===")
        self.assertEqual(r["lines"][1:], ["wifi line %d" % k for k in range(30)])
        self.assertIs(r["more"], False)
        self.assertEqual(r["omitted"], 0)

    def test_a_page_the_power_went_out_on_does_not_make_the_log_unreadable(self):
        """The trial that ends in a power loss is one the log is kept for. The page that was being programmed then holds bytes nobody wrote (on NOR a cell that was to become 0 may still read 1),
        and a reply with one byte that is not UTF-8 in a text is refused as a whole by the Hub: the evidence could neither be read nor acked, until the next trial overwrote it."""
        n = self.n
        n.ask("boot hooks power_on", "boot")
        n.ask("begin v0.2.32 1a2b3c4d", "begin")
        n.ask("log 30 wifi", "log")
        n.ask("pump 100 1", "pump")
        torn = n.ask("tear 100", "tear")
        self.assertGreater(torn["bytes"], 103)
        n.ask("boot hooks power_on", "boot")
        r = self.trial()                                    # cbor.loads refuses a text that is not UTF-8
        self.assertTrue(r["present"])
        self.assertEqual(r["lines"][0], "=== boot #7 reset=software kept=0 ===")
        self.assertEqual(r["lines"][1:5], ["wifi line %d" % k for k in range(4)])
        self.assertTrue(any("?" in t for t in r["lines"]), r["lines"])      # what the page lost is marked, not passed on
        self.assertTrue(self.ack(r["id"])["ok"])

    def test_the_reply_is_what_the_contract_says(self):
        self.failed_trial()
        m = self.C["capabilities"]["sys.firmware"]["methods"]
        contract.checker().fields(m["trial_log"]["result"], self.trial(), "result")
        contract.checker().fields(m["trial_log"]["result"], {"present": False}, "result")
        contract.checker().fields(m["ack_trial_log"]["result"], self.ack(self.trial()["id"]), "result")

    def test_reading_is_not_clearing(self):
        self.failed_trial()
        first = self.trial()
        before = self.flash()
        for _ in range(3):
            self.assertEqual(self.trial(), first)
        self.assertEqual(self.flash(), before)                # a read does not touch the flash
        self.n.ask("boot hooks software", "boot")             # another boot: the log is on the device, not in the node
        self.assertEqual(self.trial(), first)

    def test_a_long_log_comes_in_pages_that_end_on_a_line(self):
        self.failed_trial(lines=500)
        got, offset, pages = [], 0, 0
        while True:
            r = self.trial(offset)
            pages += 1
            got += r["lines"]
            self.assertLessEqual(sum(len(x) + 1 for x in r["lines"]), 2400)
            if not r["more"]:
                break
            self.assertGreater(r["next"], offset)
            offset = r["next"]
        self.assertGreater(pages, 1)
        self.assertEqual(got[1:], ["wifi line %d" % k for k in range(len(got) - 1)])

    def test_ack_clears_the_one_it_names_and_costs_no_erase(self):
        self.failed_trial()
        i = self.trial()["id"]
        self.assertEqual(self.ack(i + 1), {"ok": True, "cleared": False})
        self.assertTrue(self.trial()["present"])
        before = self.flash()
        self.assertEqual(self.ack(i), {"ok": True, "cleared": True})
        self.assertEqual(self.flash()["erases"], before["erases"])
        self.assertEqual(self.trial(), {"present": False})
        self.assertEqual(self.ack(i), {"ok": True, "cleared": False})     # already gone: not an error
        self.n.ask("boot hooks software", "boot")
        self.assertEqual(self.trial(), {"present": False})

    def test_a_newer_trial_is_not_cleared_by_the_ack_of_an_older_one(self):
        self.failed_trial(version="v0.2.32")
        old = self.trial()["id"]
        self.n.ask("begin v0.2.33 99999999", "begin")
        self.n.ask("log 5 again", "log")
        self.n.ask("pump 5000 1", "pump")
        self.n.ask("boot hooks software", "boot")
        r = self.trial()
        self.assertEqual(r["version"], "v0.2.33")
        self.assertNotEqual(r["id"], old)
        self.assertEqual(self.ack(old), {"ok": True, "cleared": False})
        self.assertEqual(self.trial()["version"], "v0.2.33")

    def test_ack_needs_an_id(self):
        self.failed_trial()
        r = self.n.reply("ack_noargs", "ack")
        self.assertIs(r["ok"], False)
        self.assertTrue(r["error"].startswith("bad_args"))
        self.assertTrue(self.trial()["present"])

    def test_an_image_that_became_valid_writes_nothing_and_leaves_nothing(self):
        n = self.n
        n.ask("boot hooks power_on", "boot")
        n.ask("begin v0.2.32 1a2b3c4d", "begin")
        n.ask("log 20 wifi", "log")
        n.ask("pump 100 0", "pump")
        n.ask("validate", "validate")
        marks = self.flash()
        n.ask("log 200 later", "log")
        for t in range(1000, 200000, 4999):
            self.assertEqual(n.ask("pump %d 0" % t, "pump")["wrote"], 0)
            self.assertEqual(n.ask("pump %d 1" % t, "pump")["wrote"], 0)
        n.ask("validate", "validate")                                      # the node core calls it at every connection
        after = self.flash()
        self.assertEqual((after["programs"], after["erases"], after["bytes"], after["sum"]), (marks["programs"], marks["erases"], marks["bytes"], marks["sum"]))
        self.assertEqual(self.trial(), {"present": False})
        n.ask("boot hooks software", "boot")
        self.assertEqual(self.trial(), {"present": False})

    def test_a_flash_that_cannot_be_read_is_an_error_not_nothing(self):
        self.failed_trial()
        self.n.ask("fail read", "fail")
        r = self.n.reply("trial 0", "trial")
        self.assertIs(r["ok"], False)
        self.assertTrue(r["error"].startswith("trial_log_unreadable"))

    def test_a_flash_that_cannot_be_written_leaves_the_log_and_says_so(self):
        self.failed_trial()
        i = self.trial()["id"]
        self.n.ask("fail write", "fail")
        r = self.n.reply("ack %d" % i, "ack")
        self.assertIs(r["ok"], False)
        self.assertTrue(r["error"].startswith("trial_log_unclearable"))
        self.n.ask("fail none", "fail")
        self.assertEqual(self.trial()["id"], i)

    def test_no_offset_means_the_start_and_one_past_the_end_is_empty(self):
        self.failed_trial()
        r = self.n.reply("trial_noargs", "trial")
        self.assertTrue(r["present"])
        self.assertEqual(self.trial(10**6)["lines"], [])

    def methods(self):
        m = cbor.loads(bytes.fromhex(self.n.ask("manifest", "manifest")["hex"]))
        return next(c["methods"] for c in m["caps"] if c["kind"] == "sys.firmware")

    def test_a_board_without_the_hooks_says_not_supported_and_does_not_declare_the_methods(self):
        self.n.ask("boot hooks power_on", "boot")
        self.assertEqual(self.methods(), OLD + ["last_crash", "ack_crash", "trial_log", "ack_trial_log"])
        self.n.ask("boot nohooks power_on", "boot")
        self.assertEqual(self.methods(), OLD)                              # an older Hub would refuse the whole capability for a method it does not know
        for line in ("trial 0", "ack 5"):
            r = self.n.reply(line, line.split()[0])
            self.assertIs(r["ok"], False)
            self.assertTrue(r["error"].startswith("not_supported"))

    def test_a_board_of_the_version_before_declares_exactly_what_it_did(self):
        self.n.ask("boot crashonly power_on", "boot")
        self.assertEqual(self.methods(), OLD + ["last_crash", "ack_crash"])


if __name__ == "__main__":
    unittest.main()
