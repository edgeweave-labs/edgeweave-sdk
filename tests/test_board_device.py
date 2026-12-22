"""The `[device]` table of a board profile: what `weave device` needs to build, flash and back up a real board (docs/reference/board-profile.md)."""
import re
import tomllib
import unittest
from pathlib import Path

from contract import boardprofile as bp

ROOT = Path(__file__).resolve().parent.parent
BASE = tomllib.loads((ROOT / "tests" / "fixtures" / "boards" / "test-epaper-mono.toml").read_text(encoding="utf-8"))
DEVICE = {"key": "mono", "mac_prefix": "aa:bb:cc", "env": "edgeweave-mono-1.env", "usb_by_id": "usb-1a86_USB_Serial",
          "reset_after": "watchdog_reset", "rescue": True}


def profile(device=None, **top):
    data = dict(BASE, flash_mb=8, **top)
    if device is not None:
        data["device"] = device
    return data


def codes(data):
    return sorted((p["path"], p["code"]) for p in bp.validate(data))


class DeviceTable(unittest.TestCase):
    def test_a_full_table_is_valid_and_is_read_back_as_the_platform_uses_it(self):
        data = profile(dict(DEVICE))
        self.assertEqual(bp.validate(data), [])
        self.assertEqual(bp.device_info(data), {
            "key": "mono", "board": data["id"], "chip": data["chip"], "flash_bytes": 8 * 1024 * 1024, "mac_prefix": "aa:bb:cc",
            "env": "edgeweave-mono-1.env", "reset_after": "watchdog_reset", "rescue": True, "usb_by_id": "usb-1a86_USB_Serial"})

    def test_only_key_and_mac_prefix_are_required_and_the_rest_has_defaults(self):
        data = profile({"key": "mono", "mac_prefix": "aa:bb:cc"})
        self.assertEqual(bp.validate(data), [])
        info = bp.device_info(data)
        self.assertEqual((info["env"], info["reset_after"], info["rescue"], "usb_by_id" in info), ("edgeweave.env", "hard_reset", False, False))
        self.assertEqual(codes(profile({"key": "mono"})), [("device.mac_prefix", "required")])
        self.assertEqual(codes(profile({"mac_prefix": "aa:bb:cc"})), [("device.key", "required")])

    def test_a_board_without_the_table_has_no_device_info(self):
        self.assertIsNone(bp.device_info(profile()))
        self.assertIsNone(bp.device_info({"device": "x"}))

    def test_wrong_values_are_refused_with_the_field_path(self):
        bad = {"key": "Mono", "mac_prefix": "AA:BB:CC", "env": "x.txt", "reset_after": "no_reset", "rescue": "yes", "usb_by_id": "", "mac": "x"}
        self.assertEqual(codes(profile(bad)), sorted([
            ("device.key", "pattern"), ("device.mac_prefix", "pattern"), ("device.env", "pattern"), ("device.reset_after", "enum"),
            ("device.rescue", "type"), ("device.usb_by_id", "too_short"), ("device.mac", "unknown_key")]))

    def test_the_flash_size_is_the_profiles_flash_mb_so_the_table_needs_it(self):
        data = profile({"key": "mono", "mac_prefix": "aa:bb:cc"})
        del data["flash_mb"]
        self.assertEqual(codes(data), [("device", "device_needs_flash")])
        data["flash_mb"] = 0
        self.assertEqual(codes(data), [("device", "device_needs_flash")])

    def test_a_model_of_a_board_pack_counts_as_verified_like_the_other_models_that_ship_with_code(self):
        self.assertEqual(bp.effective_status({}, "pack:edgeweave-board-x"), "verified")
        self.assertEqual(bp.effective_status({}, "mine"), "draft")
        self.assertEqual(bp.effective_status({"status": "draft"}, "pack:edgeweave-board-x"), "draft")

    def test_the_docs_name_every_field_of_the_schema(self):
        text = (ROOT / "docs" / "reference" / "board-profile.md").read_text(encoding="utf-8")
        section = text[text.index("### `[device]`"):text.index("### `[[capability]]`")]
        for field in bp.load_schema()["$defs"]["device"]["properties"]:
            self.assertIn("| `%s` |" % field, section, field)
        for field in re.findall(r"(?m)^(\w+)\s*=", section[section.index("```toml"):]):
            self.assertIn(field, bp.load_schema()["$defs"]["device"]["properties"])

    def test_the_docs_name_every_field_of_the_firmware_table(self):
        text = (ROOT / "docs" / "reference" / "board-profile.md").read_text(encoding="utf-8")
        section = text[text.index("### `[firmware]`"):text.index("## Status, todo and sources")]
        self.assertEqual(set(re.findall(r"(?m)^\| `(\w+)` \|", section)), set(bp.load_schema()["$defs"]["firmware"]["properties"]))


if __name__ == "__main__":
    unittest.main()
