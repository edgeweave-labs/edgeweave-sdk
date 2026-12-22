"""`weave-rt --syntax`: a Lua file is compiled and never run, so that an app can be checked where no device is at hand."""
import subprocess
import tempfile
import unittest
from pathlib import Path

from tests.support import ROOT, build


class SyntaxTests(unittest.TestCase):
    def setUp(self):
        build("build/weave-rt")
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        self.dir = Path(d.name)

    def check(self, **files):
        paths = []
        for name, text in files.items():
            paths.append(self.dir / (name + ".lua"))
            paths[-1].write_bytes(text)
        r = subprocess.run([str(ROOT / "build/weave-rt"), "--syntax", *map(str, paths)], capture_output=True, text=True, timeout=10)
        return r.returncode, r.stdout

    def test_a_good_file_passes_and_is_not_run(self):
        self.assertEqual(self.check(main=b"local weave = require 'weave'\nerror('this would be seen if it ran')\n"), (0, ""))

    def test_every_bad_file_is_named_with_its_line(self):
        rc, out = self.check(good=b"return 1\n", main=b"local x = 1\nif x then\n", other=b"x = = 1\n")
        self.assertEqual(rc, 1)
        self.assertEqual(len(out.splitlines()), 2, out)
        self.assertRegex(out, r"main\.lua:\d+: .*'end' expected")
        self.assertIn("other.lua:1:", out)

    def test_compiled_code_is_refused_as_in_the_runtime(self):
        self.assertEqual(self.check(main=b"\x1bLua")[0], 1)


if __name__ == "__main__":
    unittest.main()
