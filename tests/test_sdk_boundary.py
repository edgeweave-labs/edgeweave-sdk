"""SDK boundary: nothing in the SDK imports a downstream repository.

Downstream = the platform (hub, cli, plugins, i18n, sim, workbench, vibe, boardai), the board packs and the products. An import anywhere in a file counts
(also inside a function), and so does a dynamic import by name. The build rules are checked too: the SDK Makefile must not reach outside this repository.
"""
import ast
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SDK_DIRS = ("contract", "link", "runtime", "scene", "firmware", "tools", "tests")
PLATFORM = {"hub", "cli", "plugins", "i18n", "hostnode", "sim", "workbench", "vibe", "boardai"}


def sdk_files():
    for d in SDK_DIRS:
        for p in sorted((ROOT / d).rglob("*.py")):
            yield p, p.relative_to(ROOT).as_posix()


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

    def test_the_makefiles_stay_inside_the_repository(self):
        """No rule of the SDK's Makefile or mk/fw.mk names a downstream folder (../, the platform's hub/ cli/ sim/, a board's idf/)."""
        bad = []
        for rel in ("Makefile", "mk/fw.mk"):
            for n, line in enumerate((ROOT / rel).read_text(encoding="utf-8").splitlines(), 1):
                code = line.split("#", 1)[0]
                if re.search(r"(?<![\w.])\.\./|\b(hub|cli|sim|workbench|vibe|boardai)/|\bidf/(?!common)", code):
                    bad.append("%s:%d %s" % (rel, n, line.strip()))
        self.assertEqual(bad, [], "\n".join(bad))

    def test_the_sdk_carries_no_board_data(self):
        """Board profiles and board layers belong to board packs: this repository has no boards/ and no per-board ESP-IDF project."""
        self.assertFalse((ROOT / "boards").exists())
        idf = ROOT / "firmware" / "idf"
        self.assertEqual(sorted(p.name for p in idf.iterdir() if p.is_dir()), ["common", "kit"])       # kit: what every board's project shares, and an example without a board
        self.assertEqual([str(p.relative_to(ROOT)) for p in idf.rglob("*") if p.name in ("board.toml", "partitions.csv", "sdkconfig.defaults", "sdkconfig")], [])


if __name__ == "__main__":
    unittest.main()
