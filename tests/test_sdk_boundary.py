"""SDK boundary: what goes to the generic edgeweave-sdk repository must not depend on the platform or on one device.

Part 1 (Python): SDK candidates: contract/, link/ (except ble_bridge.py, which stays in the platform), runtime/, scene/.
Platform modules: hub, cli, plugins, i18n, sim, workbench, vibe, boardai.
An import anywhere in a file counts (also inside a function), and so does a dynamic import by name.

Part 2 (firmware/ew_system, what is generic and what is one device's; the list is firmware/ew_system/BOUNDARY.toml, the split script reads it):
1. The list is exact: every file under firmware/ew_system is listed once (this file excepted), every listed path exists, every owner is a known one.
2. The guard: a file marked `sdk` carries no Metalio fact. Names (the product, the physical key set, the lock slider, the factory markers) are looked for everywhere in the file, comments included, because the
   comments go to the SDK repository with the code; panel geometry literals are looked for in the C code only (a comment may say what a number is, a constant may not be the number; a test may use any coordinate as data).
   Whatever differs between devices is the shell (ew_shell.h), and the SDK only reads it.
3. The Metalio side holds what it should: the shell data and the screens drawn at the factory key positions are in firmware/ew_system/metalio, and nothing outside that folder defines them.
"""
import ast
import re
import tomllib
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SDK_DIRS = ("contract", "link", "runtime", "scene")
PLATFORM = {"hub", "cli", "plugins", "i18n", "sim", "workbench", "vibe", "boardai"}
PLATFORM_ONLY_FILES = {"link/ble_bridge.py"}           # stays in the platform (it needs cli.hubfile)


def sdk_files():
    for d in SDK_DIRS:
        for p in sorted((ROOT / d).rglob("*.py")):
            rel = p.relative_to(ROOT).as_posix()
            if rel not in PLATFORM_ONLY_FILES:
                yield p, rel


def platform_imports(path):
    """[(line, module)] of every import of a platform module in the file."""
    tree = ast.parse(path.read_text(encoding="utf-8"), str(path))
    hits = []
    for node in ast.walk(tree):
        names = []
        if isinstance(node, ast.Import):
            names = [a.name for a in node.names]
        elif isinstance(node, ast.ImportFrom) and node.level == 0 and node.module:
            names = [node.module]
        elif (isinstance(node, ast.Call) and node.args and isinstance(node.args[0], ast.Constant) and isinstance(node.args[0].value, str)
              and (getattr(node.func, "attr", None) == "import_module" or getattr(node.func, "id", None) == "__import__")):
            names = [node.args[0].value]
        for n in names:
            if n.split(".")[0] in PLATFORM:
                hits.append((node.lineno, n))
    return hits


class SdkBoundary(unittest.TestCase):
    def test_sdk_folders_do_not_import_the_platform(self):
        bad = ["%s:%d imports %s" % (rel, line, mod) for p, rel in sdk_files() for line, mod in platform_imports(p)]
        self.assertEqual(bad, [], "SDK code must not import platform modules:\n" + "\n".join(bad))

    def test_the_check_sees_every_sdk_folder(self):
        seen = {rel.split("/")[0] for _, rel in sdk_files()}
        self.assertEqual(seen, set(SDK_DIRS))

    def test_the_check_catches_an_import(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            f = Path(d) / "x.py"
            f.write_text("def f():\n    import i18n\n    from hub.apphost import x\n    import importlib\n    importlib.import_module('plugins.loader')\n", encoding="utf-8")
            self.assertEqual([m for _, m in platform_imports(f)], ["i18n", "hub.apphost", "plugins.loader"])



# ---------------------------------------------------------------- firmware/ew_system: SDK files and the device side

BOUNDARY = ROOT / "firmware" / "ew_system" / "BOUNDARY.toml"
SYS = ROOT / "firmware" / "ew_system"
OWNERS = ("sdk", "metalio")
TEST_OWNERS = ("sdk", "metalio", "pending")

# Names: any of these in an sdk file (comments included) is a Metalio fact.
NAME_PATTERNS = (
    (r"(?i)metalio", "the product"),
    (r"EW_PKEY_(?!\*)", "a physical key of the board (the SDK has numbers 0..nkeys-1 and EW_KEYS_MAX)"),
    (r"EW_SLIDER_", "the lock slider of the board"),
    (r"原廠", "the vendor firmware"),
    (r"\[CZ", "a source tag of the vendor firmware"),
    (r"\[DEV\b", "a source tag of a measurement on one device"),
)
# Panel geometry used as layout: 480x800 is the panel, 416 and 668 are its slider, 900 is the y of its virtual keys. Looked for in code, with comments and string text removed.
GEOMETRY = re.compile(r"(?<![\w.])(480|800|416|668|900)(?![\w.])")


def load():
    return tomllib.loads(BOUNDARY.read_text(encoding="utf-8"))


def strip_c_comments(text):
    text = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def boundary_sdk_files(b):
    """(path, kind) of every sdk-marked file the guard reads; the guard test itself defines the patterns and is not read."""
    out = [(p, "c") for p, o in b["files"].items() if o == "sdk"]
    out += [(p, "py") for p, o in b["tests"].items() if o == "sdk" and p != "tests/test_sdk_boundary.py"]
    return sorted(out)


class BoundaryListIsExact(unittest.TestCase):
    def test_every_file_under_ew_system_is_listed_exactly_once(self):
        b = load()
        on_disk = sorted(str(p.relative_to(ROOT)) for p in SYS.rglob("*") if p.is_file() and p != BOUNDARY and "__pycache__" not in p.parts)
        listed = list(b["files"])
        self.assertEqual(len(listed), len(set(listed)), "an entry is repeated")
        self.assertEqual(sorted(listed), on_disk, "BOUNDARY.toml [files] and firmware/ew_system must list the same files")

    def test_every_owner_is_known_and_every_listed_path_exists(self):
        b = load()
        for section, owners in (("files", OWNERS), ("trees", ("metalio",)), ("docs", ("metalio",)), ("tests", TEST_OWNERS)):
            for path, owner in b[section].items():
                self.assertIn(owner, owners, "[%s] %s" % (section, path))
                self.assertTrue((ROOT / path).exists(), "[%s] %s does not exist" % (section, path))
        for path in list(b["files"]) + list(b["docs"]) + list(b["tests"]):
            self.assertTrue((ROOT / path).is_file(), path)
        for path in b["trees"]:
            self.assertTrue((ROOT / path).is_dir(), path)

    def test_no_path_is_listed_in_two_sections_or_under_a_listed_tree(self):
        b = load()
        every = [p for s in ("files", "docs", "tests") for p in b[s]]
        self.assertEqual(len(every), len(set(every)), "a path is in two sections")
        trees = [t.rstrip("/") + "/" for t in b["trees"]]
        for p in every:
            for t in trees:
                self.assertFalse(p.startswith(t), "%s is under the tree %s: list it once" % (p, t))

    def test_paths_are_exact(self):
        b = load()
        for section in ("files", "trees", "docs", "tests"):
            for path in b[section]:
                self.assertFalse(re.search(r"[*?\[\]]", path), "no globs in the list: %s" % path)
                self.assertFalse(path.startswith("/") or path.startswith("./") or ".." in path.split("/"), path)

    def test_the_metalio_folder_is_all_metalio_and_nothing_else_is_in_it(self):
        b = load()
        for path, owner in b["files"].items():
            self.assertEqual(owner == "metalio", path.startswith("firmware/ew_system/metalio/"), path)

    def test_the_trees_named_by_the_brief_are_metalio(self):
        b = load()
        for t in ("firmware/sysapps", "firmware/idf/metalio", "tests/sysapps"):
            self.assertEqual(b["trees"].get(t), "metalio", t)


class SdkFilesCarryNoMetalioFact(unittest.TestCase):
    def test_there_are_sdk_files_to_scan(self):
        files = boundary_sdk_files(load())
        self.assertGreater(len([p for p, k in files if k == "c"]), 25)

    def test_no_names(self):
        bad = []
        for path, _ in boundary_sdk_files(load()):
            text = (ROOT / path).read_text(encoding="utf-8")
            for pat, what in NAME_PATTERNS:
                for m in re.finditer(pat, text):
                    line = text.count("\n", 0, m.start()) + 1
                    bad.append("%s:%d  %s  (%s)" % (path, line, m.group(0), what))
        self.assertEqual(bad, [], "Metalio facts in sdk files: parameterize them through the shell (ew_shell.h) or move the file to the metalio side")

    def test_no_panel_geometry_as_layout(self):
        bad = []
        for path, kind in boundary_sdk_files(load()):
            if kind != "c":
                continue                                                          # a test may use any coordinate as test data; only the code that ships is checked for layout constants
            code = strip_c_comments((ROOT / path).read_text(encoding="utf-8"))
            code = re.sub(r'"(?:[^"\\\n]|\\.)*"', '""', code)                    # text on the screen is not layout
            for m in GEOMETRY.finditer(code):
                line = code.count("\n", 0, m.start()) + 1
                bad.append("%s:%d  %s" % (path, line, m.group(0)))
        self.assertEqual(bad, [], "panel geometry in sdk code: the screen size comes from the board declaration (node->cfg.board), the rest from the shell")

    def test_the_guard_catches_what_it_is_for(self):
        """A guard that never fires is no guard: each pattern fires on a sample, and a comment-only number does not trip the geometry check."""
        for sample in ("Metalio", "metalio_shell.h", "EW_PKEY_LEFT", "EW_SLIDER_X", "原廠 firmware", "[CZ] power_policy"):
            self.assertTrue(any(re.search(p, sample) for p, _ in NAME_PATTERNS), sample)
        self.assertIsNone(re.search(r"EW_PKEY_(?!\*)", "EW_PKEY_*"))
        self.assertTrue(GEOMETRY.search("int w = 480;"))
        self.assertTrue(GEOMETRY.search("y = 668 + 64"))
        self.assertIsNone(GEOMETRY.search("0x4800 4800 v480 480.5 EW_X800"))
        self.assertIsNone(GEOMETRY.search(strip_c_comments("/* the panel is 480 wide */ int x = 4;  // 800")))
        self.assertIsNone(GEOMETRY.search(re.sub(r'"[^"]*"', '""', 'puts("480x800");')))


class MetalioFactsLiveOnTheMetalioSide(unittest.TestCase):
    def test_the_key_set_and_the_slider_are_defined_only_in_the_metalio_folder(self):
        for p in sorted((ROOT / "firmware").rglob("*")):
            if not p.is_file() or p.suffix not in (".c", ".h", ".cpp", ".hpp") or "metalio" in p.parts:
                continue
            text = p.read_text(encoding="utf-8")
            self.assertIsNone(re.search(r"#\s*define\s+EW_SLIDER_|enum\s*\{[^}]*EW_PKEY_LEFT", text), "%s defines a Metalio constant outside firmware/ew_system/metalio" % p)

    def test_the_shell_gives_every_number_the_mechanisms_need(self):
        h = (SYS / "ew_shell.h").read_text(encoding="utf-8")
        for field in ("nkeys", "role_default", "role_vol_own", "home_pkey", "assistant_pkey", "soft_pkey", "soft_x", "rescue_pkey", "rescue_window_ms", "rescue_hold_ms",
                      "date", "time", "slider", "power", "title_default"):
            self.assertRegex(h, r"\b%s\b" % field)

    def test_the_board_layer_gives_the_shell_to_the_system_layer(self):
        self.assertIn("cfg.shell = &EW_METALIO_SHELL;", (ROOT / "firmware/idf/metalio/main/system_main.cpp").read_text(encoding="utf-8"))
        self.assertIn("s_plat.shell = cfg->shell;", (ROOT / "firmware/idf/common/ew_system_idf/ew_system_idf.c").read_text(encoding="utf-8"))

    def test_the_shared_idf_component_builds_only_the_sdk_files(self):
        cm = (ROOT / "firmware/idf/common/ew_system_idf/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertRegex(cm, r'file\(GLOB SYS_SRCS "\$\{SYS_DIR\}/\*\.c"\)')
        self.assertNotIn("metalio", re.sub(r"#[^\n]*", "", cm).lower())


if __name__ == "__main__":
    unittest.main()
