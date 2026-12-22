"""A board without a screen: node_core runs without a framebuffer and without a display callback, stores no picture, and refuses at the start a platform that lacks what every node needs."""
import json
import subprocess
import unittest

from contract import cbor
from tests.support import build

REQUIRED = ["net_connect", "net_send", "net_recv", "net_close", "now_ms", "random", "store_get", "store_put", "wake_reason", "deep_sleep"]


def run(*args):
    r = subprocess.run([str(build("build/fw/node-sensor-test")), *map(str, args)], capture_output=True, text=True, timeout=20)
    assert r.returncode == 0, (r.returncode, r.stderr)
    return json.loads(r.stdout)


class NoScreen(unittest.TestCase):
    def test_the_node_starts_without_a_framebuffer(self):
        self.assertEqual(run("init", "-"), {"rc": 0, "needed": 0})

    def test_a_platform_without_a_callback_every_node_needs_is_refused(self):
        for hook in REQUIRED:
            self.assertEqual(run("init", hook)["rc"], -1, hook)

    def test_a_capability_answers_and_the_screen_is_not_there(self):
        out = run("call", "firmware", "status")
        self.assertEqual(out["rc"], 0)
        self.assertIn("version", cbor.loads(bytes.fromhex(out["out"])))
        out = cbor.loads(bytes.fromhex(run("call", "screen", "show")["out"]))
        self.assertEqual(out, {"ok": False, "error": "not_supported: screen.show"})

    def test_rounds_that_fail_touch_neither_a_panel_nor_a_stored_picture(self):
        out = run("rounds", 12)
        self.assertEqual((out["picture"], out["pending"], out["flush"], out["presented"]), (0, 0, 0, 0))
        self.assertEqual(out["sleeps"], 12)
        self.assertGreater(out["sleep_s"], 0)


if __name__ == "__main__":
    unittest.main()
