"""The tables that hold a board's capabilities: node_core's (NODE_MAX_CAPS), the ids of messages in flight, and the device system layer's (EW_MAX_LCAPS).

Driven through build/fw/node-caps-test (tests/c/node_caps_test.c) on a board that declares every kind (tests/fixtures/boards/test-full.toml): 22 in the profile, 17 of them announced to the Hub (what
gen_board.py puts in the board header; the other 5 are the system layer's alone), the numbers of a real board. A table of 16 made node_init refuse such a board (the device never started), and the
system layer's table of 28 dropped the last ones without a word.
"""
import json
import subprocess
import tomllib
import unittest

from contract import cbor
from tests.support import ROOT, build

BOARD = tomllib.loads((ROOT / "tests" / "fixtures" / "boards" / "test-full.toml").read_text(encoding="utf-8"))["capability"]
ONLY_LOCAL = {"sys.overlay", "sys.inspect", "sys.capture", "camera.still", "sense.motion"}       # gated and not in gen_board.py's FW_METHODS: never announced
ANNOUNCED = [(c["id"], c["kind"]) for c in BOARD if c["kind"] not in ONLY_LOCAL]


def ask(*args):
    r = subprocess.run([str(build("build/fw/node-caps-test")), *map(str, args)], capture_output=True, text=True, timeout=20)
    if r.returncode != 0:
        raise RuntimeError("node-caps-test %s: %d" % (args, r.returncode))
    return json.loads(r.stdout)


class NodeCaps(unittest.TestCase):
    def test_a_board_may_declare_as_many_as_the_table_holds_and_one_more_is_refused(self):
        limit = ask("init", 1)["max"]
        self.assertEqual(len(ANNOUNCED), 17)
        self.assertGreater(limit, len(BOARD))
        for n in (16, 17, len(BOARD), limit):
            with self.subTest(n=n):
                self.assertEqual(ask("init", n)["rc"], 0)
        self.assertEqual(ask("init", limit + 1)["rc"], -1)

    def test_every_capability_has_topics_of_its_own_up_to_the_last_one(self):
        r = ask("init", ask("init", 1)["max"])
        want = 0x0100
        for first, count in r["topics"]:
            self.assertEqual(first, want)
            want += count

    def test_the_manifest_names_every_capability_and_the_fullest_board_still_fits(self):
        m = cbor.loads(bytes.fromhex(ask("manifest")["cbor"]))
        self.assertEqual([(c["id"], c["kind"]) for c in m["caps"]], ANNOUNCED)
        limit = ask("init", 1)["max"]
        m = ask("manifest", limit)
        self.assertEqual(len(cbor.loads(bytes.fromhex(m["cbor"]))["caps"]), limit)

    def test_the_window_of_messages_in_flight_is_the_room_it_has(self):
        r = ask("window")
        self.assertEqual(r["capacity"], r["room"])           # told more: it writes past the array; told less: the rest is dead memory
        self.assertEqual(r["room"], 16)                      # a window of the link, not a count of capabilities: it does not grow with the board


class SystemLayerCaps(unittest.TestCase):
    def test_nothing_the_device_has_is_dropped_when_it_has_everything(self):
        r = ask("local")
        self.assertEqual(sorted(r["kinds"]), sorted(
            ["display.scene", "input.touch"] + ["input.button"] * 4 + ["sense.battery", "sys.firmware", "sys.clock"]             # the board's own (the side key is the system's)
            + ["raster.text", "sys.apps", "sys.status", "ui.widget", "sys.notify", "sys.settings", "sys.update", "sys.softkeys", "ui.chrome", "sys.app", "net.status"]
            + ["net.http", "net.wifi", "net.cellular"]
            + ["sys.overlay", "sys.inspect", "sys.capture", "audio.mic", "audio.speaker", "camera.still", "sense.motion", "haptic.pulse"]))


if __name__ == "__main__":
    unittest.main()
