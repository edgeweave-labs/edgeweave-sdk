"""What an app cannot do to the runtime that runs it (runtime/rt_core.c, runtime/wcbor.c): an app is code somebody else wrote, and the runtime is the process of the Hub, or the firmware of a device.

Each test is an app that used to take the runtime down, or to get out of its limits; the runtime has to end the turn of the app with an error and go on."""
import subprocess
import tempfile
import time
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from contract import cbor
from tests.support import build

INIT = {"op": "init", "app": "t", "needs": {}, "settings": {}, "store": {}}
SCREEN = {"d": {"count": "one", "caps": [{"handle": 1, "node": "n", "id": "i", "kind": "display.scene", "spec": {}, "online": True, "data": ["tick"], "methods": {"show": ["scene"]}}]}}


def run(source, messages=(INIT,), args=(), timeout=20):
    """The app with these messages on its input; returns (exit status, what it logged, the errors the runtime reported). A status below zero is the signal that ended the runtime."""
    with tempfile.TemporaryDirectory(dir="/var/tmp", prefix="ew-rt-") as d:
        (Path(d) / "main.lua").write_text('local weave = require "weave"\n' + source, encoding="utf-8")
        data = "".join((m if isinstance(m, str) else (m if isinstance(m, bytes) else cbor.dumps(m)).hex()) + "\n" for m in messages)          # text is a line as it is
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


class EveryPlaceTheAppsCodeRuns(unittest.TestCase):
    """One meter counts the work of an app wherever its code runs, and one decision ends it everywhere (the table in runtime/rt_core.c). Each app here does its work, for ever, in another of those places.
    The first group ends by the limit, the second is ended by the HOME key (rt_request_abort) with no limit at all."""

    SPIN = "while true do end"
    CLOSER = "local x <close> = setmetatable({}, {__close = function() while true do end end}) "
    PLACES = {
        "the main program": SPIN,
        "a coroutine": "coroutine.wrap(function() while true do end end)()",
        "behind pcall": "while true do pcall(function() while true do end end) end",
        "the handler of xpcall": "xpcall(function() while true do end end, function() while true do end end)",
        "the handler of xpcall, for an error of the app": "xpcall(function() error('x') end, function() while true do end end)",
        "a handler in a handler": "local function h() xpcall(function() while true do end end, h) while true do end end xpcall(function() while true do end end, h)",
        "__close at the end of a block": "do " + CLOSER + "end",
        "__close of a coroutine that died": "coroutine.wrap(function() " + CLOSER + "while true do end end)()",
        "__close by coroutine.close": "local co = coroutine.create(function() " + CLOSER + "while true do end end) coroutine.resume(co) coroutine.close(co)",
        "__close by coroutine.close, suspended": "local co = coroutine.create(function() " + CLOSER + "coroutine.yield() end) coroutine.resume(co) coroutine.close(co)",
        "a metamethod": "local t = setmetatable({}, {__index = function() while true do end end}) local _ = t.x",
        "a metamethod the runtime meets": "coroutine.yield(setmetatable({}, {__index = function() while true do end end}))",
        "the text of an error": "error(setmetatable({}, {__tostring = function() while true do end end}))",
        "the function of gsub": "local _ = (('x'):rep(9)):gsub('x', function() while true do end end)",
        "the order of sort": "table.sort({3, 2, 1}, function() while true do end end)",
        "sort with a function of the libraries": "table.sort(setmetatable({}, {__len = function() return (1 << 31) - 2 end}), pcall)",
        "concat of nothing": "table.concat(setmetatable({}, {__index = table.concat}), '', 1, math.maxinteger)",
        "rep of nothing": "local _ = (''):rep(math.maxinteger)",
        "moving elements that are not there": "table.move({}, 1, math.maxinteger // 2, 1)",
        "moving them the other way": "table.move({}, 1, math.maxinteger // 2, 2)",
        "insert into a table without an end": "table.insert(setmetatable({}, {__len = function() return 1 << 62 end}), 1, 0)",
        "remove from a table without an end": "table.remove(setmetatable({}, {__len = function() return 1 << 62 end}), 1)",
        "a pattern that tries every way": "local _ = ('a'):rep(40):find(('a*'):rep(20) .. 'b')",
        "a plain search, everything with everything": "while true do local _ = ('a'):rep(60000):find(('a'):rep(30000) .. 'b', 1, true) end",
        "coroutines in coroutines": "local function lvl(n) return coroutine.wrap(function() while true do pcall(function() if n > 0 then lvl(n - 1)() else while true do end end end) end end) end lvl(20)()",
    }

    def places(self, *args):
        """Every app at the same time; {place: (exit status, seconds, errors)}; a place that does not end is missing."""
        with ThreadPoolExecutor(4) as pool:
            def one(item):
                t = time.monotonic()
                try:
                    rc, _, errors = run(item[1], args=args, timeout=15)
                except subprocess.TimeoutExpired:
                    return None
                return item[0], (rc, time.monotonic() - t, errors)
            return dict(filter(None, pool.map(one, self.PLACES.items())))

    def test_the_limit_ends_the_turn(self):
        got = self.places("--instr-limit", "1000000", "--budget", "0")
        self.assertEqual(sorted(set(self.PLACES) - set(got)), [], "never ended")
        for place, (rc, _, errors) in got.items():
            self.assertEqual(rc, 0, place)
            self.assertTrue(errors and all("1000000" in e for e in errors), (place, errors))

    def test_the_home_key_ends_the_turn(self):
        got = self.places("--abort-after-ms", "150", "--budget", "0")
        self.assertEqual(sorted(set(self.PLACES) - set(got)), [], "never ended")
        for place, (rc, _, errors) in got.items():
            self.assertEqual(rc, 0, place)
            self.assertTrue(errors and all("中止" in e for e in errors), (place, errors))

    def test_the_turn_after_is_a_turn_like_any_other(self):
        """What ends is the turn, not the app: its timers go on, and its next turn has the whole limit again."""
        rc, logs, errors = run("""
            weave.every(1, function() weave.log("tick") end)
            weave.sleep(0.5)
            local n = 0
            xpcall(function() while true do n = n + 1 end end, function() while true do end end)
            weave.log("went on")
        """, messages=(INIT, {"op": "advance", "seconds": 0.6}, {"op": "advance", "seconds": 3}), args=("--virtual-clock", "--instr-limit", "1000000"))
        self.assertEqual((rc, logs, len(errors)), (0, ["tick"] * 3, 1), errors)


class WorkTheLimitDidNotSee(unittest.TestCase):
    """The limit of a turn is counted by a hook that Lua calls between instructions of the app. Two kinds of work have no such instructions: a finalizer (Lua switches hooks off while one runs)
    and a loop inside a function of the libraries. An app that did its work there had no limit, and the HOME key, which ends a turn through the same hook, could not end it."""

    LIMIT = ("--instr-limit", "1000000")

    def ends(self, source, timeout=8):
        rc, logs, errors = run(source, args=self.LIMIT, timeout=timeout)
        self.assertEqual(rc, 0, (logs, errors))
        return logs, errors

    def test_an_app_gets_no_finalizer(self):
        logs, errors = self.ends("""
            weave.log("set", tostring(pcall(setmetatable, {}, {__gc = function() while true do end end})))
            local t = {}
            for i = 1, 20000 do t[i % 50 + 1] = {i} end
            weave.log("a metatable without one", type(setmetatable({}, {__index = {v = 7}}).v))
        """)
        self.assertEqual(errors, [])
        self.assertTrue(logs[0].startswith("set false"), logs)
        self.assertEqual(logs[-1], "a metatable without one number")

    def test_moving_more_elements_than_a_turn_has_steps_is_the_limits_error(self):
        for call in ("table.move({}, 1, math.maxinteger // 2, 1)",
                     "table.insert(setmetatable({}, {__len = function() return 1 << 62 end}), 1, 0)",
                     "table.remove(setmetatable({}, {__len = function() return 1 << 62 end}), 1)"):
            logs, errors = self.ends(call + ' weave.log("went on")')
            self.assertEqual((logs, len(errors)), ([], 1), call)
            self.assertIn("1000000", errors[0], call)

    def test_a_pattern_that_tries_every_way_is_the_limits_error(self):
        logs, errors = self.ends("""
            weave.log("found", tostring(("a"):rep(40):find(("a*"):rep(20) .. "b")))
        """)
        self.assertEqual((logs, len(errors)), ([], 1), errors)

    def test_a_plain_search_that_compares_everything_with_everything_is_the_limits_error(self):
        logs, errors = self.ends("""
            weave.log("found", tostring(("a"):rep(60000):find(("a"):rep(30000) .. "b", 1, true)))
        """)
        self.assertEqual((logs, len(errors)), ([], 1), errors)

    def test_what_apps_do_with_these_functions_is_not_touched(self):
        logs, errors = self.ends("""
            local t = table.move({1, 2, 3}, 1, 3, 2)
            table.insert(t, 1, 0)
            weave.log(table.concat(t, ","), table.remove(t, 1), #t)
            weave.log(("temperature 21.5 C"):match("(%d+%.%d+)"), (("a,b,,c"):gsub(",", ";")), ("hello world"):find("wor", 1, true))
            local n = 0
            for w in ("one two three"):gmatch("%a+") do n = n + 1 end
            weave.log(n, ("x"):rep(1000):find(("x"):rep(999) .. "y", 1, true) == nil)
        """)
        self.assertEqual(errors, [])
        self.assertEqual(logs, ["0,1,1,2,3 0 4", "21.5 a;b;;c 7 9", "3 true"])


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


class StartingAnAppWithLittleMemory(unittest.TestCase):
    def test_every_size_of_the_limit_is_an_answer(self):
        """The first thing the runtime does with the memory of an app is to open the libraries, and it did that outside any protected call: a limit that ends in the middle of it ended the process. On a device with
        one app that is a restart at every boot, before the Hub can replace the app."""
        sizes = list(range(0, 40)) + list(range(40, 64, 4))
        with ThreadPoolExecutor(4) as pool:
            got = dict(zip(sizes, pool.map(lambda kb: run("weave.log('up')", args=("--mem-limit", str(kb * 1024 + 512)))[0], sizes)))
        self.assertEqual({kb: rc for kb, rc in got.items() if rc not in (0, 3, 4)}, {})


class AReplyTheAppCannotTake(unittest.TestCase):
    """The runtime could not turn the reply into Lua values, said so to its host and let the reply go. The call that waited for it waited for ever, and with it the main function of the app."""

    SRC = """
        local d = weave.need("d")
        d:on("tick", function() weave.log("still listens") end)
        %s
        local r = d:show({})
        weave.log("answer", tostring(r.ok), tostring(r.error))
        r = d:show({})
        weave.log("next answer", tostring(r.ok), tostring(r.error))
    """
    TICK = {"op": "data", "handle": 1, "name": "tick", "value": 1}

    def ask(self, result, *args, before=""):
        reply = result if isinstance(result, tuple) else ({"op": "reply", "id": 1, "ok": True, "result": result},)
        rc, logs, errors = run(self.SRC % before, ({**INIT, "needs": SCREEN}, *reply, self.TICK, {"op": "reply", "id": 2, "ok": True, "result": None}), args)
        self.assertEqual(rc, 0, errors)
        return logs, errors

    def test_one_that_is_larger_than_its_memory_is_an_error_of_that_call(self):
        logs, errors = self.ask(b"x" * 2_000_000, "--mem-limit", "1000000")
        self.assertEqual(logs, ["answer false result_too_large", "still listens", "next answer true nil"])
        self.assertEqual(errors, [])                                      # the app was told, and it is the one who asked: nothing of it went wrong

    def test_one_of_many_small_parts_too(self):
        logs, errors = self.ask([{"a": i, "b": [i]} for i in range(40_000)], "--mem-limit", "1000000")
        self.assertEqual((logs[0], errors), ("answer false result_too_large", []))

    def test_one_with_more_levels_than_the_runtime_takes(self):
        head = cbor.dumps({"op": "reply", "id": 1, "ok": True, "result": 1})[:-1]
        logs, errors = self.ask((head + b"\x81" * 60 + b"\x01",))
        self.assertTrue(logs[0].startswith("answer false result_unreadable: "), logs)
        self.assertEqual((logs[1:], errors), (["still listens", "next answer true nil"], []))

    def test_an_app_whose_memory_is_full_gets_it_as_well(self):
        full = """
            local hold = {}
            local fits = pcall(function() for i = 1, 1e6 do hold[i] = i .. "................................" end end)
            for i = 1, 40 do hold[i] = nil end                           -- as good as full: enough for this line and the call
            weave.log(tostring(fits))
        """
        logs, errors = self.ask(b"x" * 500_000, "--mem-limit", "1000000", before=full)
        self.assertEqual(logs[:2], ["false", "answer false result_too_large"], errors)

    def test_a_report_for_which_there_is_no_room_ends_nothing(self):
        """The report itself allocates. An app that keeps everything, its own coroutine included, leaves no room for one, and an error outside of a protected call is the end of the process."""
        rc, logs, errors = run("""
            local d = weave.need("d")
            local kept = {false, false}
            local n = 0
            local function fill() while true do last = {last} end end
            d:on("tick", function()
              n = n + 1
              kept[n] = coroutine.running()
              pcall(fill)
            end)
            weave.log("runs")
        """, ({**INIT, "needs": SCREEN}, self.TICK, "zz", "0"), ("--mem-limit", "1000000", "--instr-limit", "1000000000"))
        self.assertEqual((rc, logs), (0, ["runs"]), errors)
        self.assertLess(len(errors), 2)                                   # one of the two lines of rubbish was not reported: so this is the case

    def test_what_is_no_reply_or_names_no_call_is_reported_as_before(self):
        for bad in ({"op": "data", "handle": 1, "name": "tick", "value": b"x" * 2_000_000}, {"op": "reply", "ok": True, "result": b"x" * 2_000_000}, {"op": "reply", "id": "1", "result": b"x" * 2_000_000}):
            with self.subTest(bad=[k for k in bad]):
                rc, logs, errors = run(self.SRC % "", ({**INIT, "needs": SCREEN}, bad, self.TICK), ("--mem-limit", "1000000"))
                self.assertEqual((rc, logs, len(errors)), (0, ["still listens"], 1), errors)


if __name__ == "__main__":
    unittest.main()
