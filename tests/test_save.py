"""What the user changes on the device, and what an app keeps, on a persistent store that refuses to write.

The driver (tests/c/save_test.c) is the real prov_settings.c, prov_widget.c and store.c. One rule for what the user changes: it is saved first and takes effect when it is saved, so that the device never shows a
value that is gone after a restart. One rule for what an app keeps: it counts as saved when it is written, and until then it is tried again.
"""
import json
import subprocess
import tomllib
import unittest

from contract import cbor
from tests.support import ROOT, build

VOL = 0


class Device:
    def __init__(self):
        self.proc = subprocess.Popen([str(build("build/fw/save-test"))], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)

    def __call__(self, line):
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        return json.loads(self.proc.stdout.readline())

    def close(self):
        self.proc.stdin.close()
        self.proc.stdout.close()
        return self.proc.wait(timeout=10)

    def call(self, what, method, **args):
        return cbor.loads(bytes.fromhex(self("call %s %s %s" % (what, method, cbor.dumps(args).hex()))["out"]))

    def state(self):
        return self("state")

    def kept(self):
        raw = self.state()["kept"]
        return cbor.loads(bytes.fromhex(raw)) if raw else None


class Saving(unittest.TestCase):
    def setUp(self):
        self.d = Device()
        self.addCleanup(self.d.close)

    def same_after_a_restart(self):
        """What the device shows now is what it shows after a restart."""
        now = self.d.state()
        self.d("boot")
        after = self.d.state()
        self.assertEqual((now["set"], now["home"]), (after["set"], after["home"]))
        return after


class WhatTheUserChanges(Saving):
    def test_a_system_setting_that_cannot_be_saved_does_not_change(self):
        before = self.d.state()["set"]
        self.d("store full")
        r = self.d.call("settings", "set", key="vol", value="調音量")
        self.assertFalse(r["ok"])
        self.assertIn("沒有改", r["error"])
        self.assertEqual(self.same_after_a_restart()["set"], before)

    def test_one_that_can_is_there_after_a_restart(self):
        self.assertTrue(self.d.call("settings", "set", key="vol", value="調音量")["ok"])
        self.assertEqual(self.same_after_a_restart()["set"][VOL], 1)

    def test_a_board_without_a_persistent_store_takes_it_until_the_restart_and_says_so(self):
        self.d("store none")
        self.d("boot")
        r = self.d.call("settings", "set", key="vol", value="調音量")
        self.assertFalse(r["ok"])
        self.assertIn("重開機會回到原來的值", r["error"])
        self.assertEqual(self.d.state()["set"][VOL], 1)
        self.assertTrue(self.d.call("widget", "place", app="sun", shown=False)["ok"])
        self.assertIn(["sun", False], self.d.state()["home"])

    def test_the_home_layout_does_not_change_when_it_cannot_be_saved(self):
        self.assertTrue(self.d.call("widget", "place", app="sun", shown=False)["ok"])
        self.assertTrue(self.d.call("widget", "place", app="todo", delta=-1)["ok"])
        before = self.d.state()["home"]
        self.assertEqual(before, [["todo", True], ["page", True], ["sun", False]])
        self.d("store full")
        for what, method, args in (("widget", "place", dict(app="page", shown=False)), ("widget", "place", dict(app="page", delta=-1)), ("widget", "reset", {}),
                                   ("settings", "app_home", dict(id="sun", shown=True))):
            with self.subTest(method=method, args=args):
                r = self.d.call(what, method, **args)
                self.assertFalse(r["ok"], r)
                self.assertIn("沒有改", r["error"])
                self.assertEqual(self.d.state()["home"], before)
        self.assertEqual(self.same_after_a_restart()["home"], before)

    def test_the_home_layout_that_was_saved(self):
        for method, args, home in (("place", dict(app="sun", delta=-1), [["page", True], ["sun", True], ["todo", True]]),
                                   ("place", dict(app="sun", delta=-1, shown=False), [["sun", False], ["page", True], ["todo", True]]),
                                   ("place", dict(app="page", delta=-1), [["sun", False], ["page", True], ["todo", True]]),
                                   ("reset", {}, [["page", True], ["todo", True], ["sun", True]])):
            with self.subTest(method=method, args=args):
                self.assertTrue(self.d.call("widget", method, **args)["ok"])
                self.assertEqual(self.d.state()["home"], home)
                self.same_after_a_restart()

    def test_an_app_that_is_not_on_the_home_is_still_told_apart(self):
        self.assertIn("no_widget", self.d.call("widget", "place", app="nobody", shown=True)["error"])

    def test_the_settings_of_an_app_are_not_reported_as_reset_when_they_are_still_there(self):
        self.assertTrue(self.d.call("settings", "app_set", id="todo", key="sort", value="b")["ok"])
        self.d("store full")
        r = self.d.call("settings", "app_reset", id="todo")
        self.assertFalse(r["ok"])
        self.assertEqual(self.d.call("settings", "app", id="todo")["items"][0]["value"], "b")
        self.d("store ok")
        for _ in range(2):                                        # the second time there is nothing to take away, which is no failure
            self.assertTrue(self.d.call("settings", "app_reset", id="todo")["ok"])
        self.assertEqual(self.d.call("settings", "app", id="todo")["items"][0]["value"], "a")


class ThePermissionsOfAnApp(Saving):
    KEYS = ["net", "notify", "control", "overlay", "mic", "speaker", "camera"]

    def rows(self, app):
        return self.d.call("settings", "app", id=app)["perms"]

    def test_every_class_an_app_asks_for_has_a_row_that_can_be_changed(self):
        rows = self.rows("todo")
        self.assertEqual([r["key"] for r in rows], self.KEYS)
        for r in rows:
            self.assertEqual((r["value"], r["options"]), ("先問我", ["自動", "先問我", "不允許"]))
        for key in self.KEYS:
            self.assertTrue(self.d.call("settings", "app_perm", id="todo", key=key, value="不允許")["ok"])
        self.d("boot")
        self.assertEqual({r["value"] for r in self.rows("todo")}, {"不允許"})

    def test_a_system_app_shows_every_class_it_uses_too(self):
        self.assertEqual([(r["label"], r["value"]) for r in self.rows("page")], [(r["label"], "自動") for r in self.rows("todo")])

    def test_an_app_that_only_draws_has_the_three_rows_every_app_has(self):
        self.assertEqual([(r["label"], r["value"]) for r in self.rows("sun")], [(w, "用不到") for w in ("連網路", "發通知", "控制其他裝置")])

    def test_the_words_are_those_of_the_contract_where_it_has_the_same_class(self):
        words = tomllib.loads((ROOT / "contract" / "capabilities.toml").read_text(encoding="utf-8"))["permissions"]
        label = {r["key"]: r["label"] for r in self.rows("todo")}
        for key in ("overlay", "mic", "speaker", "camera"):
            self.assertEqual(label[key], words[key])

    def test_a_wrong_key_is_answered_with_every_right_one(self):
        self.assertTrue(self.d.call("settings", "app_perm", id="todo", key="cam", value="自動")["error"].endswith("、".join(self.KEYS)))

    def test_a_permission_that_cannot_be_saved_does_not_change(self):
        self.d("store full")
        self.assertIn("沒有改", self.d.call("settings", "app_perm", id="todo", key="mic", value="自動")["error"])
        self.assertEqual({r["value"] for r in self.rows("todo")}, {"先問我"})


class WhatAnAppKeeps(Saving):
    def test_a_store_that_could_not_be_saved_is_tried_again_and_not_all_the_time(self):
        self.d("store full")
        self.d("keep n 07")
        self.d("turn")
        self.assertEqual((self.d.kept(), self.d.state()["tries"]), (None, 1))
        for _ in range(5):
            self.d("turn")
        st = self.d.state()
        self.assertEqual(st["tries"], 1)
        self.assertGreater(st["sleep"], 0)                        # the ui task wakes for the next try: the app itself may not have another event for hours
        self.d("store ok")
        self.d("wait %d" % st["sleep"])
        self.assertEqual(self.d.state()["sleep"], 0)
        self.d("turn")
        st = self.d.state()
        self.assertEqual((self.d.kept(), st["sleep"]), ({"n": 7}, -1))
        self.d("turn")
        self.assertEqual(self.d.state()["tries"], st["tries"])    # saved: nothing more to write

    def test_the_last_try_does_not_wait(self):
        self.d("store full")
        self.d("keep n 07")
        self.d("turn")
        self.d("store ok")
        self.d("stop")
        self.assertEqual(self.d.kept(), {"n": 7})

    def test_the_retry_time_goes_round_with_the_clock(self):
        self.d("wait %d" % (2 ** 32 - 1000 - 5000))
        self.d("store full")
        self.d("keep n 07")
        self.d("turn")
        self.d("wait 6000")                                       # the 32 bit clock went round
        self.d("turn")
        self.assertEqual(self.d.state()["tries"], 1)
        self.d("store ok")
        self.d("wait 5000")
        self.d("turn")
        self.assertEqual(self.d.kept(), {"n": 7})


class ARecordThatCannotBeRead(Saving):
    """Metalio, 2026-12-23: an app stopped at every start with "data truncated". The read of its store had broken after some bytes: they lay in the buffer, with the length of the empty map that was there before."""

    STORE = {"list": ["entry %d" % i for i in range(400)], "n": 7}

    def started(self):
        r = self.d("started")
        return cbor.loads(bytes.fromhex(r["store"])), [x for x in r["log"].split("|") if x]

    def record(self, key, value):
        self.d("record %s %s" % (key, (value if isinstance(value, bytes) else cbor.dumps(value)).hex()))

    def test_an_app_whose_store_cannot_be_read_starts_with_an_empty_one_and_the_log_says_so(self):
        for name, value, spoil in (("the read breaks", self.STORE, True), ("too large", {"x": b"x" * 17000}, False), ("half of it was written", cbor.dumps(self.STORE)[:2048], False), ("not a map", b"\xff" * 4096, False)):
            with self.subTest(name):
                self.record("store.todo", value)
                if spoil:
                    self.d("spoil store.todo")
                self.d("boot")
                store, log = self.started()
                self.assertEqual(store, {})
                self.assertEqual(len([x for x in log if "store.todo" in x]), 1, log)

    def test_what_the_app_keeps_from_then_on_is_saved(self):
        self.record("store.todo", self.STORE)
        self.d("spoil store.todo")
        self.d("boot")
        self.d("keep n 08")
        self.d("turn")
        self.assertEqual(self.d.kept(), {"n": 8})
        self.d("boot")
        self.assertEqual(self.started()[0], {"n": 8})

    def test_a_store_that_is_not_there_or_is_whole_is_nothing_to_report(self):
        self.d("boot")
        self.assertEqual(self.started(), ({}, []))
        self.record("store.todo", self.STORE)
        self.d("boot")
        self.assertEqual(self.started(), (self.STORE, []))

    def test_the_other_records_of_the_system_are_reported_too(self):
        """Settings, layout: the defaults, as before, and the log says why."""
        for name in ("set.sys.set", "w/_layout"):
            self.record(name, {"x": 1})
            self.d("spoil %s" % name)
        self.d("boot")
        log = self.started()[1]
        for name in ("set.sys.set", "w/_layout"):
            self.assertTrue(any(name in x for x in log), (name, log))

    def test_there_is_one_place_that_reads(self):
        """ew_kv_get (store.c) looks at the result for everybody; a second reader is a second chance to forget it."""
        for f in sorted((ROOT / "firmware/ew_system").rglob("*.c")):
            n = f.read_text(encoding="utf-8").count("p.kv_get(")
            self.assertEqual(n, 1 if f.name == "store.c" else 0, f.name)


if __name__ == "__main__":
    unittest.main()
