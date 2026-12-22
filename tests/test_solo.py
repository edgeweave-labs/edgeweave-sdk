"""One app on a device without PSRAM (firmware/ew_solo): the same app folder, package, messages and sys.install as a device with a system layer, inside a memory that ends.

Driven through build/fw/solo-test (tests/c/solo_test.c): the real node_core, runtime and package rules on a model of the device (memory with a hard end, NOR flash, a screen that takes rows). A Lua state is about twice as large
on this 64-bit machine as on an ESP32; what an app takes on a chip is measured there (docs/design/small-devices.md).
"""
import json
import select
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from contract import cbor
from runtime import app_manifest
from tests.support import ROOT, build

sys.path.insert(0, str(ROOT / "firmware" / "tools"))
import embed_app  # noqa: E402

SAMPLE = ROOT / "firmware/idf/kit/example/app"
KB = 1024
FLASH = 128 * KB
AUTO = {"control": "auto"}


def app(lua, id="t", version="1", heap_kb=0, needs=None, settings=None, files=None):
    """An app dict like embed_app.load gives, from a string of Lua"""
    n = {k: {"kind": v, "count": "one", "optional": False, "where": {}} if isinstance(v, str) else {"count": "one", "optional": False, "where": {}, **v} for k, v in (needs or {}).items()}
    spec = {"id": id, "needs": n, "settings": settings or {}, "decls": {}, "ui": {"chrome": "full"}, "refresh": None, "version": version}
    return {"spec": spec, "name": id, "mark": "", "order": 0, "heap_kb": heap_kb, "hidden": False, "system": False, "widget": None, "icon": None,
            "files": {"main.lua": ('local weave = require "weave"\n' + lua).encode(), **{k: v.encode() for k, v in (files or {}).items()}}}


def sample():
    return {**embed_app.load(SAMPLE), "heap_kb": 0}              # the memory it declares is what it takes on a chip


class Device:
    def __init__(self, test, mem=400 * KB, flash=0, builtin=None):
        args = [str(build("build/fw/solo-test")), str(mem), str(flash)]
        if builtin is not None:
            d = tempfile.TemporaryDirectory(dir="/var/tmp", prefix="ew-solo-")
            test.addCleanup(d.cleanup)
            d = Path(d.name)
            (d / "m").write_bytes(app_manifest.manifest(builtin, builtin["files"]))
            args.append(str(d / "m"))
            for i, (path, data) in enumerate(builtin["files"].items()):
                (d / str(i)).write_bytes(data)
                args += [path, str(d / str(i))]
        self.p = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        test.addCleanup(self.close)

    def close(self):
        self.p.stdin.close()
        self.p.stdout.close()
        self.p.wait(10)

    def do(self, *words):
        self.p.stdin.write(" ".join(map(str, words)) + "\n")
        self.p.stdin.flush()
        if not select.select([self.p.stdout], [], [], 20)[0]:
            self.p.kill()
            raise AssertionError("solo-test does not answer to %r" % (words,))
        line = self.p.stdout.readline()
        if not line:
            raise AssertionError("solo-test ended at %r: %s" % (words, self.p.wait(5)))
        return json.loads(line)

    def run(self, ms=100):
        self.do("step", ms)
        return self.do("info")

    def log(self):
        return self.do("log")

    def click(self, key=0):
        self.do("key", key, 3)
        return self.run()

    def call(self, method, **args):
        r = self.do("call", method, cbor.dumps(args).hex() if args else "")
        if r["rc"] != 0:
            raise AssertionError((method, r))
        return cbor.loads(bytes.fromhex(r["hex"]))

    def begin(self, a, rev="r1", perms=None):
        man = app_manifest.manifest(a, a["files"], rev)
        files = {"app.cbor": man, **a["files"]}
        self.stream = b"".join(files.values())
        return self.call("begin", id=a["spec"]["id"], rev=rev, target="internal", perms=perms or {}, files=[{"p": p, "n": len(b), "h": app_manifest.sha256_hex(b)} for p, b in files.items()])

    def send(self, size):
        for at in range(0, len(self.stream), size):
            r = self.call("chunk", offset=at, data=self.stream[at:at + size])
            if not r["ok"]:
                return r
        return self.call("commit")

    def install(self, a, rev="r1", perms=None):
        r = self.begin(a, rev, perms)
        return self.send(r["chunk_max"]) if r["ok"] else r


class TheSampleApp(unittest.TestCase):
    """firmware/idf/kit/example/app, as the firmware of the kit's example carries it"""

    def test_it_draws_measures_counts_and_keeps_its_count(self):
        d = Device(self, builtin=sample())
        i = d.run()
        self.assertEqual((i["state"], i["app"], i["why"]), ("running", "room", ""), d.log())
        first = d.do("screen")
        self.assertGreater(first["pictures"], 1)                 # drawn at the start, and again with the temperature
        self.assertEqual(set(first["px"]), {"0", "1"})           # the background black (the screen is self-lit), the letters white
        d.click()
        self.assertEqual(d.do("led"), "green")
        self.assertNotEqual(d.do("screen")["px"], first["px"])
        d.click(1)
        self.assertEqual(d.do("led"), "off")
        two = d.do("screen")["px"]
        d.do("reboot")
        d.run()
        self.assertEqual(d.do("screen")["px"], two)              # the count was in the flash
        self.assertEqual(d.do("info")["lock_twice"], 0)

    def test_the_keys_still_reach_the_hub(self):
        d = Device(self, builtin=sample())
        d.run()
        for code in (1, 2, 3):
            d.do("key", 1, code)
        d.run()
        self.assertEqual(d.do("node_keys"), [[1, 1], [1, 2], [1, 3]])
        self.assertEqual(d.do("node_keys"), [])

    def test_a_key_the_hub_was_not_there_for_is_not_an_event_later(self):
        d = Device(self, builtin=sample())
        d.click()
        d.run(6000)
        self.assertEqual(d.do("node_keys"), [])

    def test_a_new_reading_comes_every_minute(self):
        d = Device(self, builtin=sample())
        d.run()
        before = d.do("screen")["px"]
        d.do("temp", 30)
        d.run(30000)
        self.assertEqual(d.do("screen")["px"], before)
        d.run(31000)
        self.assertNotEqual(d.do("screen")["px"], before)

    def test_nothing_is_left_when_it_ends(self):
        d = Device(self, builtin=sample())
        d.run()
        d.click()
        self.assertEqual(d.do("free"), 0)


class WhatThisDeviceLacksIsSaidBeforeTheAppStarts(unittest.TestCase):
    def test_a_capability(self):
        d = Device(self, builtin=app("weave.log('ran')", needs={"cam": "camera.still"}))
        i = d.run()
        self.assertEqual((i["state"], i["why"]), ("refused", "missing: the app needs camera.still (cam), this device cannot give it"))
        self.assertNotIn("ran", " ".join(d.log()))
        self.assertGreater(d.do("screen")["pictures"], 0)

    def test_an_optional_capability_is_absent(self):
        d = Device(self, builtin=app("weave.log(tostring(weave.need('cam')))", needs={"cam": {"kind": "camera.still", "optional": True}}))
        self.assertEqual(d.run()["state"], "running")
        self.assertIn("app t: nil", d.log())

    def test_the_text_capability_without_a_font(self):
        d = Device(self, builtin=app("", needs={"text": "raster.text"}))
        self.assertIn("raster.text", d.run()["why"])

    def test_the_condition_of_a_need(self):
        for width, state in ((100, "running"), (400, "refused")):
            with self.subTest(width=width):
                d = Device(self, builtin=app("", needs={"s": {"kind": "display.scene", "where": {"width": {"min": width}}}}))
                self.assertEqual(d.run()["state"], state)

    def test_memory_with_both_numbers(self):
        d = Device(self, mem=200 * KB, builtin=app("weave.log('ran')", heap_kb=900))
        i = d.run()
        self.assertEqual(i["state"], "refused")
        self.assertEqual(i["why"], "too_large: the app asks for 900 KB of memory, this device can give an app %d KB" % (i["max"] // KB))
        self.assertEqual(i["limit"], 0)

    def test_an_app_that_says_nothing_gets_what_there_is(self):
        d = Device(self, mem=200 * KB, builtin=app(""))
        i = d.run()
        self.assertEqual((i["state"], i["limit"]), ("running", i["max"]))
        self.assertLess(i["max"], 200 * KB)

    def test_a_device_with_too_little_for_any_app_says_so(self):
        d = Device(self, mem=40 * KB, builtin=app(""))
        i = d.run()
        self.assertEqual(i["state"], "refused")
        self.assertIn("too little", i["why"])


class AnAppThatFails(unittest.TestCase):
    def test_memory_ends_the_app_not_the_device(self):
        d = Device(self, mem=250 * KB, builtin=app("local t = {} for i = 1, 1e6 do t[i] = {} end"))
        i = d.run()
        self.assertEqual(i["state"], "stopped")
        self.assertIn("記憶體", i["why"])
        self.assertLessEqual(i["mem_peak"], 250 * KB)

    def test_an_error_is_shown_and_a_key_starts_it_again(self):
        d = Device(self, builtin=app("weave.log('start') weave.sleep(1) error('boom')"))
        self.assertEqual(d.run()["state"], "running")
        i = d.run(1100)
        self.assertEqual(i["state"], "stopped")
        self.assertIn("boom", i["why"])
        d.log()
        self.assertEqual(d.click()["state"], "running")
        self.assertIn("app t: start", d.log())

    def test_after_a_minute_it_starts_by_itself(self):
        d = Device(self, builtin=app("weave.log('start') error('boom')"))
        d.run()
        d.log()
        d.run(50000)
        self.assertEqual(d.log(), [])
        d.run(11000)
        self.assertIn("app t: start", d.log())

    def test_a_turn_without_end_is_ended(self):
        d = Device(self, builtin=app("while true do end"))
        self.assertEqual(d.run()["state"], "stopped")

    def test_calls_without_end_are_ended(self):
        d = Device(self, builtin=app("local c = weave.need('c') while true do c:now() end", needs={"c": "sys.clock"}))
        i = d.run()
        self.assertEqual((i["state"], i["why"]), ("stopped", "the app keeps making calls without a pause"))

    def test_a_call_that_does_not_fit_in_memory_is_an_answer_not_the_end(self):
        lua = "local s = weave.need('s') weave.log(s:show({background='black', elements={{kind='mask', bits=string.rep('x', 60000)}}}).error) weave.log('alive')"
        d = Device(self, mem=260 * KB, builtin=app(lua, needs={"s": "display.scene"}, heap_kb=200))
        i = d.run()
        log = d.log()
        self.assertEqual(i["state"], "running", (i, log))
        self.assertIn("app t: alive", log)


class TheStackOfTheTaskEnds(unittest.TestCase):
    """The task that runs the app has a small stack. Lua counts nested calls, not bytes: 200 of them fit in no such stack."""
    DEEP = {
        "a function called back by gsub": "local function f(n) return (string.gsub('x', 'x', function() return f(n + 1) end)) end f(0)",
        "pcall in pcall": "local function f(n) return pcall(f, n + 1) end weave.log(tostring(f(0))) local function g() return g() + 1 end g()",
        "coroutines in coroutines": "local function f() return coroutine.wrap(f)() end f()",
        "an __index function": "local t = setmetatable({}, {__index = function(t, k) return t[k + 1] end}) local x = t[1]",
        "a __tostring": "local t = setmetatable({}, {__tostring = function(t) return tostring(t) end}) local x = tostring(t)",
        "brackets in the source": "local x = " + "(" * 180 + "1" + ")" * 180,
        "a pattern": "weave.log(tostring(string.find(string.rep('a', 160), string.rep('a?', 150))))",
        "a sort in a sort": "local function s() table.sort({3, 2, 1}, function() s() return false end) end s()",
    }

    def test_an_app_that_goes_too_deep_is_ended_and_the_device_goes_on(self):
        for name, lua in self.DEEP.items():
            with self.subTest(name):
                d = Device(self, mem=2000 * KB, builtin=app(lua))
                i = d.run()
                if name not in ("a pattern", "brackets in the source"):     # these two may fit
                    self.assertEqual(i["state"], "stopped")
                    self.assertRegex(i["why"], "overflow|記憶體|(main.lua:2: ){5}")            # the position of every level comes first, and the sentence is cut
                d.click()
                d.run(100)

    def test_an_app_may_catch_it(self):
        lua = "local function f() return (string.gsub('x', 'x', f)) end local ok, e = pcall(f) weave.log(ok and 'ok' or e) weave.log('alive')"
        d = Device(self, mem=2000 * KB, builtin=app(lua))
        self.assertEqual(d.run()["state"], "running")
        self.assertIn("app t: alive", d.log())


class Calls(unittest.TestCase):
    def test_a_method_an_app_may_not_use(self):
        d = Device(self, builtin=app("weave.log(weave.need('f'):restart().error) weave.log(weave.need('f'):status().version or 'none')", needs={"f": "sys.firmware"}))
        d.run()
        log = d.log()
        self.assertIn("app t: not_supported: sys.firmware.restart", log)
        self.assertIn("app t: solo-test", log)

    def test_a_board_capability_without_a_driver_is_absent(self):
        d = Device(self, builtin=app("weave.log(tostring(weave.need('b')))", needs={"b": {"kind": "audio.tone", "optional": True}}))
        d.run()
        self.assertIn("app t: nil", d.log())

    def test_the_store_has_an_end_the_app_can_read(self):
        lua = "weave.log(weave.store.limit()) weave.log(tostring(weave.store.set('a', string.rep('x', 3000)))) weave.log(tostring(weave.store.set('a', string.rep('x', 1500))))"
        d = Device(self, builtin=app(lua))
        d.run()
        self.assertEqual([x for x in d.log() if x.startswith("app t: ") and "start" not in x], ["app t: 2048", "app t: false", "app t: true"])

    def test_a_module_of_the_app_and_its_settings(self):
        d = Device(self, builtin=app("weave.log(require('lib.x').hi .. weave.settings.who)", files={"lib/x.lua": "return {hi = 'hi '}"}, settings={"who": "you"}))
        d.run()
        self.assertIn("app t: hi you", d.log())


class Install(unittest.TestCase):
    A = staticmethod(lambda v="1", **k: app("weave.log('version %s')" % v, version=v, **k))

    def test_the_first_app_of_an_empty_device(self):
        d = Device(self, flash=FLASH)
        self.assertEqual(d.run()["state"], "empty")
        self.assertTrue(d.do("remote"))                          # nobody uses the screen: the Hub may
        self.assertEqual(d.call("list")["apps"], [])
        self.assertEqual(d.install(self.A()), {"ok": True, "queued": True})
        st = d.call("status")
        self.assertEqual((st["state"], st["op"], st["id"], st["error"], st["store"]), ("done", "install", "t", "", "internal"))
        self.assertEqual(d.run()["state"], "running")
        self.assertFalse(d.do("remote"))
        self.assertIn("app t: version 1", d.log())
        self.assertEqual(d.call("list")["apps"], [{"id": "t", "version": "1", "rev": "r1", "store": "internal", "prev": False, "system": False}])
        d.do("reboot")
        self.assertEqual(d.run()["state"], "running")

    def test_update_rollback_remove(self):
        d = Device(self, flash=FLASH)
        for v in ("1", "2", "3"):
            self.assertTrue(d.install(self.A(v), rev="r" + v)["ok"])
            d.run()
            self.assertIn("app t: version " + v, d.log())
        self.assertTrue(d.call("list")["apps"][0]["prev"])
        for v in ("2", "3"):                                      # back, and back again
            self.assertTrue(d.call("rollback", id="t")["ok"])
            d.run()
            self.assertIn("app t: version " + v, d.log())
            self.assertEqual(d.call("status")["state"], "done")
            self.assertEqual(d.call("list")["apps"][0]["rev"], "r" + v)
        self.assertTrue(d.call("remove", id="t")["ok"])
        self.assertEqual(d.run()["state"], "empty")
        self.assertEqual(d.call("list")["apps"], [])
        self.assertEqual(d.call("remove", id="t")["error"], "not_installed: no such app")

    def test_what_it_stored_goes_with_it(self):
        lua = "weave.log(weave.store.get('n') or 'none') weave.store.set('n', 7)"
        d = Device(self, flash=FLASH)
        d.install(app(lua))
        d.run()
        d.install(app(lua, version="2"))
        d.run()
        self.assertIn("app t: 7", d.log())
        d.call("remove", id="t")
        d.run()
        d.install(app(lua))
        d.run()
        self.assertIn("app t: none", d.log())

    def test_what_could_not_be_stored_is_tried_again_after_a_while(self):
        lua = "weave.log(weave.store.get('n') or 'none') weave.store.set('n', 7)"
        d = Device(self, flash=FLASH)
        d.install(app(lua))
        tries = d.do("full", 1)["tries"]
        d.run(5000)
        self.assertEqual(d.do("full", 0)["tries"], tries + 1)          # not at every turn
        self.assertIn("app t: could not save its store, trying again later", d.log())
        d.run(6000)
        self.assertEqual(d.do("full", 0)["tries"], tries + 2)
        d.do("reboot")
        d.run()
        self.assertIn("app t: 7", d.log())

    def test_another_app_waits_until_this_one_is_removed(self):
        d = Device(self, flash=FLASH)
        d.install(self.A())
        d.run()
        self.assertEqual(d.install(self.A(id="u"))["error"], "occupied: this device keeps one app; remove t first")
        self.assertEqual(d.run()["state"], "running")

    def test_an_app_this_device_cannot_run_is_refused_and_the_old_one_goes_on(self):
        d = Device(self, mem=250 * KB, flash=FLASH)
        d.install(self.A())
        d.run()
        for bad, word in ((self.A("2", heap_kb=900), "too_large: the app asks for 900 KB of memory, this device can give an app"), (self.A("2", needs={"c": "camera.still"}), "missing: the app needs camera.still")):
            r = d.install(bad)
            self.assertFalse(r["ok"])
            self.assertIn(word, r["error"])
            self.assertEqual((d.call("status")["state"], d.call("status")["error"]), ("failed", r["error"]))
            d.log()
            self.assertEqual(d.run()["state"], "running")
            self.assertIn("app t: version 1", d.log())

    def test_a_package_larger_than_the_flash(self):
        d = Device(self, flash=32 * KB)
        r = d.install(self.A(files={"big.lua": "-- " + "x" * 20000}))
        self.assertEqual(r["error"], "too_large: the package has 20 KB, this device has room for 12 KB")

    def test_a_wrong_byte(self):
        d = Device(self, flash=FLASH)
        d.begin(self.A())
        d.stream = d.stream[:-1] + b"!"
        self.assertEqual(d.send(1000)["error"], "bad_sha: main.lua")
        self.assertEqual(d.run()["state"], "empty")

    def test_a_list_of_files_given_twice_is_refused(self):
        """The sizes of both lists were added up while only the second list was kept: the bytes beyond its files were written behind the last one, over whatever the flash has there."""
        a = self.A(files={"big.lua": "-- " + "x" * 3000})
        files = {"app.cbor": app_manifest.manifest(a, a["files"], "r1"), **a["files"]}
        entries = [{"p": p, "n": len(b), "h": app_manifest.sha256_hex(b)} for p, b in files.items()]
        pairs = [("id", "t"), ("rev", "r1"), ("target", "internal"), ("perms", {}), ("files", entries), ("files", entries[:2])]
        raw = bytes([0xA0 + len(pairs)]) + b"".join(cbor.dumps(k) + cbor.dumps(v) for k, v in pairs)
        d = Device(self, flash=FLASH)
        r = d.do("call", "begin", raw.hex())
        self.assertEqual(r["rc"], 0)
        r = cbor.loads(bytes.fromhex(r["hex"]))
        self.assertEqual((r["ok"], r.get("error")), (False, "bad_args: files twice"))
        stream = b"".join(files.values())
        self.assertEqual(d.call("chunk", offset=0, data=stream[:1000])["error"], "not_started: begin first")
        self.assertEqual(d.run()["state"], "empty")

    def test_the_app_is_stopped_while_a_new_one_comes_and_goes_on_when_it_stops_coming(self):
        d = Device(self, flash=FLASH)
        d.install(self.A())
        d.run()
        self.assertTrue(d.begin(self.A("2"))["ok"])
        self.assertEqual(d.run()["state"], "installing")
        self.assertIn("busy", d.begin(self.A("2"))["error"])
        d.log()
        self.assertEqual(d.run(61000)["state"], "running")
        self.assertIn("app t: version 1", d.log())
        self.assertEqual(d.call("status")["state"], "failed")
        self.assertTrue(d.begin(self.A("2"))["ok"])
        self.assertTrue(d.call("abort")["ok"])
        self.assertEqual(d.run()["state"], "running")

    def test_power_lost_at_any_flash_operation_leaves_a_whole_app(self):
        d = Device(self, flash=FLASH)
        d.install(self.A("1"))
        d.run()
        seen = set()
        for n in range(40):
            d.do("cut", n)
            r = d.install(self.A("2", files={"pad.lua": "-- " + "x" * 9000}))
            d.do("reboot")
            d.log()
            self.assertEqual(d.run()["state"], "running", n)
            v = [x for x in d.log() if x.startswith("app t: version")]
            self.assertEqual(v, ["app t: version 2" if r["ok"] else "app t: version 1"], n)
            seen.add(v[0])
            if r["ok"]:
                break
        self.assertEqual(len(seen), 2)

    def test_the_app_in_the_firmware_is_listed_and_stays(self):
        d = Device(self, flash=FLASH, builtin=self.A("9"))
        self.assertEqual(d.run()["state"], "running")
        self.assertEqual(d.call("list")["apps"], [{"id": "t", "version": "9", "rev": "", "store": "builtin", "prev": False, "system": False}])
        self.assertIn("built-in", d.call("remove", id="t")["error"])

    def test_the_newer_of_the_firmware_and_the_flash_runs(self):
        d = Device(self, flash=FLASH, builtin=self.A("5"))
        d.run()
        for v, runs in (("6", "6"), ("4", "5")):
            d.log()
            d.install(self.A(v))
            d.run()
            self.assertIn("app t: version " + runs, d.log())

    def test_control_of_the_device_is_the_owners_choice(self):
        lua = "local r = weave.need('l'):set('green', true) weave.log(r.ok and 'on' or r.error)"
        for perms, word in ((None, "denied"), (AUTO, "app t: on")):
            with self.subTest(perms=perms):
                d = Device(self, flash=FLASH)
                self.assertTrue(d.install(app(lua, needs={"l": "actuator.led"}), perms=perms)["ok"])
                d.run()
                self.assertIn(word, " ".join(d.log()))


class TheEmbedTool(unittest.TestCase):
    def test_what_belongs_to_a_system_layer_is_refused_by_name(self):
        with tempfile.TemporaryDirectory(dir="/var/tmp") as t:
            t = Path(t)
            (t / "main.lua").write_text("")
            for extra, word in (('icon = "a.png"', "icon"), ('[settings.x]\nkind = "toggle"', "settings.x"), ('[needs.a]\nkind = "no.such"', "no.such"), ("heap_kb = -1", "heap_kb")):
                (t / "app.toml").write_text('id = "x"\nname = "X"\n' + extra)
                with self.subTest(extra), self.assertRaisesRegex(embed_app.AppError, word):
                    embed_app.load(t)


if __name__ == "__main__":
    unittest.main()
