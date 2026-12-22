"""contract/chips.toml, contract/chips.py and tools/check_chips.py: the facts of every chip, what a board on it can run, and the comparison with ESP-IDF (on a small made-up tree, so it needs no ESP-IDF)."""
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from contract import chips
from tests.support import ROOT

FIELDS = {"name", "arch", "cores", "dram_kb", "rtc_kb", "psram", "app_kb", "radio", "ethernet", "usb", "peripherals", "bootloader_offset", "links"}
FAMILIES = {"esp32", "esp32s2", "esp32s3", "esp32c2", "esp32c3", "esp32c5", "esp32c6", "esp32c61", "esp32h2", "esp32p4"}


class Facts(unittest.TestCase):
    def test_every_family_has_every_field_and_nothing_else(self):
        self.assertEqual(set(chips.load()), FAMILIES)
        for chip, c in chips.load().items():
            self.assertEqual(set(c), FIELDS, chip)
            self.assertIn(c["arch"], ("xtensa", "riscv"), chip)

    def test_a_link_needs_the_hardware_for_it(self):
        for chip, c in chips.load().items():
            for link in c["links"]:
                self.assertIn(link, ("wifi", "ethernet", "ble"), chip)
                self.assertTrue(c["ethernet"] if link == "ethernet" else link in c["radio"], (chip, link))


class Support(unittest.TestCase):
    def codes(self, *a, **kw):
        s = chips.support(*a, **kw)
        return s["level"], [w[0] for w in s["why"]]

    def test_psram_decides_between_the_system_layer_and_a_node(self):
        self.assertEqual(self.codes("esp32s3", 8), ("system", []))
        self.assertEqual(self.codes("esp32", 4), ("system", []))
        self.assertEqual(self.codes("esp32s3", 0), ("node", ["no_psram_board"]))         # the board could have had it
        self.assertEqual(self.codes("esp32c6", 0), ("node", ["no_psram_chip"]))          # no board with this chip can

    def test_a_board_without_psram_that_asks_for_an_app_gets_one_where_there_is_room(self):
        for chip, c in chips.load().items():
            self.assertTrue(c["app_kb"] == 0 or c["app_kb"] >= chips.APP_KB_MIN, chip)
            self.assertEqual(chips.support(chip, 0, apps=True)["level"], "app" if c["app_kb"] else "node", chip)
        with mock.patch.dict(chips.load()["esp32c2"], app_kb=0):
            self.assertEqual(self.codes("esp32c2", 0, apps=True), ("node", ["no_psram_chip", "no_app_room"]))
        self.assertEqual(self.codes("esp32s3", 8, apps=True), ("system", []))            # it has more than that already

    def test_a_board_without_a_link_runs_nothing(self):
        self.assertEqual(self.codes("esp32p4", 32), ("system", []))
        self.assertEqual(self.codes("esp32p4", 32, links=[]), ("none", ["no_link"]))     # the Ethernet MAC is there, no PHY is wired
        self.assertEqual(self.codes("esp32h2", 0), ("node", ["no_psram_chip"]))          # Bluetooth through the host is a link
        self.assertEqual(self.codes("esp32h2", 0, links=["wifi"]), ("none", ["no_psram_chip", "no_link"]))   # a link the chip does not have is not a link

    def test_the_words_that_are_not_silicon(self):
        self.assertFalse(chips.is_firmware("host"))
        self.assertFalse(chips.is_firmware("none"))
        self.assertTrue(chips.is_firmware("esp32c3"))


CAPS = '''#define SOC_CPU_CORES_NUM (1U)
#define SOC_WIFI_SUPPORTED 1
#define SOC_BLE_SUPPORTED (1) /*!< BLE */
// #define SOC_IEEE802154_SUPPORTED 1
#define SOC_USB_SERIAL_JTAG_SUPPORTED 1
#define SOC_I2S_SUPPORTED 1
#define SOC_RTC_MEM_SUPPORTED 1
'''
SOC = '''#define SOC_DRAM_LOW 0x3FC80000
#define SOC_DRAM_HIGH 0x3FCE0000
#define SOC_RTC_DATA_LOW 0x50000000
#define SOC_RTC_DATA_HIGH 0x50002000
'''
KBOOT = '''    config BOOTLOADER_OFFSET_IN_FLASH
        hex
        default 0x1000 if IDF_TARGET_ESP32 || IDF_TARGET_ESP32S2
        default 0x2000 if IDF_TARGET_ESP32P4 || IDF_TARGET_ESP32C5 || IDF_TARGET_ESP32H4
        default 0x0
        help
'''


class Page(unittest.TestCase):
    def test_the_table_of_the_design_page_is_what_the_code_works_out(self):
        rows = {}
        for line in (Path(ROOT) / "docs/design/board-support.md").read_text(encoding="utf-8").splitlines():
            cells = [c.strip() for c in line.strip("|").split("|")]
            if len(cells) == 4 and cells[0].startswith("ESP32"):
                rows[cells[0]] = cells
        names = {"wifi": "Wi-Fi", "ethernet": "Ethernet", "ble": "Bluetooth"}
        self.assertEqual(set(rows), {c["name"] for c in chips.load().values()})
        for chip, c in chips.load().items():
            _, level, links, _ = rows[c["name"]]
            self.assertEqual(level.split("`")[1], chips.support(chip, psram_mb=8 if c["psram"] else 0)["level"], chip)
            self.assertEqual([x for x in names if names[x] in links], [x for x in names if x in c["links"]], chip)
            if not c["psram"]:
                self.assertIn("PSRAM", rows[c["name"]][3], chip)
            if not c["rtc_kb"]:
                self.assertIn("RTC memory", rows[c["name"]][3], chip)


    def test_the_table_of_the_small_devices_is_the_one_the_build_checks(self):
        rows = {}
        for line in (Path(ROOT) / "docs/design/small-devices.md").read_text(encoding="utf-8").splitlines():
            cells = [c.strip() for c in line.strip("|").split("|")]
            if len(cells) == 6 and cells[0].startswith("ESP32"):
                rows[cells[0]] = cells
        self.assertEqual({k: int(v[2]) for k, v in rows.items()}, {c["name"]: c["app_kb"] for c in chips.load().values()})
        for name, cells in rows.items():
            self.assertEqual([x == "yes" for x in cells[4:]], [int(cells[2]) >= 48, int(cells[2]) >= 80], name)


class CheckChips(unittest.TestCase):
    def tree(self, caps=CAPS):
        """An ESP-IDF tree in which every chip of the table looks like an ESP32-C3."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        for chip in chips.load():
            d = root / "components" / "soc" / chip / "include" / "soc"
            d.mkdir(parents=True)
            (d / "soc_caps.h").write_text(caps, encoding="utf-8")
            (d / "soc.h").write_text(SOC, encoding="utf-8")
        (root / "components" / "bootloader").mkdir()
        (root / "components" / "bootloader" / "Kconfig.projbuild").write_text(KBOOT, encoding="utf-8")
        return root

    def run_tool(self, root):
        r = subprocess.run([sys.executable, str(ROOT / "tools" / "check_chips.py"), "--idf", str(root), "--json"], capture_output=True, text=True, env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"))
        return r.returncode, json.loads(r.stdout) if r.stdout else None, r.stderr

    def test_a_chip_that_agrees_has_no_error_and_one_that_differs_is_named_field_by_field(self):
        code, out, err = self.run_tool(self.tree())
        self.assertEqual(code, 1, err)
        self.assertEqual([e for e in out["errors"] if e["chip"] == "esp32c3"], [])
        c6 = {e["field"]: e["idf"] for e in out["errors"] if e["chip"] == "esp32c6"}
        self.assertEqual(c6, {"dram_kb": 384, "rtc_kb": 8, "radio": ["wifi", "ble"], "peripherals": ["i2s"]})      # the 802.15.4 line is commented out: it does not count

    def test_the_bootloader_offset_follows_the_target_conditions(self):
        sys.path.insert(0, str(ROOT / "tools"))
        self.addCleanup(sys.path.remove, str(ROOT / "tools"))
        import check_chips
        root = self.tree()
        self.assertEqual({c: check_chips.facts(root, c)["bootloader_offset"] for c in ("esp32", "esp32s2", "esp32s3", "esp32c5", "esp32p4", "esp32c61")},
                         {"esp32": 0x1000, "esp32s2": 0x1000, "esp32s3": 0, "esp32c5": 0x2000, "esp32p4": 0x2000, "esp32c61": 0})

    def test_something_else_than_an_esp_idf_tree_is_refused(self):
        code, _, err = self.run_tool(ROOT / "docs")
        self.assertEqual(code, 2)
        self.assertIn("not an ESP-IDF", err)

    @unittest.skipUnless(os.environ.get("IDF_PATH"), "needs ESP-IDF (IDF_PATH)")
    def test_the_table_agrees_with_the_esp_idf_that_is_installed(self):
        code, out, err = self.run_tool(os.environ["IDF_PATH"])
        self.assertEqual((code, out and out["errors"]), (0, []), err)


if __name__ == "__main__":
    unittest.main()
