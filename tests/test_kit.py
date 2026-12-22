"""firmware/idf/kit: what can be checked without ESP-IDF. The builds themselves are firmware/tools/build_matrix.py (needs ESP-IDF)."""
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

from contract import boardprofile, chips
from tests.support import ROOT

sys.path.insert(0, str(ROOT / "firmware" / "tools"))
import board_build  # noqa: E402
import build_matrix  # noqa: E402

KIT = ROOT / "firmware" / "idf" / "kit"


class Matrix(unittest.TestCase):
    def test_every_chip_of_the_table_is_built(self):
        self.assertEqual({v[0] for v in build_matrix.variants().values()}, set(chips.load()))
        self.assertLessEqual(set(chips.load()), set(build_matrix.variants()))                     # one plain node each

    def test_every_profile_of_the_matrix_is_valid_and_generates(self):
        with tempfile.TemporaryDirectory() as d:
            for name, v in build_matrix.variants().items():
                with self.subTest(name=name):
                    text = build_matrix.profile(name, v)
                    b = tomllib.loads(text)
                    self.assertEqual(boardprofile.validate(b), [])
                    p = Path(d) / name / "board.toml"
                    p.parent.mkdir()
                    p.write_text(text, encoding="utf-8")
                    r = subprocess.run([sys.executable, str(ROOT / "firmware/tools/gen_board.py"), str(p), str(p.parent / "gen/board_x.h"), "--build"], capture_output=True, text=True)
                    self.assertEqual(r.returncode, 0, r.stderr)
                    self.assertEqual(board_build.check_sdkconfig(b, (p.parent / "gen/board_x_sdkconfig").read_text(encoding="utf-8")), [])


class Sources(unittest.TestCase):
    def test_every_callback_on_the_event_task_is_in_the_stack_budget(self):
        r = subprocess.run([sys.executable, str(ROOT / "firmware/tools/stack_budget.py"), "--config", str(KIT / "stack_budget.toml"), "--check-sources", str(KIT)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_every_link_a_chip_can_have_has_a_driver(self):
        names = {x for c in chips.load().values() for x in c["links"]}
        cmake = (KIT / "components/ew_node_idf/CMakeLists.txt").read_text(encoding="utf-8")
        for x in names:
            hw = board_build.hardware({"id": "t", "chip": next(k for k, c in chips.load().items() if x in c["links"]), "flash_mb": 4, "firmware": {"links": [x]}, "capability": []})
            variable = next(line.split("&")[1] for line in hw.splitlines() if "EW_LINK_ORDER" in line)
            source = KIT / "components/ew_node_idf" / (variable + ".c")
            self.assertIn("const ew_link %s = " % variable, source.read_text(encoding="utf-8"))
            self.assertIn(source.name, cmake)

    def test_the_wait_on_a_cable_is_compiled_for_the_chips_that_can_see_one(self):
        cmake = (KIT / "components/ew_node_idf/CMakeLists.txt").read_text(encoding="utf-8")
        listed = cmake.split('MATCHES "^esp32(')[1].split(")")[0].split("|")
        self.assertEqual({"esp32" + x for x in listed}, {k for k, c in chips.load().items() if "serial_jtag" in c["usb"]})


if __name__ == "__main__":
    unittest.main()
