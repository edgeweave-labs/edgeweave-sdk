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

    def compiles(self, ncaps):
        """The header of a board with a screen and this many capabilities in all, in a C file of its own; returns the compiler's result."""
        buttons = "".join('\n[[capability]]\nid = "key%d"\nkind = "input.button"\n[capability.spec]\nlabel = "K%d"\n' % (k, k) for k in range(ncaps - 1))
        prof = self.dir / "caps.toml"
        prof.write_text(PROFILE + buttons, encoding="utf-8")
        out = self.dir / "board_caps.h"
        build = self.dir / "build"
        self.assertEqual(run(str(prof), str(out), env={"EDGEWEAVE_BUILD": str(build)}).returncode, 0)
        gen = subprocess.run([sys.executable, str(ROOT / "contract" / "gen.py")], capture_output=True, text=True, cwd=str(ROOT),
                             env={**os.environ, "PYTHONPATH": str(ROOT), "EDGEWEAVE_BUILD": str(build)})
        self.assertEqual(gen.returncode, 0, gen.stderr)
        src = self.dir / "one.c"
        src.write_text('#include "board_caps.h"\nconst node_board *the_board(void) { return &EDGEWEAVE_BOARD; }\n', encoding="utf-8")
        inc = ["-I" + str(x) for x in (self.dir, build / "gen", ROOT / "firmware/node_core", ROOT / "scene", ROOT / "deps/borrowlink/include", ROOT / "deps/borrowlink/adapters/common")]
        return subprocess.run(["cc", "-std=c11", "-fsyntax-only", *inc, str(src)], capture_output=True, text=True)

    def test_more_capabilities_than_the_node_core_holds_do_not_compile(self):
        """node_init refuses such a board, on the device: it logged one line and slept for an hour, every time. The number is the node core's (NODE_MAX_CAPS, which a product may set),
        so the header itself says it where that number is known: when it is compiled."""
        self.assertEqual(self.compiles(32).returncode, 0)
        r = self.compiles(33)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("edgeweave_board_announces_no_more_than_NODE_MAX_CAPS", r.stderr)

    def test_the_board_carries_the_sdk_version_it_was_generated_from(self):
        # node_board 的 sdk_version：gen_board 當場讀 SDK git 短雜湊（讀不到 "unknown"），manifest 再原樣送出
        import subprocess as sp
        prof = self.dir / "p.toml"
        prof.write_text(PROFILE, encoding="utf-8")
        out = self.dir / "board.h"
        r = run(str(prof), str(out), env={"EDGEWEAVE_BUILD": str(self.dir / "build")})
        self.assertEqual(r.returncode, 0, r.stderr)
        text = out.read_text(encoding="utf-8")
        g = sp.run(["git", "-C", str(ROOT), "rev-parse", "--short=12", "HEAD"], capture_output=True, text=True)
        want = g.stdout.strip() if g.returncode == 0 and g.stdout.strip() else "unknown"
        self.assertIn('"%s"' % want, text)                       # EDGEWEAVE_BOARD 的倒數第二個值
        self.assertRegex(text, r'"%s",\s*\n\s*[01]\s*\n\};' % ("[0-9a-f]{12}" if want != "unknown" else "unknown"))

    def test_the_room_of_the_system_is_added_to_what_the_node_renders_and_not_to_what_apps_are_told(self):
        prof = self.dir / "p.toml"
        prof.write_text(PROFILE.replace('kind = "display.scene"\n', 'kind = "display.scene"\nsystem_elements = 6\n'), encoding="utf-8")
        out = self.dir / "board.h"
        r = run(str(prof), str(out), env={"EDGEWEAVE_BUILD": str(self.dir / "build")})
        self.assertEqual(r.returncode, 0, r.stderr)
        text = out.read_text(encoding="utf-8")
        self.assertIn("{64, 32, EDGEWEAVE_PALETTE, 2, EDGEWEAVE_TIERS, 2, 22, 64, 0}", text)         # the node: 16 + 6
        from contract import cbor
        blob = text.split("CAP0_SPEC[] = {")[1].split("}")[0]
        spec = cbor.loads(bytes(int(x, 16) for x in blob.split(",")))
        self.assertEqual(spec["max_elements"], 16)                                                    # the spec that apps and the Hub read: unchanged
        self.assertNotIn("system_elements", spec)

    def test_a_profile_without_system_elements_is_what_it_was(self):
        prof = self.dir / "p.toml"
        prof.write_text(PROFILE, encoding="utf-8")
        out = self.dir / "board.h"
        run(str(prof), str(out), env={"EDGEWEAVE_BUILD": str(self.dir / "build")})
        self.assertIn("{64, 32, EDGEWEAVE_PALETTE, 2, EDGEWEAVE_TIERS, 2, 16, 64, 0}", out.read_text(encoding="utf-8"))

    def test_system_elements_belong_to_the_screen_only(self):
        from contract import boardprofile
        import tomllib
        data = tomllib.loads(PROFILE + '\n[[capability]]\nid = "t"\nkind = "sense.temperature"\nsystem_elements = 4\n')
        problems = boardprofile.validate(data)
        self.assertIn("system_elements_only_for_screen", [p["code"] for p in problems])

    def test_also_declare_adds_a_kind_of_the_system_layer_to_the_macros_and_the_sources_and_nothing_else(self):
        prof = self.dir / "p.toml"
        prof.write_text(PROFILE, encoding="utf-8")
        out = self.dir / "gen" / "board_s.h"
        plain = self.dir / "gen" / "board_p.h"
        env = {"EDGEWEAVE_BUILD": str(self.dir / "build")}
        self.assertEqual(run(str(prof), str(plain), env=env).returncode, 0)
        r = run(str(prof), str(out), "--also-declare", "audio.mic", env=env)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(plain.read_text(encoding="utf-8"), out.read_text(encoding="utf-8"))          # the board header (what the Hub is told) is the same
        self.assertNotIn("EW_CAP_AUDIO_MIC", (self.dir / "gen" / "board_p_caps.h").read_text(encoding="utf-8"))
        self.assertIn("#define EW_CAP_AUDIO_MIC 1", (self.dir / "gen" / "board_s_caps.h").read_text(encoding="utf-8"))
        self.assertIn("audio_mic.c", (self.dir / "gen" / "board_s_syssrc.mk").read_text(encoding="utf-8"))
        self.assertNotIn("audio_mic.c", (self.dir / "gen" / "board_p_syssrc.mk").read_text(encoding="utf-8"))
        bad = run(str(prof), str(out), "--also-declare", "display.scene", env=env)
        self.assertNotEqual(bad.returncode, 0)                                                        # only kinds of the system layer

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
