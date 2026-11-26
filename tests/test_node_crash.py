"""The evidence of a crash stays on the device until the Hub has saved it: sys.firmware.last_crash reads it without clearing anything, ack_crash clears exactly that record.

Driven through build/fw/node-crash-test (tests/c/node_crash_test.c): the real node_core on a fake platform whose crash record lives outside the node, like the coredump partition of a
board ("boot" makes a new node on top of it). What these tests pin down (each of them fails on the old behaviour, where the record was erased the moment it was written to the log):
- reading is not clearing: the same record is there on the second read and after a reboot;
- ack clears the record it names and nothing else: a newer crash (a different id) is left alone;
- a new crash replaces the old record (one record, the latest);
- a board without the hooks says not_supported and does not even declare the two methods (an older Hub rejects a whole capability that declares a method it does not know);
- a record that cannot be read or cleared is an error, never "no crash".
"""
import json
import subprocess
import unittest

import contract
from contract import cbor
from tests.support import build

DRIVER = "build/fw/node-crash-test"


class Node:
    def __init__(self):
        self.proc = subprocess.Popen([str(build(DRIVER))], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def ask(self, line, until=None):
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        row = self.proc.stdout.readline()
        if not row:
            raise RuntimeError("node-crash-test ended (%s)" % self.proc.poll())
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


class CrashEvidence(unittest.TestCase):
    def setUp(self):
        self.n = Node()
        self.addCleanup(self.n.close)
        self.C = contract.load()

    def last(self):
        r = self.n.reply("last", "last")
        self.assertEqual(self.n.rc, 0)
        return r

    def ack(self, i):
        r = self.n.reply("ack %d" % i, "ack")
        self.assertEqual(self.n.rc, 0)
        return r

    def record(self):
        return self.n.ask("record", "record")

    def test_no_crash_says_so(self):
        self.assertEqual(self.last(), {"present": False})
        self.assertEqual(self.record()["last_calls"], 1)

    def test_a_crash_is_read_with_its_lines_and_is_still_there_afterwards(self):
        self.n.ask("crash 4242 1 3", "crash")
        first = self.last()
        self.assertEqual(first, {"present": True, "id": 4242, "same_image": True, "lines": ["line 0 of 4242", "line 1 of 4242", "line 2 of 4242"]})
        self.assertEqual(self.last(), first)                                        # reading clears nothing
        self.assertEqual(self.record()["id"], 4242)
        self.n.ask("boot hooks", "boot")                                            # a reboot: the record is on the device, not in the node
        self.assertEqual(self.last(), first)

    def test_the_reply_is_what_the_contract_says(self):
        self.n.ask("crash 7 0 2", "crash")
        m = self.C["capabilities"]["sys.firmware"]["methods"]
        contract.checker().fields(m["last_crash"]["result"], self.last(), "result")
        contract.checker().fields(m["last_crash"]["result"], {"present": False}, "result")
        contract.checker().fields(m["ack_crash"]["result"], self.ack(7), "result")

    def test_same_image_is_left_out_when_the_device_does_not_know(self):
        self.n.ask("crash 9 -1 1", "crash")
        self.assertNotIn("same_image", self.last())
        self.n.ask("crash 9 0 1", "crash")
        self.assertIs(self.last()["same_image"], False)

    def test_ack_clears_the_record_it_names(self):
        self.n.ask("crash 4242 1 2", "crash")
        self.assertEqual(self.ack(4242), {"ok": True, "cleared": True})
        self.assertEqual(self.last(), {"present": False})
        self.assertEqual(self.ack(4242), {"ok": True, "cleared": False})            # already gone: nothing to clear, not an error

    def test_ack_of_an_older_id_leaves_a_newer_crash_alone(self):
        self.n.ask("crash 1 1 1", "crash")
        old = self.last()["id"]
        self.n.ask("crash 2 1 1", "crash")                                          # the node crashed again before the ack arrived
        self.assertEqual(self.ack(old), {"ok": True, "cleared": False})
        self.assertEqual(self.last()["id"], 2)

    def test_a_new_crash_replaces_the_old_record(self):
        self.n.ask("crash 1 1 2", "crash")
        self.n.ask("crash 2 1 1", "crash")
        r = self.last()
        self.assertEqual((r["id"], r["lines"]), (2, ["line 0 of 2"]))

    def test_the_lines_are_capped_at_what_the_buffer_holds(self):
        self.n.ask("crash 5 1 99", "crash")
        self.assertEqual(len(self.last()["lines"]), 6)

    def test_a_record_that_cannot_be_read_is_an_error_not_no_crash(self):
        self.n.ask("crash 5 1 1", "crash")
        self.n.proc.stdin.write("fail_read\n")
        r = self.n.reply("last", "last")
        self.assertIs(r["ok"], False)
        self.assertTrue(r["error"].startswith("crash_record_unreadable"))

    def test_a_record_that_cannot_be_cleared_is_an_error(self):
        self.n.ask("crash 5 1 1", "crash")
        self.n.proc.stdin.write("fail_ack\n")
        r = self.n.reply("ack 5", "ack")
        self.assertIs(r["ok"], False)
        self.assertTrue(r["error"].startswith("crash_record_unclearable"))

    def test_ack_needs_an_id(self):
        self.n.ask("crash 5 1 1", "crash")
        r = self.n.reply("ack_noargs", "ack")
        self.assertIs(r["ok"], False)
        self.assertTrue(r["error"].startswith("bad_args"))
        self.assertEqual(self.record()["id"], 5)

    def methods(self):
        m = cbor.loads(bytes.fromhex(self.n.ask("manifest", "manifest")["hex"]))
        return next(c["methods"] for c in m["caps"] if c["kind"] == "sys.firmware")

    def test_a_board_without_the_hooks_says_not_supported_and_does_not_declare_the_methods(self):
        old = ["status", "begin", "chunk", "finish", "abort", "restart", "rescue"]
        self.assertEqual(self.methods(), old + ["last_crash", "ack_crash"])
        self.n.ask("boot nohooks", "boot")
        self.assertEqual(self.methods(), old)                                       # an older Hub would refuse the whole capability for a method it does not know
        for line in ("last", "ack 5"):
            r = self.n.reply(line, line.split()[0])
            self.assertIs(r["ok"], False)
            self.assertTrue(r["error"].startswith("not_supported"))


if __name__ == "__main__":
    unittest.main()
