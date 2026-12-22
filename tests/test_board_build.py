"""firmware/tools/board_build.py: what a build needs follows from the board profile (chip, flash, PSRAM, links, screen), and a hand-written sdkconfig that says something else is refused."""
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path
from unittest import mock

from contract import boardprofile, chips
from tests.support import ROOT

sys.path.insert(0, str(ROOT / "firmware" / "tools"))
import board_build as bb  # noqa: E402
import gen_board  # noqa: E402

SYSTEM_KINDS = [k for k in gen_board.capgate() if k not in gen_board.FW_METHODS]
GEN = [sys.executable, str(ROOT / "firmware/tools/gen_board.py")]

SCREEN = '''
[[capability]]
id = "screen"
kind = "display.scene"
[capability.spec]
width = %d
height = %d
palette = ["white", "black"]
font_tiers = ["small", "medium", "large"]
refresh = "slow"
sleepy = true
max_elements = %d
max_mask_bytes = 4736
%s
'''
SENSOR = '\n[[capability]]\nid = "temp"\nkind = "sense.temperature"\n'


def board(chip="esp32c6", flash=4, psram=0, extra="", caps=SENSOR):
    return tomllib.loads('id = "t"\nname = "T"\nchip = "%s"\nflash_mb = %d\npsram_mb = %d\n%s%s' % (chip, flash, psram, extra, caps))


def screen(w=296, h=128, elements=30, extra=""):
    return SCREEN % (w, h, elements, extra)


def rows(csv):
    out = {}
    for line in csv.splitlines():
        if line and not line.startswith("#"):
            name, typ, sub, off, size = [x.strip() for x in line.split(",")][:5]
            out[name] = (typ, sub, int(off, 16), int(size, 16))
    return out


class Sdkconfig(unittest.TestCase):
    def text(self, *a, **kw):
        return bb.sdkconfig(board(*a, **kw), "/gen/t_partitions.csv").splitlines()

    def test_the_chip_and_the_flash_come_from_the_profile_on_every_chip(self):
        for chip in chips.load():
            t = self.text(chip, 8, extra='[firmware]\nlinks = ["%s"]\n' % chips.load()[chip]["links"][0])
            self.assertIn('CONFIG_IDF_TARGET="%s"' % chip, t)
            self.assertIn("CONFIG_ESPTOOLPY_FLASHSIZE_8MB=y", t)

    def test_psram_is_on_only_when_the_board_has_it_and_the_firmware_uses_it(self):
        self.assertFalse([x for x in self.text("esp32c6") if "SPIRAM" in x])
        t = self.text("esp32s3", 16, 8, '[firmware]\npsram = "octal"\n')
        self.assertIn("CONFIG_SPIRAM=y", t)
        self.assertIn("CONFIG_SPIRAM_MODE_OCT=y", t)
        self.assertFalse([x for x in self.text("esp32s3", 16, 8, '[firmware]\npsram = "off"\n') if "SPIRAM" in x])
        self.assertIn("CONFIG_SPIRAM=y", self.text("esp32", 4, 4))                    # one mode only: nothing to choose

    def test_a_chip_with_two_psram_modes_needs_the_board_to_say_which(self):
        with self.assertRaisesRegex(bb.Refused, "quad.*octal"):
            self.text("esp32s3", 16, 8)

    def test_bluetooth_is_configured_only_for_a_board_that_uses_it_as_a_link(self):
        self.assertFalse([x for x in self.text("esp32c6") if "CONFIG_BT_" in x])
        t = self.text("esp32h2")                                                       # no Wi-Fi on this chip: Bluetooth is the link
        self.assertIn("CONFIG_BT_NIMBLE_ENABLED=y", t)
        self.assertFalse([x for x in t if "WIFI" in x])

    def test_the_console_uses_what_the_chip_has(self):
        self.assertIn("CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y", self.text("esp32c3"))
        self.assertIn("CONFIG_ESP_CONSOLE_UART_DEFAULT=y", self.text("esp32"))
        self.assertIn("CONFIG_ESP_CONSOLE_UART_DEFAULT=y", self.text("esp32s3", extra='[firmware]\nconsole = "uart"\n'))


class Partitions(unittest.TestCase):
    def table(self, *a, **kw):
        return rows(bb.partitions(board(*a, **kw)))

    def test_no_table_overlaps_or_leaves_the_flash(self):
        for flash in (2, 4, 8, 16, 32):
            for caps in (SENSOR, screen(), screen(800, 480, 60)):
                t = self.table("esp32c3", flash, caps=caps)
                end = 0x9000
                for name, (typ, _, off, size) in sorted(t.items(), key=lambda kv: kv[1][2]):
                    self.assertGreaterEqual(off, end, (flash, name))
                    self.assertEqual(off % (0x10000 if typ == "app" else 0x1000), 0, (flash, name))
                    end = off + size
                self.assertLessEqual(end, flash * 1024 * 1024)

    def test_two_update_slots_from_four_megabytes_and_one_fixed_image_below(self):
        t = self.table("esp32c3", 4)
        self.assertEqual(t["ota_0"][3], t["ota_1"][3])
        self.assertGreaterEqual(t["ota_0"][3], 0x1C0000)
        small = self.table("esp32c2", 2)
        self.assertNotIn("ota_0", small)
        self.assertNotIn("otadata", small)
        self.assertEqual(small["factory"][:2], ("app", "factory"))

    def test_the_picture_store_holds_five_pictures_and_only_exists_for_a_screen_that_keeps_one(self):
        self.assertNotIn("fbstore", self.table("esp32c3", 4))
        self.assertNotIn("fbstore", self.table("esp32c3", 4, caps=screen(240, 320, 40, "emissive = true")))
        self.assertEqual(self.table("esp32c3", 4, caps=screen(296, 128))["fbstore"], ("data", "0x40", self.table("esp32c3", 4, caps=screen(296, 128))["fbstore"][2], 5 * 0x2000))    # 4736 bytes and the header: two sectors
        self.assertEqual(self.table("esp32s3", 8, caps=screen(800, 480, 60, "ghost_hard = 100"))["fbstore"][3], 5 * 0xD000)          # 48000 + 3000 (the ledger) + the header


class Limits(unittest.TestCase):
    def test_the_node_has_room_for_what_the_board_declares_and_never_less_than_the_default(self):
        text = bb.limits(board(caps=screen(800, 480, 60, "max_image_bytes = 192000")))
        self.assertIn("#define NODE_FB_MAX 384000", text)
        self.assertRegex(text, r"#define NODE_RPC_MAX (\d+)")
        self.assertGreaterEqual(int(text.split("NODE_RPC_MAX ")[1].split()[0]), 192000 + 60 * 64)
        small = bb.limits(board())
        self.assertIn("#define NODE_RPC_MAX 16384", small)
        self.assertIn("#define NODE_MAX_ELEMENTS 64", small)

    def test_the_room_of_the_system_counts(self):
        caps = screen(480, 800, 100).replace('kind = "display.scene"', 'kind = "display.scene"\nsystem_elements = 60')
        self.assertIn("#define NODE_MAX_ELEMENTS 160", bb.limits(board(caps=caps)))


class Hardware(unittest.TestCase):
    def test_the_pins_of_the_profile_are_macros_and_a_part_behind_an_expander_is_a_comment(self):
        h = bb.hardware(board(extra='[pins.epd]\nmosi = 9\nspi_hz = 4000000\nbusy = "TCA9555 P0.3"\n[pins.i2c]\nsda = 1\n[pins.i2c.addr]\nsht40 = 68\n'))
        self.assertIn("#define EW_PIN_EPD_MOSI 9\n", h)
        self.assertIn("#define EW_PIN_EPD_SPI_HZ 4000000\n", h)
        self.assertIn("#define EW_PIN_I2C_ADDR_SHT40 68\n", h)
        self.assertNotIn("#define EW_PIN_EPD_BUSY", h)
        self.assertIn("TCA9555 P0.3", h)

    def test_what_the_board_has_is_a_macro_for_the_shared_components(self):
        h = bb.hardware(board("esp32h2"))
        self.assertIn("#define EW_LINK_BLE 1", h)
        self.assertNotIn("EW_LINK_WIFI", h)
        self.assertIn("#define EW_BOARD_PSRAM 0", h)
        self.assertIn('#define EW_BOARD_LEVEL "node"', h)
        self.assertIn("#define EW_BOARD_OTA 1", h)
        self.assertIn("#define EW_BOARD_OTA 0", bb.hardware(board("esp32c2", 2)))


class OneApp(unittest.TestCase):
    """`[firmware] apps = "one"`: an app runs on the device itself, without PSRAM (docs/design/small-devices.md)."""
    ONE = '[firmware]\napps = "one"\n'
    LIT = screen(128, 128, 32, "emissive = true").replace("4736", "512")

    def limit(self, text, name):
        return int(text.split("#define %s " % name)[1].split()[0])

    def test_a_board_that_does_not_ask_for_it_is_built_as_before(self):
        b = board("esp32c3", 4, caps=self.LIT)
        self.assertIn('#define EW_BOARD_LEVEL "node"', bb.hardware(b))
        self.assertNotIn("EW_BOARD_APP", bb.hardware(b))  # a board that does not ask for it gets the files it had before
        self.assertNotIn("EW_BOARD_APP", bb.cmake(b, "t"))
        self.assertNotIn("ewapps", bb.partitions(b))
        self.assertNotIn("WIFI_STATIC_RX", bb.sdkconfig(b, "/x.csv"))
        self.assertEqual(self.limit(bb.limits(b), "NODE_RPC_MAX"), 16384)

    def test_the_build_makes_room_for_the_app(self):
        b = board("esp32c3", 4, extra=self.ONE, caps=self.LIT)
        self.assertIn('#define EW_BOARD_LEVEL "app"', bb.hardware(b))
        self.assertIn("#define EW_BOARD_APP 1", bb.hardware(b))
        self.assertIn("set(EW_BOARD_APP 1)", bb.cmake(b, "t"))
        self.assertIn("CONFIG_ESP_WIFI_IRAM_OPT=n", bb.sdkconfig(b, "/x.csv").splitlines())
        text = bb.limits(b)
        self.assertLess(self.limit(text, "NODE_RPC_MAX"), 6000)
        self.assertGreaterEqual(self.limit(text, "NODE_RPC_MAX"), 512 + 32 * 64)                  # what the screen declares still fits
        self.assertGreaterEqual(self.limit(text, "NODE_RPC_MAX"), 4096 + 512)                     # a piece of a package or of an image in whole sectors
        self.assertEqual(self.limit(text, "NODE_MAX_ELEMENTS"), 32)

    def test_a_paper_screen_keeps_its_ledger_of_ghosts(self):
        b = board("esp32c3", 4, extra=self.ONE, caps=screen(296, 128, 30, "ghost_hard = 100"))
        self.assertGreaterEqual(self.limit(bb.limits(b), "NODE_GHOST_MAX_TILES"), 19 * 8)

    def test_bluetooth_alone_has_no_wifi_settings(self):
        self.assertNotIn("WIFI", bb.sdkconfig(board("esp32h2", 4, extra=self.ONE), "/x.csv"))

    def test_installed_apps_have_a_place_of_two_equal_halves(self):
        for flash in (2, 4, 8, 16):
            t = rows(bb.partitions(board("esp32c3", flash, extra=self.ONE)))
            typ, sub, off, size = t["ewapps"]
            self.assertEqual((typ, sub), ("data", "0x42"))
            self.assertEqual(size % 0x2000, 0)
            self.assertGreaterEqual(size // 2, 0x8000)
            end = 0x9000
            for name, (kind, _, at, n) in sorted(t.items(), key=lambda kv: kv[1][2]):
                self.assertGreaterEqual(at, end, (flash, name))
                end = at + n
            self.assertLessEqual(end, flash * 1024 * 1024)

    def test_a_chip_that_has_no_room_for_it_is_refused_with_the_number(self):
        b = board("esp32c2", 4, extra=self.ONE)
        self.assertEqual(boardprofile.validate(b), [])
        with mock.patch.dict(chips.load()["esp32c2"], app_kb=0):                                 # every chip of the table has the room today
            with self.assertRaisesRegex(bb.Refused, "apps.*32 KB"):
                bb.files(b, "/x/board_t", "t")
            self.assertEqual([(p["path"], p["code"]) for p in boardprofile.validate(b)], [("firmware.apps", "not_on_chip")])


class Check(unittest.TestCase):
    """A hand-written sdkconfig.defaults next to the profile: the two must not contradict each other."""

    def check(self, data, text):
        return [p[0] for p in bb.check_sdkconfig(data, text)]

    def test_what_agrees_or_is_not_said_passes(self):
        b = board("esp32s3", 16, 8, '[firmware]\npsram = "octal"\n')
        self.assertEqual(self.check(b, 'CONFIG_IDF_TARGET="esp32s3"\nCONFIG_ESPTOOLPY_FLASHSIZE_16MB=y\nCONFIG_SPIRAM=y\nCONFIG_SPIRAM_MODE_OCT=y\n'), [])
        self.assertEqual(self.check(b, bb.sdkconfig(b, "p.csv")), [])

    def test_every_contradiction_is_named(self):
        b = board("esp32c6", 16)
        self.assertEqual(self.check(b, 'CONFIG_IDF_TARGET="esp32s3"\nCONFIG_ESPTOOLPY_FLASHSIZE_8MB=y\nCONFIG_SPIRAM=y\n'), ["target", "flash", "psram"])
        self.assertEqual(self.check(board("esp32s3", 8, 8), 'CONFIG_IDF_TARGET="esp32s3"\n'), ["psram"])          # the board has it, the build does not turn it on and nobody says so

    def test_the_tool_exits_with_the_answer(self):
        with tempfile.TemporaryDirectory() as d:
            p, s = Path(d) / "board.toml", Path(d) / "sdkconfig.defaults"
            p.write_text('id = "t"\nname = "T"\nchip = "esp32c6"\nflash_mb = 4\n' + SENSOR, encoding="utf-8")
            s.write_text('CONFIG_IDF_TARGET="esp32s3"\n', encoding="utf-8")
            r = subprocess.run([sys.executable, str(ROOT / "firmware/tools/board_build.py"), "check", str(p), str(s)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 1)
            self.assertIn("esp32c6", r.stderr)
            s.write_text('CONFIG_IDF_TARGET="esp32c6"\n', encoding="utf-8")
            self.assertEqual(subprocess.run([sys.executable, str(ROOT / "firmware/tools/board_build.py"), "check", str(p), str(s)]).returncode, 0)


class Refusals(unittest.TestCase):
    def test_a_chip_nobody_knows_is_refused_with_the_known_ones(self):
        with self.assertRaisesRegex(bb.Refused, "esp32c6"):
            bb.sdkconfig(board("esp32-c6"), "p.csv")

    def test_a_kind_of_the_system_layer_needs_a_board_that_can_run_it(self):
        cam = '\n[[capability]]\nid = "cam"\nkind = "camera.still"\n'
        with self.assertRaisesRegex(bb.Refused, r"camera\.still.*PSRAM"):
            bb.check_kinds(board("esp32c6", caps=cam), SYSTEM_KINDS)
        bb.check_kinds(board("esp32s3", 16, 8, caps=cam), SYSTEM_KINDS)
        bb.check_kinds(board("esp32c3", caps='\n[[capability]]\nid = "mic"\nkind = "audio.mic"\n'), SYSTEM_KINDS)                 # node_core streams it: no system layer needed
        bb.check_kinds(board("none", 0, caps=cam), SYSTEM_KINDS)                                                                    # a simulated board has no silicon to check

    def test_gen_board_writes_the_build_files_only_when_asked_and_refuses_in_one_sentence(self):
        toml = 'id = "t"\nname = "T"\nchip = "%s"\nflash_mb = 4\npsram_mb = 0\n'
        with tempfile.TemporaryDirectory() as d:
            p, out = Path(d) / "board.toml", Path(d) / "gen/board_t.h"
            p.write_text(toml % "esp32c6" + screen(), encoding="utf-8")
            subprocess.run(GEN + [str(p), str(out)], check=True)
            self.assertEqual(sorted(x.name for x in out.parent.iterdir()), ["board_t.h", "board_t_caps.h", "board_t_syssrc.cmake", "board_t_syssrc.mk"])
            subprocess.run(GEN + [str(p), str(out), "--build"], check=True)
            for x in ("hw.h", "limits.h", "sdkconfig", "partitions.csv", "build.cmake"):
                self.assertTrue((out.parent / ("board_t_" + x)).is_file(), x)
            self.assertIn(str(out.parent / "board_t_partitions.csv"), (out.parent / "board_t_sdkconfig").read_text(encoding="utf-8"))
            p.write_text(toml % "esp32c6" + screen() + '\n[[capability]]\nid = "cam"\nkind = "camera.still"\n', encoding="utf-8")
            r = subprocess.run(GEN + [str(p), str(out)], capture_output=True, text=True)
            self.assertNotEqual(r.returncode, 0)
            self.assertRegex(r.stderr, r"^gen_board: t: only the device system layer provides camera\.still")
            self.assertNotIn("Traceback", r.stderr)


class Profile(unittest.TestCase):
    """contract/boardprofile.py: the facts of the profile against the facts of the chip."""

    def codes(self, *a, **kw):
        return [(p["path"], p["code"]) for p in boardprofile.validate(board(*a, **kw))]

    def test_memory_links_and_console_the_chip_cannot_have(self):
        self.assertEqual(self.codes("esp32c6"), [])
        self.assertEqual(self.codes("esp32c6", 4, 8), [("psram_mb", "not_on_chip")])
        self.assertEqual(self.codes("esp32h2", extra='[firmware]\nlinks = ["wifi"]\n'), [("firmware.links[0]", "not_on_chip")])
        self.assertEqual(self.codes("esp32", 4, 4, '[firmware]\npsram = "octal"\n'), [("firmware.psram", "not_on_chip")])
        self.assertEqual(self.codes("esp32", extra='[firmware]\nconsole = "usb_serial_jtag"\n'), [("firmware.console", "not_on_chip")])

    def test_an_unknown_chip_is_only_a_problem_for_a_board_that_is_flashed(self):
        self.assertEqual(self.codes("esp32s31"), [])                                       # a model for the simulator may be ahead of the firmware
        self.assertEqual(self.codes("esp32s31", extra='[device]\nkey = "x"\nmac_prefix = "aa:bb:cc"\n'), [("chip", "unknown_chip")])


if __name__ == "__main__":
    unittest.main()
