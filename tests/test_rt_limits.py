"""How a turn of an app ends (docs/design/app-turn-limits.md). The cases are not written down here: the running sandbox says which functions an app can reach, and they are put together with awkward values, with objects whose
metamethods are functions of the libraries, and with patterns made of parts. A function that is added to the sandbox is in the test from then on."""
import os
import random
import re
import subprocess
import tempfile
import threading
import time
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from contract import cbor
from tests.support import build
from tests.test_rt_sandbox import INIT, SCREEN, run

CPU_S = 3                                   # of one case: two turns that each have 0.05 s, the start, and what lies between two looks at the clock
LIMITS = ("--virtual-clock", "--instr-limit", "50000", "--budget", "0.05")
ADVANCE = [{"op": "advance", "seconds": 0}] * 3
MESSAGES = [{**INIT, "needs": SCREEN}, {"op": "advance", "seconds": 1}, *ADVANCE, {"op": "data", "handle": 1, "name": "go", "value": 1}, *ADVANCE]
SCREEN["d"]["caps"][0]["data"].append("go")

LIST = """
    local names, seen = {}, {}
    local function walk(path, t)
      for k, v in pairs(t) do
        local p = path .. k
        if type(v) == "function" then names[#names + 1] = p
        elseif type(v) == "table" and not seen[v] and #path < 20 then seen[v] = true walk(p .. ".", v) end
      end
    end
    seen[_G] = true
    walk("", _G)
    seen[weave] = true
    walk("weave.", weave)
    walk("d.", weave.need("d"))
    walk("d.", getmetatable(weave.need("d")).__index)
    table.sort(names)
    for _, n in ipairs(names) do weave.log(n) end
"""

# What a case can use. S, B, SPACES: long; M(g, c): an object that answers every operation with the function g, and a call with c (nil: with itself); N: the same with an ordinary length; ASK: what the runtime's own functions yield to it.
WORLD = """
    local d = weave.need("d")
    local NAN, S, B, SPACES = 0/0, "a", "b", " "
    for _ = 1, 18 do S, B, SPACES = S .. S, B .. B, SPACES .. SPACES end
    local EVENTS = {"__index", "__newindex", "__len", "__eq", "__lt", "__le", "__concat", "__unm", "__add", "__close", "__pairs", "__tostring", "__name", "__bnot"}
    local function M(g, c)
      local t, mt = {}, {}
      for _, e in ipairs(EVENTS) do mt[e] = g end
      mt.__call = c or t
      return setmetatable(t, mt)
    end
    local function N(g, c) local t = M(g, c) getmetatable(t).__len = nil return t end
    local function LONG(n) return setmetatable({}, {__len = function() return n end}) end
    local function BIG() local t = {} for i = 1, 5000 do t[i] = i end return t end
    local ASK = table.pack(coroutine.wrap(weave.sleep)(1))
    -- for ever, whatever it does: an error, a yield, the end of a coroutine
    local function always(f, ...)
      local a = table.pack(...)
      while true do
        local co = coroutine.create(function() while true do local ok, r = pcall(f, table.unpack(a, 1, a.n)) if ok and type(r) == "function" then pcall(r) end end end)
        repeat coroutine.resume(co) until coroutine.status(co) == "dead"
      end
    end
    local function case()
      %s
    end
    weave.every(1, case)
    weave.every(1, function() weave.log("the other timer") end)
    d:on("go", case)
    d:on("go", function() weave.log("the second subscriber") end)
    weave.sleep(1)
    weave.log("the main program")
"""
STILL_THERE = ("the other timer", "the second subscriber", "the main program")
VALUES = ("0", "1", "-1", "0.5", "NAN", "1 << 30", "math.maxinteger", "math.mininteger", "''", "S", "SPACES", "'broken'", "'module'", "nil", "true", "{}", "BIG()", "LONG(1 << 62)", "LONG(-1)", "M(pcall)", "ASK[1]", "print", "pcall", "case")
PARTS = ("a", ".", "%w", "[' .. B .. 'a]", "[^b]", "%bab", "%f[' .. B .. 'a]", "(a*)%1", "()")


def lua_functions():
    rc, names, errors = run(LIST, (MESSAGES[0],))
    assert rc == 0 and not errors and len(names) > 80, (rc, len(names), errors)
    return names


def patterns():
    """Two parts, each with a suffix, and an end that does not match."""
    parts = [p + s for p in PARTS for s in ("", "*", "-")]
    some = random.Random(1)
    return ["'" + a + b + end + "'" for a in parts for b in ("", some.choice(parts)) for end in ("$", "c")]


def cases(names):
    some = random.Random(506)
    yield "return coroutine.resume(coroutine.create(function() while true do end end))"                    # caught, and nothing runs after that: the callback ends as if all were well
    for f in names:
        yield from (f"always({f}, {v})" for v in VALUES)
        for g in ("pcall", "coroutine.yield", f, *some.sample(names, 2)):
            m = f"M({g}, {f})"
            yield from (f"always({f}, {m}, 0)", f"always({f}, N({g}, {f}), 0)", f"always({f}, {m}, {some.choice(VALUES)}, {m})", f"always({m}, {some.choice(VALUES)})")
        yield f"always({f}, M({some.choice(names)}))"                                                     # its __call is itself
        for _ in range(6):
            yield f"always({f}, {', '.join(some.choices(VALUES, k=some.randint(1, 4)))})"
        yield f"pcall(function() local a = type(ASK[1]) == 'table' and ASK[1] or {{}} local x <close> = setmetatable(a, {{__close = {f}}}) while true do end end)"
        yield f"local x <close> = M({f}, {f}) while true do end"
        yield f"error(M({f}, {f}))"
        yield f"coroutine.yield(M({f}, {f}))"
        yield f"coroutine.yield(ASK[1], M({f}, {f}))"
    takes_a_pattern = [f for f in names if "malformed" in what_it_says(f)]
    assert len(takes_a_pattern) >= 3, takes_a_pattern
    for f in takes_a_pattern:
        for p in patterns():
            yield f"always({f}, S, {p}, '')" if "gsub" in f else f"always({f}, S, {p})"


def what_it_says(f):
    return "".join(run(f"for _, a in ipairs{{{{'a', '%'}}, {{'a', '%', ''}}}} do local ok, r = pcall({f}, a[1], a[2], a[3]) if type(r) == 'function' then ok, r = pcall(r) end weave.log(tostring(r)) end", (MESSAGES[0],))[1])


class EveryFunctionWithEverything(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.rt = str(build("build/weave-rt"))
        cls.names = lua_functions()
        cls.dir = tempfile.TemporaryDirectory(dir="/var/tmp", prefix="ew-limits-")
        cls.addClassCleanup(cls.dir.cleanup)
        (Path(cls.dir.name) / "module.lua").write_text("return {}\n")
        (Path(cls.dir.name) / "broken.lua").write_text("-- " + "x" * 3_000_000 + "\nlocal = 1\n")
        cls.input = "".join(cbor.dumps(m).hex() + "\n" for m in MESSAGES).encode()

    def wrong(self, n, case):
        """What is wrong with how this one ends; None = nothing."""
        main = Path(self.dir.name) / f"case{n}.lua"
        main.write_text('local weave = require "weave"\n' + WORLD.replace("%s", case), encoding="utf-8")
        p = subprocess.run(["sh", "-c", f'ulimit -t {CPU_S}; exec "$@"', "sh", self.rt, str(main), *LIMITS], input=self.input, capture_output=True, timeout=120)
        main.unlink()
        wrong = [f"did not end (status {p.returncode})"] if p.returncode != 0 else []
        lines = p.stdout.split(b"\n")
        hexed = lambda text: text.encode().hex().encode()
        wrong += ["gone: " + who for who in STILL_THERE if not any(hexed(who) in x for x in lines)]
        errors = [x for x in lines if hexed("error") in x and hexed("where") in x]
        ended = sum(hexed("上限") in x for x in errors)
        endless = "always(" in case or "while true" in case
        if not errors or (ended < 2 if endless else False) or (ended > 2 and "case" not in case):          # `case` as a value: the app gave itself more turns of the same
            wrong.append(f"{ended} turns reported as ended, {len(errors)} errors")
        return "; ".join(wrong) or None

    def test_each_turn_ends_once_and_takes_nothing_else_with_it(self):
        made = list(dict.fromkeys(cases(self.names)))
        self.assertGreater(len(made), 2000)
        with ThreadPoolExecutor(4) as pool:
            found = [(c, w) for c, w in zip(made, pool.map(self.wrong, range(len(made)), made)) if w]
        self.assertEqual(found[:20], [], f"{len(found)} of {len(made)}")


class ADeviceOnlyCounts(unittest.TestCase):
    """A device has no limit of time, so a unit has to stand for a bounded piece of work: a loop of little else than one kind of work, over something large, takes the units it is worth."""

    LOOPS = {
        "calls of C functions by C functions": "local a = {} for i = 1, 150 do a[i] = pcall end local function again(...) while true do pcall(...) end end again(table.unpack(a))",
        "a text a little longer than the last": "while true do local _ = S .. 'a' end",
        "memory that is refused, with much in use": "local hold pcall(function() while true do hold = {hold} end end) for _ = 1, 50 do hold = hold[1] end while true do pcall(string.rep, 'x', 50000) end",
        "a module that does not compile": "while true do pcall(require, 'broken') end",
        "a value that is in itself many times": "local t = {1} for _ = 1, 28 do t = {t, t} end while true do pcall(d.show, d, t) end",
        "a pair of brackets that is not closed": "while true do S:find('^%bab') end",
        "putting in order": "local t = {} for i = 1, 100000 do t[i] = i * 7919 % 100003 end while true do table.sort(t) table.sort(t, nil) end",
        "a set": "while true do S:find('^[' .. B .. 'a]*c') end",
    }

    def test_each_kind_of_work_is_counted(self):
        with tempfile.TemporaryDirectory(dir="/var/tmp", prefix="ew-limits-") as d:
            (Path(d) / "broken.lua").write_text("-- " + "x" * 1_000_000 + "\nlocal = 1\n")

            def one(n, loop):
                main = Path(d) / f"loop{n}.lua"
                main.write_text('local weave = require "weave"\nlocal d, S, B = weave.need("d"), "a", "b"\nfor _ = 1, 20 do S, B = S .. S, B .. B end\n' + loop, encoding="utf-8")
                p = subprocess.run(["sh", "-c", f'ulimit -t {CPU_S * 2}; exec "$@"', "sh", str(build("build/weave-rt")), str(main), "--budget", "0", "--instr-limit", "20000000"],
                                   input=cbor.dumps(MESSAGES[0]).hex() + "\n", capture_output=True, text=True, timeout=110)
                return p.returncode, "執行的指令太多".encode().hex() in p.stdout
            with ThreadPoolExecutor(4) as pool:
                got = dict(zip(self.LOOPS, pool.map(one, range(len(self.LOOPS)), self.LOOPS.values())))
        self.assertEqual(got, dict.fromkeys(self.LOOPS, (0, True)))


class TheSchedulerIsNotTheApps(unittest.TestCase):
    def test_an_app_that_replaces_everything_it_can_reach_runs_nothing_on_the_main_thread(self):
        """The scheduler called global functions, read the tables that the app yields and wrote to the ones it holds: all of that could be code of the app, on the one thread that is never ended."""
        rc, logs, errors = run("""
            local d, log, wrap, running, yield = weave.need("d"), weave.log, coroutine.wrap, coroutine.running, coroutine.yield
            local pairs, type, setmetatable, tostring = pairs, type, setmetatable, tostring
            local function mine() local _, main = running() if main then log("on the main thread") end end
            local meta = setmetatable({}, {__index = function() return mine end})
            for _, e in pairs({"__index", "__newindex", "__pairs", "__eq", "__lt", "__le", "__len", "__call", "__concat", "__tostring"}) do meta[e] = mine end
            weave.every(1, function() log("timer") end)
            d:on("go", function() error(setmetatable({}, meta)) end)
            d:on("go", function() yield(setmetatable({kind = "sleep", at = 0, id = 1}, meta)) end)
            d:on_link(function() log("link") end)
            weave.on_settings(function() log("settings") end)
            for k in pairs(weave.settings) do weave.settings[k] = nil end
            setmetatable(weave.settings, meta)
            d.online, d.node, d.id = nil, nil, nil
            setmetatable(d, meta)
            local seen = {}
            local function take(t)
              seen[t] = true
              for k, v in pairs(t) do
                if type(v) == "function" then t[k] = mine elseif type(v) == "table" and not seen[v] and v ~= d and v ~= weave.settings then take(v) end
              end
            end
            take(_G) take(weave)
            weave.settings = setmetatable({}, meta)
            log("all of it")
        """, messages=({**INIT, "needs": SCREEN, "settings": {"a": 1}}, {"op": "data", "handle": 1, "name": "go", "value": 1}, {"op": "settings", "settings": {"a": 2}}, {"op": "lost", "handle": 1},
                       {"op": "found", "handle": 1, "node": "m", "id": "j"}, {"op": "advance", "seconds": 1}), args=("--virtual-clock", "--instr-limit", "1000000"))
        self.assertEqual((rc, logs), (0, ["all of it", "settings", "link", "link", "timer"]), errors)
        self.assertEqual(len(errors), 2, errors)                          # the error with a __tostring, and the yield that is not the runtime's

    def test_a_timer_goes_on_after_its_callback_was_ended(self):
        rc, logs, errors = run("""
            local n = 0
            weave.every(1, function() n = n + 1 weave.log("tick " .. n) while n == 1 do end end)
        """, messages=(INIT, {"op": "advance", "seconds": 3}, *ADVANCE), args=("--virtual-clock", "--instr-limit", "100000"))
        self.assertEqual((rc, logs, len(errors)), (0, ["tick 1", "tick 2", "tick 3"], 1), errors)

    def test_what_many_callbacks_do_together_ends_none_of_them(self):
        """Each of these is well inside the limit and all of them are far outside: the turn is over, and the rest waits for the next one."""
        rc, logs, errors = run("""
            local function work() for _ = 1, 20000 do end end
            for i = 1, 20 do weave.every(1, function() work() weave.log(tostring(i)) end) end
        """, messages=(INIT, {"op": "advance", "seconds": 1}, *ADVANCE * 4), args=("--virtual-clock", "--instr-limit", "100000", "--print-stats"))
        self.assertEqual((rc, logs, errors), (0, [str(i) for i in range(1, 21)], []))

    def test_very_many_callbacks_are_still_turns_that_end(self):
        """What the scheduler does itself counts for the turn but is never cut short, so it may not grow faster than what the app put in its lists."""
        rc, logs, errors = run("""
            local d, n = weave.need("d"), 0
            local function one() n = n + 1 if n % 60000 == 0 then weave.log(tostring(n)) end end
            for _ = 1, 60000 do d:on("go", one) end
        """, messages=({**INIT, "needs": SCREEN}, {"op": "data", "handle": 1, "name": "go", "value": 1}, *ADVANCE * 20), args=("--virtual-clock", "--budget", "0.1"))
        self.assertEqual((rc, logs, errors), (0, ["60000"], []))

    def test_the_time_between_two_periods_is_kept_when_a_turn_is_not_enough(self):
        rc, logs, errors = run("""
            weave.every(1, function() for _ = 1, 20000 do end weave.log(string.format("%.0f", weave.now())) end)
        """, messages=(INIT, {"op": "advance", "seconds": 30}, *ADVANCE * 4), args=("--virtual-clock", "--instr-limit", "100000"))
        self.assertEqual((rc, logs, errors), (0, [str(i) for i in range(1, 31)], []))

    def test_an_app_gets_no_memory_beyond_its_limit_when_its_turn_ends(self):
        with tempfile.TemporaryDirectory(dir="/var/tmp", prefix="ew-limits-") as d:
            (Path(d) / "main.lua").write_text("""
                local weave = require "weave"
                local hold, n = {}, 0
                local function grab() local s = "0123456789abcdef" for _ = 1, 11 do s = s .. s hog = s end end
                tostring = grab
                pcall(function() while true do n = n + 1 hold[n] = {n} end end)
                for i = 1, 20 do hold[i] = nil end                       -- room to go on, not to keep anything
                local x <close> = setmetatable({}, {__close = grab, __index = grab})
                while true do end
            """)
            p = subprocess.run([str(build("build/weave-rt")), str(Path(d) / "main.lua"), "--mem-limit", "300000", "--instr-limit", "3000000", "--print-stats"], input=cbor.dumps(INIT).hex() + "\n",
                               capture_output=True, text=True, timeout=30)
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertLess(int(re.search(r"mem_peak=(\d+)", p.stderr).group(1)), 304_000)                    # the report itself has room of its own: some hundred bytes of it are used
        self.assertIn("執行的指令太多".encode().hex(), p.stdout)


class TimeIsTheTimeOfTheApp(unittest.TestCase):
    def test_waiting_for_the_hub_to_read_is_not_the_apps_time(self):
        """The limit was the time on the wall: a callback that wrote while nobody read was ended for it, and the timer was lost from the list on top of that."""
        with tempfile.TemporaryDirectory(dir="/var/tmp", prefix="ew-limits-") as d:
            (Path(d) / "main.lua").write_text("""
                local weave = require "weave"
                weave.every(60, function() end)
                local n = 0
                weave.every(0.05, function() n = n + 1 weave.log("tick " .. n) weave.store.set("state", ("x"):rep(120000)) end)
            """)
            p = subprocess.Popen([str(build("build/weave-rt")), str(Path(d) / "main.lua"), "--budget", "0.3"], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
            killer = threading.Timer(60, p.kill)
            killer.start()
            try:
                p.stdin.write(cbor.dumps(INIT).hex().encode() + b"\n")
                p.stdin.flush()
                time.sleep(1.5)                                          # the first store_set does not fit in the pipe: the app waits in the middle of its callback, five times its limit
                seen = [cbor.loads(bytes.fromhex(p.stdout.readline().decode())) for _ in range(10)]
            finally:
                killer.cancel()
                p.kill()
                p.communicate()
        self.assertEqual([m["op"] for m in seen], [b"log", b"store_set"] * 5, [m.get("msg") for m in seen])


class TheOuterLayer(unittest.TestCase):
    def test_a_turn_that_nothing_ends_ends_the_process_and_says_so(self):
        """No app is known that gets here, so the meter is switched off: --no-meter is for this test. The timer of the kernel does not ask the thread that is busy."""
        with tempfile.TemporaryDirectory(dir="/var/tmp", prefix="ew-limits-") as d:
            (Path(d) / "main.lua").write_text("while true do end\n")
            p = subprocess.run([str(build("build/weave-rt")), str(Path(d) / "main.lua"), "--budget", "0.05", "--no-meter"], input=cbor.dumps(INIT).hex() + "\n", capture_output=True, text=True, timeout=110)
        self.assertEqual((p.returncode, p.stdout), (70, ""))
        self.assertIn("past every limit", p.stderr)


class AnErrorSaysWhereItWasMade(unittest.TestCase):
    def test_every_function_of_the_sandbox_names_the_line_of_the_app(self):
        """setmetatable was called through a function of the runtime, and its errors named that one: no file, no line, no name."""
        names = [n for n in lua_functions() if not n.startswith(("weave.", "d."))]
        rc, logs, errors = run("local out = {}\n" + "".join(f"do local _, ok, e = coroutine.resume(coroutine.create(function() return pcall(function()\nlocal r = {n}() return r end) end)) if not ok and type(e) == 'string' then weave.log({n!r} .. ' ' .. e) end end\n" for n in names))
        self.assertEqual((rc, errors), (0, []))
        said = dict(x.split(" ", 1) for x in logs if " " in x)
        self.assertGreater(len(said), 50)
        nowhere = {n: e for n, e in said.items() if not re.match(r"main\.lua:\d+: |attempt to ", e)}             # "attempt to ...": raised by Lua itself inside a C function, without a place in the original too
        self.assertEqual(nowhere, {})
        self.assertIn("bad argument #1 to 'setmetatable'", said["setmetatable"])

    def test_setmetatable_takes_what_the_original_takes(self):
        rc, logs, errors = run("""
            for _, f in ipairs{function() setmetatable({}) end, function() setmetatable({}, 1) end, function() setmetatable(setmetatable({}, {__metatable = 1}), {}) end, function() setmetatable({}, {__gc = 1}) end} do
              weave.log(select(2, pcall(f)))
            end
            local t = {}
            weave.log(tostring(setmetatable(t, {}) == t and setmetatable(t, nil) == t and getmetatable(t) == nil))
        """)
        self.assertEqual((rc, errors, logs[-1]), (0, [], "true"))
        for said, what in zip(logs, ("bad argument #2 to 'setmetatable' (nil or table expected", "bad argument #2 to 'setmetatable' (nil or table expected", "cannot change a protected metatable", "__gc")):
            self.assertRegex(said, r"^main\.lua:3: ")
            self.assertIn(what, said)


if __name__ == "__main__":
    unittest.main()
