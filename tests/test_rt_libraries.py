"""The built-in libraries are loaded on first use: every app has its own Lua state with a memory limit, so an app pays only for the parts it uses. Measured on weave-rt (the highest memory use of the state)."""
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

from contract import cbor
from tests.support import build
from tests.support_rt import run_lua

ROOT = Path(__file__).resolve().parent.parent
UI = 'local ui = weave.ui.new({ spec = { width = 480, height = 800 } }, {})\n'


def mem_peak(body):
    with tempfile.TemporaryDirectory(dir="/var/tmp", prefix="ew-rt-") as d:
        main = Path(d) / "main.lua"
        main.write_text('local weave = require "weave"\n' + body, encoding="utf-8")
        msgs = [{"op": "init", "app": "t", "needs": {}, "settings": {}, "store": {}}, {"op": "quit"}]
        p = subprocess.run([str(build("build/weave-rt")), str(main), "--virtual-clock", "--print-stats"], input="".join(cbor.dumps(m).hex() + "\n" for m in msgs),
                           capture_output=True, text=True, timeout=20)
    if "error" in "".join(repr(cbor.loads(bytes.fromhex(line)).get("op")) for line in p.stdout.splitlines()):
        raise AssertionError(p.stdout)
    return int(re.search(r"mem_peak=(\d+)", p.stderr).group(1))


class KeyboardIsLoadedOnFirstUse(unittest.TestCase):
    def test_an_app_that_draws_without_a_keyboard_does_not_pay_for_it(self):
        plain, keys = mem_peak(UI), mem_peak(UI + "local load = weave.ui.keyboard\n")
        size = int(re.search(r"rt_ui_keyboard_len = (\d+)", (ROOT / "build/rt_embed.c").read_text(encoding="utf-8")).group(1))
        self.assertGreater(size, 5_000)
        self.assertGreater(keys - plain, size)          # loaded, a function costs more memory than its bytecode takes in the image

    def test_a_field_that_does_not_exist_loads_nothing(self):
        plain, missing = mem_peak(UI), mem_peak(UI + "local a, b = ui.nothing, weave.ui.nothing\nassert(a == nil and b == nil)\n")
        self.assertLess(missing, plain + 1_000)

    def test_every_name_of_the_keyboard_part_works_as_the_first_one_used(self):
        for expr in ("weave.ui.keyboard", "ui.draw_keyboard", "ui.text_field", "weave.ui.KB_H", "weave.ui.KB_DOUBLE_S"):
            with self.subTest(expr):
                self.assertEqual(run_lua('local weave = require "weave"\n' + UI + "weave.log(type(%s))\nweave.log(tostring(weave.ui.KB_H))" % expr, wait=0.1),
                                 ["number" if "KB_" in expr else "function", "224"])

    def test_the_lazy_names_are_exactly_what_the_file_defines(self):
        lua = (ROOT / "runtime/lua/ui_keyboard.lua").read_text(encoding="utf-8")
        defined = set(re.findall(r"^(?:function )?U[.:](\w+)(?: =|\()", lua, re.M))
        core = (ROOT / "runtime/rt_core.c").read_text(encoding="utf-8")
        listed = set(re.findall(r'\{"(\w+)", CH_UI_KEYBOARD', core))
        self.assertEqual(listed, defined)


class CodeStaysInFlash(unittest.TestCase):
    def test_a_built_in_library_is_loaded_without_a_copy_of_its_code(self):
        r = subprocess.run([str(build("build/fw/lua-flash-test"))], capture_output=True, text=True, timeout=20)
        self.assertEqual((r.returncode, r.stdout.splitlines()[-1]), (0, "ok"), r.stdout + r.stderr)
        rows = {n: (int(a), int(b)) for n, a, b in (line.split() for line in r.stdout.splitlines()[:-1])}
        self.assertEqual(len(rows), 6)
        for name, (copied, in_place) in rows.items():
            size = int(re.search(r"rt_%s_len = (\d+)" % name, (ROOT / "build/rt_embed.c").read_text(encoding="utf-8")).group(1))
            self.assertGreater(copied - in_place, size // 2, name)          # more than half of a stripped chunk is code

    def test_the_runtime_loads_its_libraries_that_way(self):
        core = (ROOT / "runtime/rt_core.c").read_text(encoding="utf-8")
        self.assertEqual(re.findall(r'luaL_loadbufferx\(L, (?:bc|c->bc), [^"]*"=\?", ("\w")\)', core), ['"B"', '"B"'])


class DownstreamBuilds(unittest.TestCase):
    def test_a_changed_header_of_lua_makes_all_its_objects_again(self):
        """The state of Lua is one structure that every object shares. The rule for a downstream repository named only the .c file, so after a change of the header a build that was already there
        linked old objects to new ones, and the simulated device crashed at its first step."""
        with tempfile.TemporaryDirectory(dir="/var/tmp", prefix="ew-mk-") as d:
            mk = Path(d) / "Makefile"
            mk.write_text("PY = /usr/bin/python3\nBUILD = %s/build\nSDKDIR = %s\nall:\ninclude %s/mk/fw.mk\nall: $(SDK_LUA_OBJS)\n" % (d, ROOT, ROOT), encoding="utf-8")
            out = Path(d) / "build" / "lua"
            out.mkdir(parents=True)
            names = [c.stem for c in (ROOT / "deps/lua/src").glob("*.c")]
            for n in names:
                (out / (n + ".o")).write_text("")                             # newer than every source
            def to_make(*changed):
                r = subprocess.run(["make", "-n", "-f", str(mk), *changed, "all"], cwd=d, capture_output=True, text=True, timeout=60)
                self.assertEqual(r.returncode, 0, r.stderr)
                return {n for n in names if "/lua/%s.o" % n in r.stdout}
            self.assertEqual(to_make(), set())
            self.assertEqual(to_make("-W", str(ROOT / "deps/lua/src/lstate.h")), set(names))


if __name__ == "__main__":
    unittest.main()
