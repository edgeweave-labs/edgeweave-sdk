"""What an app cannot do to the runtime that runs it (runtime/rt_core.c, runtime/wcbor.c): an app is code somebody else wrote, and the runtime is the process of the Hub, or the firmware of a device.

Each test is an app that used to take the runtime down, or to get out of its limits; the runtime has to end the turn of the app with an error and go on."""
import subprocess
import tempfile
import unittest
from pathlib import Path

from contract import cbor
from tests.support import build

INIT = {"op": "init", "app": "t", "needs": {}, "settings": {}, "store": {}}
SCREEN = {"d": {"count": "one", "caps": [{"handle": 1, "node": "n", "id": "i", "kind": "display.scene", "spec": {}, "online": True, "data": [], "methods": {"show": ["scene"]}}]}}


def run(source, messages=(INIT,), args=(), timeout=20):
    """The app with these messages on its input; returns (exit status, what it logged, the errors the runtime reported). A status below zero is the signal that ended the runtime."""
    with tempfile.TemporaryDirectory(dir="/var/tmp", prefix="ew-rt-") as d:
        (Path(d) / "main.lua").write_text('local weave = require "weave"\n' + source, encoding="utf-8")
        data = "".join(cbor.dumps(m).hex() + "\n" for m in messages)
        p = subprocess.run([str(build("build/weave-rt")), str(Path(d) / "main.lua"), *args], input=data, capture_output=True, text=True, timeout=timeout)
    logs, errors = [], []
    for line in p.stdout.splitlines():
        m = cbor.loads(bytes.fromhex(line))
        text = lambda v: v.decode() if isinstance(v, bytes) else v
        if text(m.get("op")) == "log":
            logs.append(text(m["msg"]))
        elif text(m.get("op")) == "error":
            errors.append(text(m.get("msg")))
    return p.returncode, logs, errors


class TheLibrariesThatLoadOnFirstUse(unittest.TestCase):
    def test_an_app_cannot_call_their_loader_with_a_value_of_its_own(self):
        """The __index of the weave table is a C function that took its first argument for the table it belongs to: called with a number, the runtime read memory at the address the app chose."""
        rc, logs, errors = run("""
            local mt = getmetatable(weave)
            weave.log("metatable", type(mt))
            if type(mt) == "table" and mt.__index then
              weave.log("called", tostring(pcall(mt.__index, 0x414141414140, "zz")))
              weave.log("called", tostring(pcall(mt.__index, {layout = 5}, "layout")))
            end
            weave.log("a number has a metatable", tostring(getmetatable(5) ~= nil))
            weave.log("still loads", type(weave.ui), type(weave.layout))
        """)
        self.assertEqual((rc, errors), (0, []), logs)
        self.assertNotIn("metatable table", logs)                          # it is not handed out
        self.assertIn("a number has a metatable false", logs)
        self.assertEqual(logs[-1], "still loads table table")

    def test_the_app_cannot_replace_how_they_load(self):
        rc, logs, errors = run("""
            weave.log("set", tostring(pcall(setmetatable, weave, {__index = function() error("mine") end})))
            weave.log("still loads", type(weave.ui))
        """)
        self.assertEqual((rc, errors), (0, []), logs)
        self.assertTrue(logs[0].startswith("set false"), logs)
        self.assertEqual(logs[-1], "still loads table")


class AValueWithManyLevels(unittest.TestCase):
    def test_sending_it_from_any_depth_of_calls_is_an_answer_not_the_end(self):
        """The encoder kept two slots of the Lua stack per level and never asked for them: thirty levels, sent from a coroutine that had little stack left, wrote behind the stack."""
        rc, logs, errors = run("""
            local d = weave.need("d")
            local nested = {leaf = 1}
            for i = 1, 29 do nested = {k = nested} end
            local function rec(n) if n == 0 then d:show(nested) return 0 end return 1 + rec(n - 1) end
            for depth = 1, 120 do
              coroutine.wrap(function() rec(depth) end)()
            end
            weave.log("survived")
        """, messages=({**INIT, "needs": SCREEN},))
        self.assertEqual((rc, errors), (0, []), logs[-3:])
        self.assertEqual(logs[-1], "survived")


class TheLimitOfATurn(unittest.TestCase):
    def test_no_coroutine_runs_on_after_the_limit_was_hit_in_another(self):
        """After the limit every instruction is an error, so that an app which catches the error ends all the same. That was armed in the coroutine that hit the limit only:
        one coroutine took the hit and another went on for ever behind pcall."""
        rc, logs, errors = run("""
            local n = 0
            local function spin()
              n = n + 1
              if n % 20000 == 0 then weave.log("still running after the limit") end
              local x = 0
              for i = 1, 200 do x = x + i end
            end
            local function guard(f) return function() while true do pcall(f) end end end
            local other = coroutine.create(function() while true do end end)
            weave.log("the other one ended", tostring(coroutine.resume(other)))
            guard(guard(guard(guard(spin))))()
        """, args=("--instr-limit", "1000000"), timeout=30)
        self.assertEqual(rc, 0)
        self.assertNotIn("still running after the limit", logs)
        self.assertEqual(len(errors), 1, errors)                              # the turn ended with the limit's error


class WhatTheRuntimeCallsIsNotTheApps(unittest.TestCase):
    def test_an_app_that_takes_the_entry_points_away_does_not_end_the_runtime(self):
        """The runtime looked up weave._on_message, _tick and _timeout in the table the app holds, outside any protected call: an error in that lookup had nobody to catch it, and Lua ends the process then
        (on a device: the device restarts)."""
        rc, logs, errors = run("""
            weave._timeout = nil
            weave._tick = nil
            weave._on_message = nil
            pcall(setmetatable, weave, {__index = function(_, k) error("boom " .. tostring(k)) end})
            weave.log("ready")
        """, messages=(INIT, {"op": "data", "handle": 1, "name": "go", "value": 2}, {"op": "data", "handle": 1, "name": "go", "value": 3}))
        self.assertEqual(rc, 0, (logs, errors))
        self.assertIn("ready", logs)


if __name__ == "__main__":
    unittest.main()
