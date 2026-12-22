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


if __name__ == "__main__":
    unittest.main()
