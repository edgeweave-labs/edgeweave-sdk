"""firmware/tools/gen_board.py: a board profile (a path, or an id found in a board pack) becomes the C header the node core compiles in. It needs no simulator or platform."""
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from tests.support import ROOT

GEN = ROOT / "firmware" / "tools" / "gen_board.py"

PROFILE = '''id = "unit-test-board"
name = "Unit test board"
chip = "esp32s3"

[[capability]]
id = "screen"
kind = "display.scene"
[capability.spec]
width = 64
height = 32
palette = ["black", "white"]
font_tiers = ["small", "medium"]
refresh = "slow"
sleepy = false
max_elements = 16
max_mask_bytes = 64
'''


def run(*args, env=None):
    e = dict(os.environ)
    e.update(env or {})
    e["PYTHONPATH"] = str(ROOT)
    return subprocess.run([sys.executable, str(GEN), *args], capture_output=True, text=True, env=e, cwd=str(ROOT))


class GenBoard(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.addCleanup(self.tmp.cleanup)

    def test_a_profile_path_becomes_a_header(self):
        prof = self.dir / "p.toml"
        prof.write_text(PROFILE, encoding="utf-8")
        out = self.dir / "board.h"
        r = run(str(prof), str(out), env={"EDGEWEAVE_BUILD": str(self.dir / "build")})
        self.assertEqual(r.returncode, 0, r.stderr)
        text = out.read_text(encoding="utf-8")
        self.assertIn("EDGEWEAVE_BOARD", text)
        self.assertIn('"unit-test-board"', text)
        self.assertIn("#define EDGEWEAVE_FB_BYTES %d" % (64 * 32), text)

    def test_a_board_pack_is_found_by_id(self):
        """A board pack is a directory with a board.toml; EDGEWEAVE_BOARD_DIRS lists such directories."""
        pack = self.dir / "pack"
        pack.mkdir()
        (pack / "board.toml").write_text(PROFILE, encoding="utf-8")
        out = self.dir / "board.h"
        r = run("unit-test-board", str(out), env={"EDGEWEAVE_BOARD_DIRS": str(pack), "EDGEWEAVE_BUILD": str(self.dir / "build")})
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn('"unit-test-board"', out.read_text(encoding="utf-8"))

    def test_an_unknown_board_is_refused(self):
        r = run("no-such-board", str(self.dir / "x.h"), env={"EDGEWEAVE_BUILD": str(self.dir / "build")})
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("not found", r.stderr)

    def test_a_pack_with_another_id_is_not_taken(self):
        pack = self.dir / "pack"
        pack.mkdir()
        (pack / "board.toml").write_text(PROFILE, encoding="utf-8")
        r = run("other-board", str(self.dir / "x.h"), env={"EDGEWEAVE_BOARD_DIRS": str(pack), "EDGEWEAVE_BUILD": str(self.dir / "build")})
        self.assertNotEqual(r.returncode, 0)


if __name__ == "__main__":
    unittest.main()
