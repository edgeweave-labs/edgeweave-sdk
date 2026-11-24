"""SDK boundary: the folders that will become edgeweave-sdk must not import the platform.

SDK candidates: contract/, link/ (except ble_bridge.py, which stays in the platform), runtime/, scene/.
Platform modules: hub, cli, plugins, i18n, sim, workbench, vibe, boardai.
An import anywhere in a file counts (also inside a function), and so does a dynamic import by name.
"""
import ast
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


if __name__ == "__main__":
    unittest.main()
