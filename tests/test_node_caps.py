"""What a node announces, and the tables that hold a board's capabilities: node_core's (NODE_MAX_CAPS), the ids of messages in flight, and the device system layer's (EW_MAX_LCAPS).

Driven through build/fw/node-caps-test (tests/c/node_caps_test.c) on a board that declares every kind (tests/fixtures/boards/test-full.toml): 22 in the profile, 17 of them announced to the Hub (what
gen_board.py puts in the board header; the other 5 are the system layer's alone), the numbers of a real board. A table of 16 made node_init refuse such a board (the device never started), and the
system layer's table of 28 dropped the last ones without a word.
"""
import json
import subprocess
import sys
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

    def test_the_picture_store_is_sized_for_what_the_node_stores(self):
        """board_build.py sizes the flash partition of the picture from the profile; node_core.c decides what it writes there."""
        w, h = 96, 64
        sys.path.insert(0, str(ROOT / "firmware" / "tools"))
        import board_build
        self.assertEqual(ask("init", 1)["fb_needed"], w * h + w * h // 8 + board_build.picture_bytes({"capability": BOARD}))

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

    def announced(self, *without):
        """(kind -> its declaration) of what the node announces when the platform lacks these callbacks."""
        m = cbor.loads(bytes.fromhex(ask("manifest", len(ANNOUNCED), *without)["cbor"]))
        return {c["id"]: c for c in m["caps"]}

    def test_what_the_platform_has_no_driver_for_is_not_announced(self):
        everything = self.announced()
        self.assertEqual(everything["mic"]["methods"], ["start", "read", "stop"])
        self.assertEqual(everything["speaker"]["methods"], ["play", "chunk", "stop", "set_volume"])
        for callback, gone in (("mic_start", {"mic"}), ("mic_read", {"mic"}), ("mic_stop", {"mic"}), ("speaker_chunk", {"speaker"}), ("speaker_stop", {"speaker"}),
                               ("log_tail", {"log"}), ("clock_now", {"clock"}), ("ext_call", {"install", "widget"}), ("debug_status", {"debug"})):
            with self.subTest(callback=callback):
                left = self.announced(callback)
                self.assertEqual(set(everything) - set(left), gone)
                self.assertEqual(left, {k: v for k, v in everything.items() if k not in gone})     # the others keep their topics
        self.assertEqual(set(self.announced("all")), {"screen", "touch", "prev", "next", "vol_up", "vol_down", "side", "battery", "sleep", "fw"})

    def test_the_led_and_the_buzzer_follow_the_same_rule(self):
        for without, ids in (((), ["led", "tone"]), (("led_set",), ["tone"]), (("tone_play",), ["led"]), (("all",), [])):
            with self.subTest(without=without):
                self.assertEqual([c["id"] for c in cbor.loads(bytes.fromhex(ask("outputs", "-", *without)["cbor"]))["caps"]], ids)

    def test_a_backlight_has_the_methods_the_board_can_do(self):
        def methods(*without):
            caps = cbor.loads(bytes.fromhex(ask("backlight", "-", *without)["cbor"]))["caps"]
            return caps[0]["methods"] if caps else None
        self.assertEqual(methods(), ["set", "get", "off", "idle", "wake"])
        self.assertEqual(methods("screen_off", "screen_idle", "screen_wake"), ["set", "get"])        # a light that can only be dimmed
        self.assertEqual(methods("backlight_set", "backlight_get"), ["off", "idle", "wake"])
        self.assertIsNone(methods("all"))

    def test_a_node_without_room_for_a_second_image_does_not_offer_an_update(self):
        fw = self.announced()["fw"]["methods"]
        self.assertTrue({"begin", "chunk", "finish", "abort", "rescue"} <= set(fw))
        for callback in ("ota_begin", "ota_write", "ota_finish"):
            self.assertEqual(set(fw) - set(self.announced(callback)["fw"]["methods"]), {"begin", "chunk", "finish", "abort"}, callback)
        self.assertEqual(set(fw) - set(self.announced("ota_boot_factory")["fw"]["methods"]), {"rescue"})
        self.assertTrue({"status", "restart"} <= set(self.announced("all")["fw"]["methods"]))

    def test_a_scene_from_the_hub_is_held_to_what_the_screen_tells_apps(self):
        """The node renders more than the declared max_elements when the board keeps room for the system's own overlay (system_elements); that room is not an app's, wherever the app runs."""
        def show(origin, count):
            r = ask("show", origin, count)
            self.assertEqual(r["rc"], 0)
            r = cbor.loads(bytes.fromhex(r["out"]))
            return r.get("result", r)                                                                 # over the link the result comes in an RpcReply
        self.assertTrue(show("remote", 16)["ok"])
        self.assertIn("too_many_elements", show("remote", 17)["error"])
        self.assertTrue(show("local", 26)["ok"])                                                      # the system layer composes the app's scene, its chrome and the overlay
        self.assertIn("too_many_elements", show("local", 27)["error"])

    def test_a_self_lit_screen_is_drawn_row_by_row_when_the_framebuffer_is_smaller_than_it(self):
        for rows, pieces in ((8, 8), (24, 3), (1, 64), (64, 1)):
            with self.subTest(rows=rows):
                r = ask("bands", rows, 16)
                self.assertEqual((r["init"], r["rc"], r["pieces"], r["tallest"], r["in_order"], r["end"], r["same"], r["presented"]), (0, 0, pieces, rows, 1, 64, 1, 1))
                self.assertTrue(cbor.loads(bytes.fromhex(r["out"]))["ok"])
                self.assertEqual(r["after"], pieces)            # rounds without the Hub, offline ones too, leave the panel alone
                self.assertEqual(r["methods"], ["show"])        # no picture is kept: no snapshot is promised
        r = ask("bands", 8, 17)                                 # a scene that is refused sends nothing to the panel
        self.assertEqual((r["pieces"], r["presented"]), (0, 0))
        self.assertIn("too_many_elements", cbor.loads(bytes.fromhex(r["out"]))["error"])
        r = ask("bands", 8, 16, -1)                             # a panel that fails stops the picture at once and the caller is told
        self.assertEqual(r["pieces"], 1)
        self.assertIn("display_failed", cbor.loads(bytes.fromhex(r["out"]))["error"])
        self.assertEqual(ask("bands", 0, 16).get("init"), 0)    # 0 = this test's ordinary full framebuffer
        self.assertIn("snapshot", ask("bands", 0, 16)["methods"])

    def test_a_speaker_without_a_volume_control_is_a_speaker_without_that_method(self):
        self.assertEqual(self.announced("speaker_set_volume")["speaker"]["methods"], ["play", "chunk", "stop"])

    def test_the_window_of_messages_in_flight_is_the_room_it_has(self):
        r = ask("window")
        self.assertEqual(r["capacity"], r["room"])           # told more: it writes past the array; told less: the rest is dead memory
        self.assertEqual(r["room"], 16)                      # a window of the link, not a count of capabilities: it does not grow with the board


class SystemLayerCaps(unittest.TestCase):
    def test_nothing_the_device_has_is_dropped_when_it_has_everything(self):
        r = ask("local", len(ANNOUNCED), "all")             # node_core has no streaming driver, the system layer has its own: its apps have the microphone and the speaker all the same
        self.assertEqual(sorted(r["kinds"]), sorted(
            ["display.scene", "input.touch"] + ["input.button"] * 4 + ["sense.battery", "sys.firmware", "sys.clock"]             # the board's own (the side key is the system's)
            + ["raster.text", "sys.apps", "sys.status", "ui.widget", "sys.notify", "sys.settings", "sys.update", "sys.softkeys", "ui.chrome", "sys.app", "net.status"]
            + ["net.http", "net.wifi", "net.cellular"]
            + ["sys.overlay", "sys.inspect", "sys.capture", "audio.mic", "audio.speaker", "camera.still", "sense.motion", "haptic.pulse"]))


if __name__ == "__main__":
    unittest.main()
