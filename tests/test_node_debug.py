"""What node_core does for Debug Mode (tests/c/node_debug_test.c): "the device itself opened it" cannot be said over the network, a reply to the Hub has the fields every Hub knows, and the platform may
draw its mark into every picture, whoever sent it."""
import json
import subprocess
import unittest

from contract import cbor
from tests.support import build


class NodeDebug(unittest.TestCase):
    def setUp(self):
        self.p = subprocess.Popen([str(build("build/fw/node-debug-test"))], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def tearDown(self):
        self.p.stdin.close()
        self.p.wait(5)
        self.p.stdout.close()

    def ask(self, line):
        self.p.stdin.write(line + "\n")
        self.p.stdin.flush()
        return json.loads(self.p.stdout.readline())

    def call(self, who, method, args=None):
        return cbor.loads(bytes.fromhex(self.ask("%s %s %s" % (who, method, cbor.dumps(args or {}).hex()))["hex"]))

    def test_the_network_cannot_say_it_is_the_device(self):
        r = self.call("remote", "enable", {"by": "someone", "from": "device"})
        self.assertFalse(r["ok"])
        self.assertTrue(r["error"].startswith("denied"), r)
        self.assertEqual(self.ask("enabled")["n"], 0)                          # the platform was not even asked

    def test_the_network_opens_it_as_itself_and_the_device_as_the_device(self):
        self.assertTrue(self.call("remote", "enable", {"by": "someone", "from": "cli"})["ok"])
        self.assertEqual(self.ask("enabled"), {"event": "enabled", "n": 1, "from": "cli"})
        self.assertTrue(self.call("local", "enable", {"by": "me", "from": "device"})["ok"])
        self.assertEqual(self.ask("enabled")["from"], "device")

    def test_the_name_of_who_opened_it_is_a_text_however_long_it_is(self):
        """The node keeps 31 bytes of the name. Cut inside a character, every status after that was a reply that a Hub refuses as a whole: no way to see whether Debug Mode is on."""
        for by in ("王小明的 MacBook Pro（書房的電腦）", "x" + "書" * 20, "xx" + "書" * 20, "x" * 29 + "\U0001f600", "a" * 40, "短"):
            with self.subTest(by=by):
                self.assertTrue(self.call("remote", "enable", {"by": by, "from": "cli"})["ok"])
                got = self.call("remote", "status")["result"]["by"]
                self.assertTrue(by.startswith(got), got)
                self.assertGreater(len(got.encode()), min(len(by.encode()), 31) - 4)       # and no more than the one character is lost
                self.assertLessEqual(len(got.encode()), 31)

    def test_a_log_with_bytes_that_are_no_text_can_be_read(self):
        """A line out of memory that survived a crash, out of flash and out of a ring of bytes: each is written by its own code, and one byte that is not UTF-8 made the Hub refuse the whole reply."""
        self.ask("lines " + (b"boot \xe6\x9b ok \xff" + "書".encode()).hex())
        want = "boot ?? ok ?書"
        for cap, method in (("fw", "last_crash"), ("debug", "log"), ("log", "tail")):
            with self.subTest(method=method):
                r = cbor.loads(bytes.fromhex(self.ask("ask %s %s" % (cap, method))["hex"]))
                self.assertTrue(r["ok"], r)
                line = r["result"]["lines"][0]
                self.assertEqual(line["text"] if method == "tail" else line, want)

    def test_only_the_device_reads_whether_the_cable_is_open(self):
        self.assertTrue(self.call("local", "status")["usb"])
        self.assertNotIn("usb", self.call("remote", "status")["result"])        # a Hub of the version before refuses a field it does not know

    def test_the_mark_is_in_every_picture_and_goes_away(self):
        self.assertEqual(self.ask("paint 1")["rc"], 0)
        shown = self.ask("px 5 3")
        self.assertEqual((shown["v"], shown["presents"]), (1, 1))              # it went to the panel at once, no new scene needed
        for who in ("local", "remote"):
            self.ask("show %s white" % who)
            self.assertEqual(self.ask("px 5 3")["v"], 1, who)
        self.ask("paint 0")
        self.assertEqual(self.ask("px 5 3")["v"], 0)
        self.ask("show local white")
        self.assertEqual(self.ask("px 5 3")["v"], 0)

    def snapshot(self, args):
        return self.ask("snapshot " + cbor.dumps(args).hex())

    def test_a_snapshot_is_what_the_screen_shows_and_on_request_the_scene_without_the_mark(self):
        """Who drew a scene and wants to know whether it arrived compares every pixel: the mark, which is not of the scene, would be a difference on a device in Debug Mode."""
        self.ask("show remote white")
        clean = self.snapshot({})
        self.assertEqual((clean["ok"], clean["px"]), (1, 0))
        self.ask("paint 1")
        self.assertEqual(self.snapshot({})["px"], 1)                           # the plain one is what a person sees
        self.assertEqual(self.snapshot({"scene": False})["px"], 1)
        presents = self.ask("px 5 3")["presents"]
        lifted = self.snapshot({"scene": True, "later": 1})
        self.assertEqual((lifted["px"], lifted["sha"]), (0, clean["sha"]))     # the hash is of the pixels that were sent
        after = self.ask("px 5 3")
        self.assertEqual((after["v"], after["presents"]), (1, presents))              # the mark never left the screen
        self.assertEqual(self.snapshot({"scene": 3})["ok"], 0)

    def test_a_mark_that_cannot_be_lifted_is_said_and_not_sent_as_the_scene(self):
        self.ask("show remote white")
        self.ask("paint 1")
        self.ask("stuck 1")
        self.assertEqual(self.snapshot({"scene": True})["ok"], 0)
        self.assertEqual(self.snapshot({})["ok"], 1)


if __name__ == "__main__":
    unittest.main()
