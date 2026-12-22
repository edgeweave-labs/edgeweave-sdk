"""What an app has given the scheduler stays there (runtime/lua/weave.lua, runtime/rt_core.c; the promise is in docs/design/app-turn-limits.md): with no memory left for the scheduler itself, when a built-in module
could not be loaded to the end, when a callback fails, on a clock that starts again at zero, and with a message that is larger than the way out."""
import json
import subprocess
import tempfile
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from contract import cbor
from tests.support import build

INIT = {"op": "init", "app": "t", "needs": {}, "settings": {}, "metrics": {}}
LINE_MAX = 64 * 1024 * 1024                              # what the reader of the Hub takes (hub/apphost.py in the platform repository)


def run(src, args=("--virtual-clock",), advance=3, then=(), **init):
    with tempfile.TemporaryDirectory(dir="/var/tmp", prefix="ew-sched-") as d:
        (Path(d) / "main.lua").write_text('local weave = require "weave"\n' + src)
        lines = [{**INIT, **init}] + list(then) + [{"op": "advance", "seconds": 1}] * advance
        p = subprocess.run([str(build("build/weave-rt")), str(Path(d) / "main.lua"), *args], input="".join(cbor.dumps(m).hex() + "\n" for m in lines), capture_output=True, text=True, timeout=110)
    if p.returncode != 0:
        raise AssertionError((p.returncode, p.stderr))
    out = p.stdout.splitlines()
    small = [cbor.loads(bytes.fromhex(x)) for x in out if len(x) < 100000]
    text = [(m["op"].decode(), m.get("msg", b"").decode()) for m in small]
    return [t for op, t in text if op == "log"], [t for op, t in text if op == "error"], max(map(len, out), default=0)


def driver(what):
    r = subprocess.run([str(build("build/fw/rt-scheduler-test")), what], capture_output=True, text=True, timeout=110)
    if r.returncode != 0:
        raise AssertionError((r.returncode, r.stderr))
    return json.loads(r.stdout)


class WithNoMemoryLeft(unittest.TestCase):
    def test_every_allocation_of_the_scheduler_may_be_refused(self):
        r = driver("full")
        self.assertGreater(r["places"], 300, r)
        self.assertGreater(r["errors"], 1000, r)                         # they were refused, and said so
        self.assertEqual((r["bad"], r["lost"]), (0, ""), r)

    def test_an_app_that_fills_its_memory_and_sleeps_goes_on(self):
        """The finding: after the yield of weave.sleep the scheduler asked for 34 bytes, for the word "suspended"."""
        src = """
            local hold, n = {}, 0
            local function fill() while true do n = n + 1 hold[n] = {} end end
            weave.every(1, function() if n > 0 and hold == nil then weave.log("timer") end end)
            pcall(fill)
            weave.sleep(1)
            hold = nil
            weave.log("went on")
        """
        with ThreadPoolExecutor(4) as pool:
            got = list(pool.map(lambda k: run(src, ("--virtual-clock", "--mem-limit", str(1_000_000 + 8 * k)))[0], range(40)))
        self.assertEqual([k for k, logs in enumerate(got) if logs[:1] != ["went on"] or "timer" not in logs], [])


    def test_what_the_scheduler_makes_for_the_app_is_not_made_from_its_own_room(self):
        """Entries for events stay there until they run: with thousands of them the room of the scheduler would be the app's, and full as well."""
        need = {"d": {"count": "one", "caps": [{"handle": 1, "node": "m", "id": "j", "kind": "screen", "spec": {}, "methods": {}, "data": ["go"]}]}}
        logs, errors, _ = run("""
            local d, hold = weave.need("d"), {}
            for _ = 1, 3000 do d:on("go", function() end) end
            pcall(function() while true do hold[#hold + 1] = {} end end)
            pcall(function() while true do local more = {hold} hold = more end end)
            weave.sleep(1)
            hold = nil
            weave.log("went on")
        """, ("--virtual-clock", "--mem-limit", "1500000"), then=[{"op": "data", "handle": 1, "name": "go", "value": 1}] * 3, needs=need)
        self.assertEqual(logs, ["went on"], errors[:3])
        self.assertGreaterEqual(len(errors), 3)                          # each of the events could not be told to everybody, and that is said


class ABuiltInModuleThatWasCutOff(unittest.TestCase):
    """nav, layout, its page layouts, forecast, ui and its keyboard are loaded at the first use, in the turn of whoever uses them: the limit, the HOME key or a full memory can end that in the middle."""

    USES = ("weave.nav.pager", "weave.layout.photo_full", "weave.layout.photo_overlay", "weave.forecast.signature", "weave.ui.stamp_text", "weave.ui.text_field")

    def test_by_the_limit(self):
        def one(case):
            use, room = case
            logs, errors, _ = run("""
                local round = 0
                weave.every(1, function()
                  round = round + 1
                  if round == 1 then for _ = 1, %d do end end
                  weave.log(type(%s))
                end)
            """ % (100_000 - room, use), ("--virtual-clock", "--instr-limit", "100000"))
            return use, room, logs, errors
        cases = [(u, room) for u in self.USES for room in (*range(150, 1500, 75), *range(1500, 24000, 1500))]
        with ThreadPoolExecutor(4) as pool:
            got = list(pool.map(one, cases))
        for use in self.USES:
            self.assertGreater(len([1 for u, _, _, errors in got if u == use and errors]), 1, use)            # some were cut in the middle
        self.assertEqual([(u, room, logs) for u, room, logs, _ in got if logs[-2:] != ["function"] * 2], [])

    def test_by_a_full_memory(self):
        def one(case):
            use, room = case
            return use, room, *run("""
                local hold = {}
                pcall(function() while true do hold[#hold + 1] = ("x"):rep(500) .. #hold end end)
                for _ = 1, %d do hold[#hold] = nil end
                local whole = pcall(function() return %s end)
                hold = nil
                weave.log(whole and "whole" or "cut")
                weave.log(type(%s))
            """ % (room, use, use), ("--virtual-clock", "--mem-limit", "700000"), 0)[:2]
        cases = [(u, room) for u in self.USES for room in range(2, 90, 4)]
        with ThreadPoolExecutor(4) as pool:
            got = list(pool.map(one, cases))
        for use in self.USES:
            self.assertGreater(len([1 for u, _, logs, _ in got if u == use and logs[0] == "cut"]), 0, use)
        self.assertEqual([x for x in got if x[2][1:] != ["function"] or x[3]], [])


class ACallbackThatFails(unittest.TestCase):
    HOLD = "local g <close> = setmetatable({}, {__close = function() weave.log('closed ' .. %r) end}) "

    def test_its_close_variables_run_in_every_kind_of_callback(self):
        logs, errors, _ = run("weave.every(1, function() %s error('x') end)\nweave.defer(function() %s error('x') end)\nweave.on_settings(function() %s error('x') end)\n%s error('x')"
                              % tuple(self.HOLD % k for k in ("every", "defer", "settings", "main")), advance=1)
        self.assertEqual(sorted(logs), ["closed defer", "closed every", "closed main"])
        self.assertEqual(len(errors), 3)

    def test_a_lock_held_that_way_is_free_in_the_next_round(self):
        logs, errors, _ = run("""
            local busy, round = false, 0
            weave.every(1, function()
              round = round + 1
              if busy then weave.log("still busy") return end
              busy = true
              local g <close> = setmetatable({}, {__close = function() busy = false end})
              weave.sleep(0.1)
              if round == 2 then error("round 2") end
              weave.log("round " .. round)
            end)
        """, advance=5)
        self.assertEqual((logs, len(errors)), (["round 1", "round 3", "round 4"], 1), errors)

    def test_an_error_while_it_closes_is_said_and_takes_nothing_with_it(self):
        logs, errors, _ = run("""
            weave.every(1, function() local g <close> = setmetatable({}, {__close = function() error("in the end") end}) error("first") end)
            weave.every(1, function() local g <close> = setmetatable({}, {__close = function() while true do end end}) error("first") end)
            weave.every(1, function() weave.log("other") end)
        """, ("--virtual-clock", "--instr-limit", "100000"))
        self.assertEqual(logs, ["other"] * 3, errors)
        self.assertEqual((len(errors), len([e for e in errors if "in the end" in e]), len([e for e in errors if "指令太多" in e])), (6, 3, 3), errors)

    def test_a_coroutine_that_yields_what_is_not_the_runtimes_is_closed_as_well(self):
        logs, errors, _ = run("weave.every(1, function() %s coroutine.yield(1) end)" % (self.HOLD % "it"), advance=2)
        self.assertEqual((logs, len(errors)), (["closed it"] * 2, 2), errors)


class TheClockOfADevice(unittest.TestCase):
    def test_nothing_stops_when_it_starts_again_at_zero(self):
        r = driver("wrap")
        self.assertEqual(r["lost"], "", r)
        self.assertEqual(r["passed"], 10.0, r)


class TheLargestMessage(unittest.TestCase):
    """The Hub reads lines of at most 64 MB. A longer one ended its reader without a word, and the app was deaf and mute from then on and still on the list of those that run."""

    def test_what_the_reader_cannot_take_is_an_error_of_the_app(self):
        logs, errors, longest = run("""
            local part, t = ("x"):rep(1000000), {}
            for i = 1, 40 do
              t[i] = part
              if i == 33 or i == 34 or i == 40 then
                local ok, err = pcall(weave.store.set, "a", t)
                weave.log(i .. " " .. (ok and "ok" or err))
              end
            end
        """, ("--virtual-clock", "--budget", "30"), advance=0)
        self.assertEqual((len(logs), logs[0], errors), (3, "33 ok", []), logs)           # 33 MB of CBOR are 66 million digits; 64 MB are 67.1 million
        self.assertIn("太大", logs[1])
        self.assertIn("太大", logs[2])
        self.assertLessEqual(longest, LINE_MAX)
        self.assertGreater(longest, 0.97 * LINE_MAX)


if __name__ == "__main__":
    unittest.main()
