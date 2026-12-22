"""Capability gating (docs/design/capability-gating.md): the capabilities a board declares decide what its system layer compiles."""
import re
import subprocess
import sys
import tomllib
import unittest
from pathlib import Path

from tests.support import ROOT
from tests.support_capgate import GATED, check_gated, compile_system_layer, remove, temp_dir

FIXTURE = ROOT / "tests" / "fixtures" / "boards" / "test-epaper-mono.toml"
GEN = ROOT / "firmware" / "tools" / "gen_board.py"
EXTRA = {
    "sys.overlay": '\n[[capability]]\nid = "overlay"\nkind = "sys.overlay"\n',
    "sys.inspect": '\n[[capability]]\nid = "inspect"\nkind = "sys.inspect"\n',
    "sys.capture": '\n[[capability]]\nid = "capture"\nkind = "sys.capture"\n',
    "audio.mic": '\n[[capability]]\nid = "mic"\nkind = "audio.mic"\n',
    "audio.speaker": '\n[[capability]]\nid = "speaker"\nkind = "audio.speaker"\n',
    "camera.still": '\n[[capability]]\nid = "camera"\nkind = "camera.still"\n',
    "sys.debug": '\n[[capability]]\nid = "debug"\nkind = "sys.debug"\n',
    "sense.motion": '\n[[capability]]\nid = "motion"\nkind = "sense.motion"\n',
}


# the node declares this kind to the Hub (the switch and its log): what is gated is only what the system layer adds on the device (CAPGATE.toml says it too)
NODE_KINDS = {"sys.debug"}


def profile(tmp, kinds):
    p = Path(tmp) / ("board-%s.toml" % "-".join(sorted(k.split(".")[1] for k in kinds) or ["none"]))
    p.write_text(FIXTURE.read_text(encoding="utf-8") + "".join(EXTRA[k] for k in kinds), encoding="utf-8")
    return p


class Registry(unittest.TestCase):
    def test_every_file_exists_and_every_kind_is_local_in_the_contract(self):
        reg = tomllib.loads((ROOT / "firmware" / "ew_system" / "CAPGATE.toml").read_text(encoding="utf-8"))["capability"]
        contract = tomllib.loads((ROOT / "contract" / "capabilities.toml").read_text(encoding="utf-8"))["capability"]
        for kind, v in reg.items():
            self.assertEqual(bool(contract[kind].get("local")), kind not in NODE_KINDS, kind)
            for f in v["sources"]:
                self.assertTrue((ROOT / "firmware" / "ew_system" / f).is_file(), f)

    def test_the_test_knows_every_gated_symbol_set(self):
        reg = tomllib.loads((ROOT / "firmware" / "ew_system" / "CAPGATE.toml").read_text(encoding="utf-8"))["capability"]
        self.assertEqual(set(reg), set(GATED))


class ContractShape(unittest.TestCase):
    """The contract of the capabilities that are gated (docs/capability-contract.md): permission class, local, methods and data points of the overlay family."""

    @classmethod
    def setUpClass(cls):
        sys.path.insert(0, str(ROOT))
        import contract
        cls.c = contract.load()

    def test_the_new_permission_classes_exist_and_the_overlay_kinds_use_them(self):
        self.assertIn("overlay", self.c["permissions"])
        self.assertIn("mic", self.c["permissions"])
        self.assertIn("speaker", self.c["permissions"])
        self.assertIn("camera", self.c["permissions"])
        own = {"audio.mic": "mic", "audio.speaker": "speaker", "camera.still": "camera", "sense.motion": "read", "sys.debug": "control"}      # reading a measurement asks for nothing; the rest are the overlay family
        for kind in GATED:
            self.assertEqual(self.c["capabilities"][kind]["permission"], own.get(kind, "overlay"), kind)
            self.assertEqual(bool(self.c["capabilities"][kind]["local"]), kind not in NODE_KINDS, kind)

    def test_the_methods_and_data_points_are_the_ones_the_spec_names(self):
        caps = self.c["capabilities"]
        self.assertEqual(sorted(caps["sys.overlay"]["methods"]), ["close", "open", "show"])
        self.assertEqual(sorted(caps["sys.overlay"]["data"]), ["closed", "key", "touch"])
        self.assertEqual(list(caps["sys.inspect"]["methods"]), ["at"])
        self.assertEqual(sorted(caps["sys.capture"]["methods"]), ["discard", "screen"])
        self.assertIn("page", caps["sys.app"]["methods"])
        self.assertIn("launch", caps["sys.app"]["methods"]["get"]["result"])
        self.assertEqual(set(caps["sys.capture"]["methods"]["screen"]["result"]), {"ok", "error", "w", "h", "blob"})        # the bytes are a blob, never in the result
        self.assertEqual(sorted(caps["audio.mic"]["methods"]), ["cancel", "discard", "read", "start", "stop"])       # read: lite streaming (no on-device blob store); ew_system ignores it
        self.assertEqual(sorted(caps["audio.mic"]["data"]), ["ended", "level"])
        self.assertEqual(sorted(caps["audio.speaker"]["methods"]), ["chunk", "play", "set_volume", "stop"])   # chunk: lite streaming down; ew_system ignores it
        self.assertEqual(sorted(caps["audio.speaker"]["data"]), ["ended"])
        self.assertEqual(caps["audio.speaker"]["methods"]["play"]["args"]["blob"], "Blob?")            # streaming nodes accept volume-only play (no blob to hand); on-device still requires the handle
        self.assertEqual(sorted(caps["camera.still"]["methods"]), ["cancel", "discard", "get", "take"])
        self.assertEqual(list(caps["camera.still"]["data"]), ["done"])
        self.assertIn("blob", caps["camera.still"]["methods"]["get"]["result"])       # the picture is a blob, never in the result
        for kind in ("audio.mic", "camera.still", "sys.capture"):                     # every kind that hands out a blob takes it back, in the same words
            self.assertEqual(caps[kind]["methods"]["discard"]["args"], {"blob": "Blob"}, kind)
            self.assertEqual(caps[kind]["methods"]["discard"]["result"], {"ok": "bool", "error": "text?"}, kind)
        self.assertEqual(sorted(caps["hub.blob"]["methods"]), ["abort", "begin", "chunk", "commit"])
        self.assertEqual(list(caps["sense.motion"]["methods"]), ["read"])
        self.assertEqual(set(caps["sense.motion"]["methods"]["read"]["result"]), {"ok", "error", "x", "y", "z"})     # acceleration in milli-g, one reading per call; nothing is streamed
        self.assertIn("notice", caps["sys.overlay"]["methods"]["close"]["args"])

    def test_the_assistant_names_do_not_move_the_contract_version(self):
        # all new names and optional fields of the assistant; nothing a device sends to the Hub. The rises since are the optional woke.fail_log (version 3) and the optional step and raw of its entries with the
        # window counts of the power record (version 4), which a device does send; and Manifest.sdk_version (version 5, 2026-12-20), which a device also sends.
        self.assertEqual(self.c["version"], 5)
        self.assertIn("fail_log", self.c["types"]["Wake"])
        self.assertIn("step", self.c["types"]["FailEntry"])


class Generator(unittest.TestCase):
    def setUp(self):
        self.tmp = temp_dir()
        self.addCleanup(remove, self.tmp)

    def run_gen(self, kinds):
        prof = profile(self.tmp, kinds)
        out = Path(self.tmp) / "gen" / "board_t.h"
        r = subprocess.run([sys.executable, str(GEN), str(prof), str(out)], capture_output=True, text=True, cwd=str(ROOT), env={"PYTHONPATH": str(ROOT), "EDGEWEAVE_BUILD": self.tmp, "PATH": "/usr/bin"})
        self.assertEqual(r.returncode, 0, r.stderr)
        return out

    def test_a_declared_capability_becomes_a_macro_and_an_undeclared_one_does_not(self):
        out = self.run_gen(["sys.overlay"])
        caps = out.with_name("board_t_caps.h").read_text(encoding="utf-8")
        self.assertIn("#define EW_CAP_SYS_OVERLAY 1", caps)
        self.assertIn("#define EW_CAP_DISPLAY_SCENE 1", caps)
        self.assertNotIn("EW_CAP_SYS_INSPECT", caps)
        self.assertNotIn("EW_CAP_SYS_CAPTURE", caps)

    def test_a_system_kind_is_declared_but_never_announced_to_the_hub(self):
        header = self.run_gen(["sys.overlay", "sys.capture"]).read_text(encoding="utf-8")
        self.assertNotIn("sys.overlay", header)
        self.assertNotIn("sys.capture", header)

    def test_the_source_list_follows_the_declarations(self):
        none = self.run_gen([]).with_name("board_t_syssrc.mk").read_text(encoding="utf-8")
        some = self.run_gen(["sys.inspect"]).with_name("board_t_syssrc.mk").read_text(encoding="utf-8")
        names = lambda mk: {Path(p).name for p in re.search(r"= (.*)$", mk, re.M).group(1).split()}
        self.assertNotIn("overlay.c", names(none))
        self.assertNotIn("inspect.c", names(none))
        self.assertIn("inspect.c", names(some))
        self.assertNotIn("overlay.c", names(some))
        self.assertIn("apphost.c", names(none))                    # a file that is not gated is always there
        cmake = self.run_gen(["sys.inspect"]).with_name("board_t_syssrc.cmake").read_text(encoding="utf-8")
        self.assertIn("inspect.c", cmake)
        self.assertNotIn("overlay.c", cmake)

    def test_a_kind_the_registry_does_not_know_and_the_firmware_cannot_do_is_still_refused(self):
        p = Path(self.tmp) / "bad.toml"
        p.write_text(FIXTURE.read_text(encoding="utf-8") + '\n[[capability]]\nid = "t"\nkind = "raster.text"\n', encoding="utf-8")
        r = subprocess.run([sys.executable, str(GEN), str(p), str(Path(self.tmp) / "o.h")], capture_output=True, text=True, cwd=str(ROOT), env={"PYTHONPATH": str(ROOT), "EDGEWEAVE_BUILD": self.tmp, "PATH": "/usr/bin"})
        self.assertNotEqual(r.returncode, 0)


class SymbolsFollowTheDeclarations(unittest.TestCase):
    """Compile the system layer for a board that declares them all and for one that declares none, and compare what is in the objects (nm, strings)."""

    @classmethod
    def setUpClass(cls):
        cls.dirs = []
        cls.all = cls.build(list(EXTRA))
        cls.none = cls.build([])
        cls.one = cls.build(["sys.inspect"])

    @classmethod
    def build(cls, kinds):
        d = temp_dir()
        cls.dirs.append(d)
        return compile_system_layer(profile(d, kinds), d)

    @classmethod
    def tearDownClass(cls):
        for d in cls.dirs:
            remove(d)

    def test_a_board_that_declares_all_of_them_has_all_of_them(self):
        check_gated(self, self.all, set(EXTRA))

    def test_a_board_that_declares_none_has_none_of_their_symbols_or_words(self):
        check_gated(self, self.none, set())

    def test_one_declaration_brings_exactly_that_capability(self):
        check_gated(self, self.one, {"sys.inspect"})

    def test_the_board_without_them_is_smaller(self):
        self.assertLess(len(self.none.sources), len(self.all.sources))


if __name__ == "__main__":
    unittest.main()
