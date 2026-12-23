"""A touch's `seen` (and a show reply's `mark`) travel with the event and the task they belong to, through the real
runtime (runtime/rt_core.c + runtime/lua/weave.lua), not through a global slot the next resume picks up:
a tick task (weave.every) never inherits a touch's seen, a deferred task keeps the seen of the touch that
deferred it across its own sleep, a reply's seen does not overwrite its caller's, and a seen/mark of the wrong
type, out of uint32 range, or written twice is refused -- never silently treated as absent."""
import select
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

from contract import cbor
from tests.support import build

INIT = {"op": "init", "app": "t", "settings": {}, "metrics": {}}
NEED = {"d": {"count": "one", "caps": [{"handle": 1, "node": "m", "id": "j", "kind": "k", "spec": {},
                                        "methods": {"m": []}, "data": ["go"]}]}}


def _uint(v):
    if v < 24:
        return bytes([v])
    return b"\x1a" + v.to_bytes(4, "big")


def _text(s):
    b = s.encode()
    return bytes([0x60 + len(b)]) + b


def _pair(k, enc):
    return _text(k) + enc


def raw_data_two_seen():
    body = b"".join([
        _pair("op", _text("data")), _pair("handle", _uint(1)), _pair("name", _text("go")),
        _pair("value", _uint(1)), _pair("seen", _uint(7)), _pair("seen", _uint(9))])
    return b"\xa6" + body


def raw_reply_two_mark():
    body = b"".join([
        _pair("op", _text("reply")), _pair("id", _uint(1)), _pair("ok", b"\xf5"),
        _pair("result", b"\xa0"), _pair("mark", _uint(9)), _pair("mark", _uint(10))])
    return b"\xa6" + body


def data(value=1, seen="ABSENT"):
    m = {"op": "data", "handle": 1, "name": "go", "value": value}
    if seen != "ABSENT":
        m["seen"] = seen
    return m


def run(src, msgs, args=("--virtual-clock",)):
    with tempfile.TemporaryDirectory(dir="/var/tmp", prefix="ew-seen-") as d:
        (Path(d) / "main.lua").write_text('local weave = require "weave"\n' + src)
        lines = []
        for m in msgs:
            if isinstance(m, bytes):
                lines.append(m.hex())
            else:
                lines.append(cbor.dumps(m).hex())
        p = subprocess.run([str(build("build/weave-rt")), str(Path(d) / "main.lua"), *args],
                           input="\n".join(lines) + "\n", capture_output=True, text=True, timeout=110)
    if p.returncode != 0:
        raise AssertionError((p.returncode, p.stderr))
    small = [cbor.loads(bytes.fromhex(x)) for x in p.stdout.splitlines() if len(x) < 100000]
    text = [(m["op"].decode(), m.get("msg", b"").decode()) for m in small]
    return [t for op, t in text if op == "log"], [t for op, t in text if op == "error"]


def seen_of(src, msgs):
    return run(src, msgs)


def run_realtime(src, schedule, budget=6.0):
    """Real clock: the tick path of the firmware loop (rt_tick), which the virtual clock's advance
    message cannot reach. schedule = [(seconds to wait, message), ...]; then quit."""
    with tempfile.TemporaryDirectory(dir="/var/tmp", prefix="ew-seen-rt-") as d:
        (Path(d) / "main.lua").write_text('local weave = require "weave"\n' + src)
        p = subprocess.Popen([str(build("build/weave-rt")), str(Path(d) / "main.lua")],
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        out = []

        def drain(deadline):
            while True:
                left = deadline - time.monotonic()
                if left <= 0:
                    return
                ready, _, _ = select.select([p.stdout], [], [], left)
                if not ready:
                    return
                line = p.stdout.readline()
                if not line:
                    return
                out.append(line.strip())
                if time.monotonic() >= deadline:
                    return

        try:
            for wait, m in schedule:
                drain(time.monotonic() + wait)
                p.stdin.write(cbor.dumps(m).hex() + "\n")
                p.stdin.flush()
            drain(time.monotonic() + budget)
            p.stdin.write(cbor.dumps({"op": "quit"}).hex() + "\n")
            p.stdin.flush()
            p.wait(timeout=10)
        finally:
            if p.poll() is None:
                p.kill()
        small = [cbor.loads(bytes.fromhex(x)) for x in out if len(x) < 100000]
        text = [(m["op"].decode(), m.get("msg", b"").decode()) for m in small]
        return [t for op, t in text if op == "log"], [t for op, t in text if op == "error"]


class SeenOnTheRealClock(unittest.TestCase):
    def test_a_tick_task_never_inherits_a_touch_seen(self):
        logs, errors = run_realtime("""
            local d = weave.need("d")
            d:on("go", function(v) weave.log("handler " .. v .. " seen=" .. tostring(weave._seen_now)) end)
            weave.every(1, function() weave.log("every seen=" .. tostring(weave._seen_now)) end)
        """, [(0.3, {**INIT, "needs": NEED}), (0.2, data(1, 7))], budget=2.6)
        self.assertIn("handler 1 seen=7", logs, errors)
        self.assertEqual([x for x in logs if x.startswith("every") and x != "every seen=nil"], [], logs)

    def test_a_deferred_task_keeps_its_seen_across_its_own_sleep(self):
        logs, errors = run_realtime("""
            local d = weave.need("d")
            d:on("go", function(v)
              if v == 1 then weave.defer(function() weave.sleep(0.8) weave.log("deferred seen=" .. tostring(weave._seen_now)) end) end
            end)
        """, [(0.3, {**INIT, "needs": NEED}), (0.2, data(1, 7)), (0.3, data(2, 9))], budget=1.6)
        self.assertEqual([x for x in logs if x.startswith("deferred")], ["deferred seen=7"], errors)


class SeenBelongsToItsTask(unittest.TestCase):
    def test_a_tick_task_never_inherits_a_touch_seen(self):
        logs, errors = seen_of("""
            local d = weave.need("d")
            d:on("go", function(v) weave.log("handler " .. v .. " seen=" .. tostring(weave._seen_now)) end)
            weave.every(1, function() weave.log("every seen=" .. tostring(weave._seen_now)) end)
        """, [{**INIT, "needs": NEED}, data(1, 7), {"op": "advance", "seconds": 3}])
        self.assertEqual(logs, ["handler 1 seen=7", "every seen=nil", "every seen=nil", "every seen=nil"], errors)

    def test_a_deferred_task_keeps_its_seen_across_its_own_sleep(self):
        logs, errors = seen_of("""
            local d = weave.need("d")
            d:on("go", function(v)
              if v == 1 then weave.defer(function() weave.sleep(0.8) weave.log("deferred seen=" .. tostring(weave._seen_now)) end) end
            end)
        """, [{**INIT, "needs": NEED}, data(1, 7), data(2, 9), {"op": "advance", "seconds": 2}])
        self.assertEqual(logs, ["deferred seen=7"], errors)

    def test_a_deferred_task_inherits_at_once(self):
        logs, errors = seen_of("""
            local d = weave.need("d")
            d:on("go", function(v) weave.defer(function() weave.log("deferred seen=" .. tostring(weave._seen_now)) end) end)
        """, [{**INIT, "needs": NEED}, data(1, 7), {"op": "advance", "seconds": 1}])
        self.assertEqual(logs, ["deferred seen=7"], errors)

    def test_a_handler_keeps_its_seen_across_a_sleep_and_the_next_touch(self):
        logs, errors = seen_of("""
            local d = weave.need("d")
            d:on("go", function(v) weave.sleep(0.5) weave.log("woke " .. v .. " seen=" .. tostring(weave._seen_now)) end)
        """, [{**INIT, "needs": NEED}, data(1, 7), data(2, 9), {"op": "advance", "seconds": 2}])
        self.assertEqual(logs, ["woke 1 seen=7", "woke 2 seen=9"], errors)

    def test_every_handler_of_the_same_touch_sees_the_same_seen(self):
        logs, errors = seen_of("""
            local d = weave.need("d")
            d:on("go", function(v) weave.log("first seen=" .. tostring(weave._seen_now)) end)
            d:on("go", function(v) weave.log("second seen=" .. tostring(weave._seen_now)) end)
        """, [{**INIT, "needs": NEED}, data(1, 7), {"op": "advance", "seconds": 1}])
        self.assertEqual(logs, ["first seen=7", "second seen=7"], errors)

    def test_a_reply_seen_does_not_overwrite_its_caller(self):
        logs, errors = seen_of("""
            local d = weave.need("d")
            d:on("go", function(v)
              local r = d:m()
              weave.log("after seen=" .. tostring(weave._seen_now) .. " ok=" .. tostring(r.ok))
            end)
        """, [{**INIT, "needs": NEED}, data(1, 7),
              {"op": "reply", "id": 1, "ok": True, "result": {}, "seen": 55}, {"op": "advance", "seconds": 1}])
        self.assertEqual(logs, ["after seen=7 ok=true"], errors)

    def test_a_tick_caller_sees_no_seen_from_its_reply(self):
        logs, errors = seen_of("""
            local d = weave.need("d")
            weave.every(1, function()
              local r = d:m()
              weave.log("after seen=" .. tostring(weave._seen_now) .. " ok=" .. tostring(r.ok))
            end)
        """, [{**INIT, "needs": NEED}, {"op": "advance", "seconds": 1},
              {"op": "reply", "id": 1, "ok": True, "result": {}, "seen": 55}, {"op": "advance", "seconds": 1}])
        self.assertEqual(logs, ["after seen=nil ok=true"], errors)

    def test_a_seen_inside_the_value_is_not_a_touch_seen(self):
        logs, errors = seen_of("""
            local d = weave.need("d")
            d:on("go", function(v) weave.log("handler seen=" .. tostring(weave._seen_now)) end)
        """, [{**INIT, "needs": NEED}, data({"seen": 99}), {"op": "advance", "seconds": 1}])
        self.assertEqual(logs, ["handler seen=nil"], errors)


class SeenAndMarkAreRefusedWhenWrong(unittest.TestCase):
    SRC = """
        local d = weave.need("d")
        d:on("go", function(v) weave.log("ran seen=" .. tostring(weave._seen_now)) end)
    """

    def test_a_seen_of_the_wrong_type_or_range_refuses_the_touch(self):
        for bad in ("7", -3, 7.0, True, 2**32 + 7, 2**64 - 1):
            with self.subTest(seen=bad):
                logs, errors = seen_of(self.SRC, [{**INIT, "needs": NEED}, data(1, bad), {"op": "advance", "seconds": 1}])
                self.assertEqual(logs, [], errors)
                self.assertTrue(errors, (bad, logs))

    def test_a_seen_written_twice_refuses_the_touch(self):
        logs, errors = seen_of(self.SRC, [{**INIT, "needs": NEED}, raw_data_two_seen(), {"op": "advance", "seconds": 1}])
        self.assertEqual(logs, [], errors)
        self.assertTrue(errors, logs)

    CALL_SRC = """
        local d = weave.need("d")
        d:on("go", function(v)
          local r = d:m()
          weave.log(r.ok and ("mark=" .. tostring(r.mark)) or ("callfail " .. tostring(r.error)))
        end)
    """

    def test_a_valid_mark_still_reaches_the_result(self):
        logs, errors = seen_of(self.CALL_SRC, [{**INIT, "needs": NEED}, data(1),
                                               {"op": "reply", "id": 1, "ok": True, "result": {}, "mark": 9},
                                               {"op": "advance", "seconds": 1}])
        self.assertEqual(logs, ["mark=9"], errors)

    def test_a_mark_of_the_wrong_type_or_range_fails_the_call(self):
        for bad in ("9", -9, 9.0, True, 2**32 + 9):
            with self.subTest(mark=bad):
                logs, errors = seen_of(self.CALL_SRC, [{**INIT, "needs": NEED}, data(1),
                                                       {"op": "reply", "id": 1, "ok": True, "result": {}, "mark": bad},
                                                       {"op": "advance", "seconds": 1}])
                self.assertEqual(len(logs), 1, (bad, logs, errors))
                self.assertTrue(logs[0].startswith("callfail "), (bad, logs))

    def test_a_mark_written_twice_fails_the_call(self):
        logs, errors = seen_of(self.CALL_SRC, [{**INIT, "needs": NEED}, data(1), raw_reply_two_mark(),
                                               {"op": "advance", "seconds": 1}])
        self.assertEqual(len(logs), 1, (logs, errors))
        self.assertTrue(logs[0].startswith("callfail "), logs)


if __name__ == "__main__":
    unittest.main()
