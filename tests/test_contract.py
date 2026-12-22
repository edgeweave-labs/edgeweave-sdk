import math
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from contract import cbor, gen, load, checker

# RFC 8949 附錄 A 的範例（子集範圍內的）。(值, hex)
RFC_VECTORS = [
    (0, "00"), (1, "01"), (10, "0a"), (23, "17"), (24, "1818"), (25, "1819"),
    (100, "1864"), (1000, "1903e8"), (1000000, "1a000f4240"),
    (1000000000000, "1b000000e8d4a51000"),
    (18446744073709551615, "1bffffffffffffffff"),
    (-1, "20"), (-10, "29"), (-100, "3863"), (-1000, "3903e7"),
    (-18446744073709551616, "3bffffffffffffffff"),
    (1.1, "fb3ff199999999999a"), (1.0e+300, "fb7e37e43c8800759c"), (-4.1, "fbc010666666666666"),
    (False, "f4"), (True, "f5"), (None, "f6"),
    (b"", "40"), (bytes([1, 2, 3, 4]), "4401020304"),
    ("", "60"), ("a", "6161"), ("IETF", "6449455446"), ('"\\', "62225c"),
    ("ü", "62c3bc"), ("水", "63e6b0b4"), ("\U00010151", "64f0908591"),
    ([], "80"), ([1, 2, 3], "83010203"), ([1, [2, 3], [4, 5]], "8301820203820405"),
    (list(range(1, 26)), "98190102030405060708090a0b0c0d0e0f101112131415161718181819"),
    ({}, "a0"), ({1: 2, 3: 4}, "a201020304"),
    ({"a": 1, "b": [2, 3]}, "a26161016162820203"),
    (["a", {"b": "c"}], "826161a161626163"),
    ({"a": "A", "b": "B", "c": "C", "d": "D", "e": "E"}, "a56161614161626142616361436164614461656145"),
]

# 只能解碼（我們不編 float16/32）
DECODE_ONLY = [
    (0.0, "f90000"), (1.0, "f93c00"), (1.5, "f93e00"), (65504.0, "f97bff"),
    (100000.0, "fa47c35000"), (3.4028234663852886e+38, "fa7f7fffff"),
    (5.960464477539063e-8, "f90001"), (-4.0, "f9c400"),
    (math.inf, "f97c00"), (-math.inf, "f9fc00"),
]


class CborTests(unittest.TestCase):
    def test_rfc_appendix_a_encode(self):
        for value, hexs in RFC_VECTORS:
            with self.subTest(hex=hexs):
                self.assertEqual(cbor.dumps(value).hex(), hexs)

    def test_rfc_appendix_a_decode(self):
        for value, hexs in RFC_VECTORS + DECODE_ONLY:
            with self.subTest(hex=hexs):
                got = cbor.loads(bytes.fromhex(hexs))
                self.assertEqual(got, value)
                self.assertIs(type(got), type(value))

    def test_nan_decodes(self):
        self.assertTrue(math.isnan(cbor.loads(bytes.fromhex("f97e00"))))

    def test_rejects_garbage(self):
        bad = ["", "18", "1a0001", "62c3", "62c328", "83010203ff", "9f01ff", "bf6161 01ff".replace(" ", ""),
               "c074323031332d30332d32315432303a30343a30305a",  # tag
               "f7", "f0", "01 02".replace(" ", ""), "a201020103", "a1 f6 01".replace(" ", ""),
               "5f4101ff"]
        for h in bad:
            with self.subTest(hex=h):
                with self.assertRaises(cbor.CborError):
                    cbor.loads(bytes.fromhex(h))

    def test_depth_limit(self):
        with self.assertRaises(cbor.CborError):
            cbor.loads(b"\x81" * 100 + b"\x00")
        deep = []
        for _ in range(100):
            deep = [deep]
        with self.assertRaises(cbor.CborError):
            cbor.dumps(deep)

    def test_huge_declared_length_does_not_allocate(self):
        with self.assertRaises(cbor.CborError):
            cbor.loads(bytes.fromhex("9bffffffffffffffff"))
        with self.assertRaises(cbor.CborError):
            cbor.loads(bytes.fromhex("5bffffffffffffffff"))

    def test_encode_rejects(self):
        for v in (1 << 64, -(1 << 64) - 1, {1.5: 1}, {True: 1}, object(), {(1,): 2}):
            with self.subTest(v=repr(v)):
                with self.assertRaises(cbor.CborError):
                    cbor.dumps(v)

    def test_bool_is_not_int(self):
        self.assertEqual(cbor.dumps(True), b"\xf5")
        self.assertEqual(cbor.dumps([True, 1]), b"\x82\xf5\x01")


class GenTests(unittest.TestCase):
    def test_generate_is_deterministic_and_complete(self):
        with tempfile.TemporaryDirectory(dir="/var/tmp") as d:
            a = Path(d) / "a"
            b = Path(d) / "b"
            names = gen.generate(a)
            gen.generate(b)
            self.assertEqual(names, ["api.md", "contract_defs.py", "weave_contract.h"])
            for n in names:
                self.assertEqual((a / n).read_bytes(), (b / n).read_bytes())
            self.assertIn("#define WEAVE_TOPIC_RPC_REQUEST 0x0002u", (a / "weave_contract.h").read_text())
            self.assertIn("WEAVE_ELEM_POLYLINE = 2", (a / "weave_contract.h").read_text())

    def test_api_md_covers_every_capability_and_method(self):
        c = load()
        with tempfile.TemporaryDirectory(dir="/var/tmp") as d:
            gen.generate(d)
            md = (Path(d) / "api.md").read_text(encoding="utf-8")
        for kind, cap in c["capabilities"].items():
            self.assertIn("`%s`" % kind, md)
            for m in cap["methods"]:
                self.assertIn("obj:%s(" % m, md)

    def test_verify_catches_unknown_type_and_permission(self):
        c = gen.load_source()
        c["types"]["Scene"]["background"] = "Nope"
        with self.assertRaises(SystemExit):
            gen.verify(c)
        c = gen.load_source()
        c["capabilities"]["audio.tone"]["permission"] = "root"
        with self.assertRaises(SystemExit):
            gen.verify(c)

    def test_topics_are_the_ones_in_design(self):
        t = load()["topics"]
        self.assertEqual((t["manifest"], t["rpc_request"], t["rpc_reply"], t["directory"], t["data_first"]),
                         (1, 2, 3, 4, 0x100))

    def test_method_arg_order_is_file_order(self):
        c = load()
        self.assertEqual(list(c["capabilities"]["raster.text"]["methods"]["render"]["args"]),
                         ["text", "px", "max_width"])


class CheckerTests(unittest.TestCase):
    def setUp(self):
        self.ck = checker()

    def test_a_value_of_the_wrong_kind_where_a_name_belongs_is_a_value_error(self):
        """What is checked comes from a device. A list or a map where a colour or the name of an enum belongs is not a key of a table: the lookup itself raised TypeError,
        which the one who catches ValueError (what the checker says it raises) does not catch."""
        enum = next(iter(self.ck.c["enums"]))
        for typ, bad in (("list<Color>", [["black"]]), ("list<Color>", [{"a": 1}]), ("Color", 5), (enum, ["x"]), (enum, {"a": 1})):
            with self.assertRaises(ValueError, msg=(typ, bad)):
                self.ck.check(typ, bad)

    def test_scene_ok_and_strictness(self):
        scene = {"background": "white", "elements": [
            {"kind": "rect", "x": 1, "y": 2, "w": 3, "h": 4, "color": "black", "filled": True}]}
        self.assertEqual(self.ck.check("Scene", scene), scene)
        bad = {"background": "white", "elements": [{"kind": "circle", "color": "black"}]}
        with self.assertRaises(ValueError):
            self.ck.check("Scene", bad)
        bad = {"background": "pink", "elements": []}
        with self.assertRaises(ValueError):
            self.ck.check("Scene", bad)
        extra = {"background": "white", "elements": [], "oops": 1}
        with self.assertRaises(ValueError):
            self.ck.check("Scene", extra)

    def test_float_accepts_int_but_not_bool(self):
        self.assertEqual(self.ck.check("float", 3), 3.0)
        self.assertIsInstance(self.ck.check("float", 3), float)
        with self.assertRaises(ValueError):
            self.ck.check("float", True)
        with self.assertRaises(ValueError):
            self.ck.check("int", True)

    def test_optional_fields_and_required(self):
        c = load()
        res = c["capabilities"]["display.scene"]["methods"]["show"]["result"]
        self.assertEqual(self.ck.fields(res, {"ok": True}), {"ok": True})
        with self.assertRaises(ValueError):
            self.ck.fields(res, {"error": "x"})

    def test_deploy_stop_takes_an_optional_list_of_devices(self):
        """hub.deploy.stop: nodes is optional (omitted: stop on every device, as before); it is a list of names, nothing else."""
        c = load()
        args = c["capabilities"]["hub.deploy"]["methods"]["stop"]["args"]
        self.assertEqual(self.ck.fields(args, {"app": "clock"}), {"app": "clock"})
        self.assertEqual(self.ck.fields(args, {"app": "clock", "nodes": ["a", "b"]}), {"app": "clock", "nodes": ["a", "b"]})
        for bad in ("a", [1], {"a": 1}):
            with self.assertRaises(ValueError, msg=repr(bad)):
                self.ck.fields(args, {"app": "clock", "nodes": bad})

    def test_the_simulated_fleet_and_draft_methods_exist_and_take_what_they_need(self):
        """One fleet of simulated devices and a trial copy for every app (platform docs/design/one-sim-fleet.md): methods of hub.devices and hub.deploy; new methods, no version change."""
        c = load()["capabilities"]
        dev, dep = c["hub.devices"]["methods"], c["hub.deploy"]["methods"]
        self.assertEqual(self.ck.fields(dev["sim_add"]["args"], {"board": "m"}), {"board": "m"})
        self.assertEqual(self.ck.fields(dev["sim_add"]["args"], {"board": "m", "name": "n"})["name"], "n")
        self.assertEqual(self.ck.fields(dev["sim_add"]["args"], {"owner": "app", "clone_of": "dev-1"}), {"owner": "app", "clone_of": "dev-1"})
        self.assertEqual(self.ck.fields(dev["sim_add"]["args"], {"owner": "app", "board": "m"})["owner"], "app")
        self.assertEqual(self.ck.fields(dev["sim_remove"]["args"], {"node": "n", "replace": True})["replace"], True)
        self.assertEqual(self.ck.fields(dep["draft_start"]["args"], {"app": "a"}), {"app": "a"})
        self.assertNotIn("draft_stop", dep, "a draft ends when its app's last copy is removed")
        self.assertEqual(self.ck.fields(dep["drafts"]["args"], {}), {})
        self.assertEqual(self.ck.fields(dep["draft_token"]["args"], {"app": "a", "revoke": True})["revoke"], True)
        for method, bad in (("sim_add", {"owner": 1}), ("sim_remove", {"node": 1}), ("sim_wake", {}), ("draft_start", {"app": "a", "nodes": ["x"]}), ("draft_token", {})):
            table = dev if method.startswith("sim_") else dep
            with self.assertRaises(ValueError, msg=method):
                self.ck.fields(table[method]["args"], bad)

    def test_system_colors_are_named_in_the_contract(self):
        """touch bar v2 的 13 個系統色；名字與色碼是和 app、板子約定好的值，改一個就要連動。"""
        want = {"key": "#2a2a2c", "nav": "#3a3a3c", "sub": "#9a9a9a",
                "run_bg": "#0b2350", "run_fg": "#7fb0ff", "ok_bg": "#0b3312", "ok_fg": "#5ee07a",
                "warn_bg": "#3a3000", "warn_fg": "#ffe14d", "err_bg": "#3d0808", "err_fg": "#ff6b6b",
                "danger_bg": "#2a0606", "danger_fg": "#ff4d4d"}
        colors = load()["colors"]
        for name, hexv in want.items():
            self.assertEqual(colors.get(name), hexv, name)
        old = {"white": "#ffffff", "black": "#000000", "red": "#d00000", "yellow": "#f0d000",
               "green": "#00a000", "blue": "#0050e0", "gray": "#808080"}
        for name, hexv in old.items():                          # 舊的七色不動
            self.assertEqual(colors.get(name), hexv, name)
        self.assertEqual(len(colors), len(want) + len(old))
        sc = {"background": "key", "elements": [
            {"kind": "rect", "x": 0, "y": 0, "w": 9, "h": 9, "color": "run_bg", "filled": True}]}
        self.assertEqual(self.ck.check("Scene", sc), sc)       # 色名是 Color 列舉的成員，場景過得了契約檢查

    def test_element_radius_is_an_optional_int(self):
        base = {"kind": "rect", "x": 0, "y": 0, "w": 9, "h": 9, "color": "black"}
        self.assertEqual(self.ck.check("Element", base), base)                     # 舊 scene 不帶 radius 照過
        self.assertEqual(self.ck.check("Element", dict(base, radius=4))["radius"], 4)
        for bad in ("4", True, 1.5):
            with self.assertRaises(ValueError, msg=repr(bad)):
                self.ck.check("Element", dict(base, radius=bad))


class ExtraFragmentsTests(unittest.TestCase):
    """The contract knows no plugin: the caller hands it fragments (contract.load(extra=...)) or registers a function that does (set_extras)."""
    FRAG = {"types": {}, "enums": {}, "capabilities": {"zz.demo": {"label": "Demo"}}}

    def test_extra_fragments_are_merged_into_a_copy_and_the_base_stays_untouched(self):
        import contract
        merged = contract.load(extra=[self.FRAG])
        self.assertIn("zz.demo", merged["capabilities"])
        self.assertNotIn("zz.demo", contract.base()["capabilities"])
        self.assertNotIn("zz.demo", contract.load()["capabilities"])              # an explicit `extra` is not cached
        self.assertEqual(contract.load(extra=[])["capabilities"].keys(), contract.base()["capabilities"].keys())

    def test_a_registered_function_supplies_the_fragments_once_and_reset_asks_again(self):
        import contract
        calls = []
        self.addCleanup(contract.set_extras, contract._extras)      # put the platform's own function back (and drop what was merged)
        contract.set_extras(lambda: calls.append(1) or [self.FRAG])
        self.assertIn("zz.demo", contract.load()["capabilities"])
        contract.load()
        self.assertEqual(len(calls), 1)
        contract.reset()
        contract.load()
        self.assertEqual(len(calls), 2)



class GeneratorAsAScript(unittest.TestCase):
    """`python3 contract/gen.py` is how every build starts. A file of contract/ must not hide a module of the standard library from it: contract/types.py did, and
    the build stopped on Python 3.12."""

    def test_files_of_the_folder_do_not_hide_the_standard_library(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            shutil.copytree(Path(gen.__file__).resolve().parent, root / "contract", ignore=shutil.ignore_patterns("__pycache__"))
            for name in ("types", "pprint", "tomllib", "pathlib", "re", "enum"):
                if not (root / "contract" / (name + ".py")).exists():
                    (root / "contract" / (name + ".py")).write_text("raise ImportError('contract/%s.py hides the standard library')\n" % name, encoding="utf-8")
            env = dict(os.environ, EDGEWEAVE_BUILD=str(root / "build"), PYTHONDONTWRITEBYTECODE="1")
            env.pop("PYTHONPATH", None)
            r = subprocess.run([sys.executable, str(root / "contract" / "gen.py")], env=env, cwd=tmp, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr[-800:])
            self.assertTrue((root / "build" / "gen" / "contract_defs.py").is_file())


if __name__ == "__main__":
    unittest.main()
