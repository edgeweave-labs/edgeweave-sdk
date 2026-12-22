"""The installer of the device (firmware/ew_system/install.c) when the power goes, or a storage refuses to write, at any step.

The driver (tests/c/install_test.c) is the real install.c, appcat.c and app_package.c on two storages in memory. Every test here takes one action (a first install, an update, a rollback, a removal), stops it at
every single change of a storage there is, starts the device again, and looks at what is there: an app is whole (all its files, byte for byte) or it is not there, what the Hub was told is what happened, and
nothing of the installer's own is left lying about. The start after the cut is cut at every step as well.
"""
import json
import subprocess
import unittest

from contract import cbor
from runtime import app_manifest
from tests.support import build

SD, INTERNAL = 0, 1
MARKS = (".new", ".ready", ".swap", ".gone")


def package(app_id, version, files=2):
    """The files of an app as they are sent: the manifest first, as the platform's packer does."""
    body = {"main.lua": b"print('%s')\n" % version.encode(), "lib/a.lua": b"return '%s'\n" % version.encode()}
    body.update({"f%d.lua" % i: b"-- %d of %s\n" % (i, version.encode()) for i in range(files - 2)})
    app = {"spec": {"id": app_id, "needs": {}, "decls": {}, "settings": {}, "version": version, "ui": {"chrome": "full"}}, "name": app_id, "mark": "N", "order": 1, "system": False, "hidden": False, "heap_kb": 0}
    return {"app.cbor": app_manifest.manifest(app, body, "rev-" + version), **body}


class Device:
    def __init__(self):
        self.proc = subprocess.Popen([str(build("build/fw/install-test"))], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def __call__(self, line):
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        return json.loads(self.proc.stdout.readline())

    def close(self):
        self.proc.stdin.close()
        self.proc.stdout.close()
        return self.proc.wait(timeout=10)

    def call(self, method, args=None):
        """The reply of sys.install.<method>; None = the power went."""
        r = self("call %s %s" % (method, cbor.dumps(args).hex() if args is not None else "-"))
        return None if "off" in r else cbor.loads(bytes.fromhex(r["out"]))

    def put(self, store, folder, files):
        for path, data in files.items():
            self("file %d apps/%s/%s %s" % (store, folder, path, data.hex()))

    def folders(self, store):
        """{folder in apps/: {path: bytes}}"""
        out = {}
        for path, data in self("ls %d" % store).items():
            parts = path.split("/", 2)
            if len(parts) > 1:
                out.setdefault(parts[1], {})
                if len(parts) == 3 and data is not None:
                    out[parts[1]][parts[2]] = bytes.fromhex(data)
        return out


def begin(d, app_id, files, target="sd"):
    return d.call("begin", {"id": app_id, "target": target, "files": [{"p": p, "n": len(b), "h": app_manifest.sha256_hex(b)} for p, b in files.items()]})


def install(d, app_id, files, target="sd"):
    """The whole conversation of the Hub, and the turn of the ui task. Returns what the Hub knows: None = the power went before the device said yes to the commit, "confirmed" = after it, else the final status."""
    if begin(d, app_id, files, target) is None:
        return None
    if d.call("chunk", {"offset": 0, "data": b"".join(files.values())}) is None:
        return None
    r = d.call("commit")
    if r is None:
        return None
    if "off" in d("step"):
        return "confirmed" if r["ok"] else None
    return d.call("status")


def ask(d, op, app_id):
    if d("ask %s %s" % (op, app_id))["rc"] != 0 or "off" in d("step"):
        return None
    return d.call("status")


V1, V2, V3 = (package("notes", v) for v in ("1.0", "2.0", "3.0"))
OTHER = package("other", "1.0")


class Case(unittest.TestCase):
    def setUp(self):
        self.d = Device()
        self.addCleanup(lambda: self.assertEqual(self.d.close(), 0))

    def lay(self, *folders):
        """The storages before the action: (store, folder, files). There is always another app, and a folder of the owner that only looks like one of ours."""
        self.d("cut -1")
        self.d("fail -1 0")
        self.d("wipe")
        for store in (SD, INTERNAL):
            self.d("dir %d apps" % store)
        self.d.put(SD, "other", OTHER)
        self.d("file %d apps/My.files.new/list 00" % SD)
        for store, folder, files in folders:
            self.d.put(store, folder, files)

    def seen(self):
        """What there is of the app, after checking what must hold in any case: {(store, "" or ".prev"): the version}"""
        found, names = {}, {id(f): v for f, v in ((V1, "1.0"), (V2, "2.0"), (V3, "3.0"))}
        for store in (SD, INTERNAL):
            now = self.d.folders(store)
            if store == SD:
                self.assertEqual(now.pop("other"), OTHER)
                self.assertEqual(now.pop("My.files.new"), {"list": b"\0"})
            for name, files in now.items():
                self.assertFalse(name.endswith(MARKS), (name, sorted(files)))
                self.assertIn(name, ("notes", "notes.prev"))
                whole = [v for f, v in ((V1, "1.0"), (V2, "2.0"), (V3, "3.0")) if f == files]
                self.assertEqual(len(whole), 1, "%s is not a whole app: %s" % (name, sorted(files)))
                found[store, name[len("notes"):]] = whole[0]
            if (store, ".prev") in found:
                self.assertIn((store, ""), found, "a previous version without the app")
        apps = self.d("apps")
        self.assertIn("other", apps)
        if "notes" in apps:
            store, version, prev = apps["notes"]
            self.assertEqual((found[store, ""], (store, ".prev") in found), (version, bool(prev)))
        else:
            self.assertEqual(found, {})
        return found

    def every_cut(self, before, action, check):
        """`action` with the power cut at every change; then the start, itself cut at every change; then a start that is not. check(what the Hub knows, what there is) after each."""
        d, k = self.d, 0
        while True:
            told, whole, j = None, False, 0
            while True:
                self.lay(*before)
                d("boot")
                d("cut %d" % k)
                told = action(d)
                whole = d("changes")["changes"] <= k
                d("cut %d" % (j if not whole else -1))
                again = "off" in d("boot")
                d("cut -1")
                d("boot")
                with self.subTest(cut=k, start_cut=j if again else None):
                    check(told, self.seen())
                if not again:
                    break
                j += 1
            if whole:
                self.assertGreater(k, 2)
                return
            k += 1


class ThePowerGoes(Case):
    def test_a_first_install(self):
        def check(told, found):
            self.assertEqual(found, {(SD, ""): "1.0"} if told else {})
        self.every_cut([], lambda d: install(d, "notes", V1), check)

    def test_an_update(self):
        def check(told, found):
            self.assertEqual(found, {(SD, ""): "2.0", (SD, ".prev"): "1.0"} if told else {(SD, ""): "1.0"})
        self.every_cut([(SD, "notes", V1)], lambda d: install(d, "notes", V2), check)

    def test_an_update_of_an_app_with_a_previous_version(self):
        def check(told, found):
            self.assertEqual(found, {(SD, ""): "3.0", (SD, ".prev"): "2.0"} if told else {(SD, ""): "2.0", (SD, ".prev"): "1.0"})
        self.every_cut([(SD, "notes", V2), (SD, "notes.prev", V1)], lambda d: install(d, "notes", V3), check)

    def test_an_update_that_moves_to_the_other_storage(self):
        def check(told, found):
            if not told:
                self.assertEqual(found, {(SD, ""): "1.0"})
            else:
                self.assertEqual(found.pop((INTERNAL, "")), "2.0")
                self.assertIn(found, ({}, {(SD, ""): "1.0"}))            # the copy on the card is whole or gone; the catalogue takes the newer one
        self.every_cut([(SD, "notes", V1)], lambda d: install(d, "notes", V2, "internal"), check)

    def test_a_rollback(self):
        old, new = {(SD, ""): "1.0", (SD, ".prev"): "2.0"}, {(SD, ""): "2.0", (SD, ".prev"): "1.0"}

        def check(told, found):
            self.assertIn(found, (old,) if told else (old, new))
        self.every_cut([(SD, "notes", V2), (SD, "notes.prev", V1)], lambda d: ask(d, "rollback", "notes"), check)

    def test_a_removal(self):
        def check(told, found):
            self.assertIn(found, ({},) if told else ({}, {(SD, ""): "2.0"}, {(SD, ""): "2.0", (SD, ".prev"): "1.0"}))
        self.every_cut([(SD, "notes", V2), (SD, "notes.prev", V1)], lambda d: ask(d, "remove", "notes"), check)


class AStorageThatDoesNotWrite(Case):
    """One change of the storage fails, or every change from one on (a card that has become read only)."""

    def every_failure(self, before, action, check):
        d = self.d
        for n in (1, 1000):
            k = 0
            while True:
                self.lay(*before)
                d("boot")
                d("fail %d %d" % (k, n))
                told = action(d)
                hit = d("changes")["changes"] > k
                now = self.whole()
                d("fail -1 0")
                d("boot")
                with self.subTest(fails_from=k, how_many=n):
                    check(told, now, self.seen(), n)
                if not hit:
                    break
                k += 1
            self.assertGreater(k, 2)

    def whole(self):
        """The version of the app the catalogue has at this moment; its files are all there."""
        a = self.d("apps").get("notes")
        if a is None or "notes" not in self.d.folders(a[0]):
            self.assertIsNone(a, "the catalogue has an app that is not there")
            return None
        files = self.d.folders(a[0])["notes"]
        self.assertIn(files, (V1, V2))
        return "1.0" if files == V1 else "2.0"

    def test_an_app_is_removed_or_it_says_that_it_is_not(self):
        def check(told, now, after, n):
            if told["state"] == "done":
                self.assertEqual((now, after), (None, {}))
            else:
                self.assertEqual((told["state"], told["error"].split(":")[0], now, after[SD, ""]), ("failed", "write_failed", "2.0", "2.0"))
        self.every_failure([(SD, "notes", V2), (SD, "notes.prev", V1)], lambda d: ask(d, "remove", "notes"), check)

    def test_its_data_goes_with_it_and_not_before(self):
        for k in range(12):
            self.lay((SD, "notes", V2), (SD, "notes.prev", V1))
            self.d("boot")
            self.d("fail %d 1000" % k)
            self.d("ask remove notes")
            r = self.d("step")
            self.assertEqual(r["dropped"], 1 if self.d.call("status")["state"] == "done" else 0)
            self.assertNotIn("notes" if r["dropped"] else "", self.d("apps"))
            self.assertIn("沒有移除" if not r["dropped"] else "已移除", r["notice"])

    def test_an_update_says_what_happened(self):
        def check(told, now, after, n):
            if told["state"] == "done":
                self.assertEqual((now, after[SD, ""]), ("2.0", "2.0"))
            elif n == 1:
                self.assertEqual((told["state"], now, after[SD, ""]), ("failed", "1.0", "1.0"))
            else:                                            # nothing can be written any more, not even to put the old one back: the start does it
                self.assertEqual(told["state"], "failed")
                self.assertIn(now, ("1.0", None))
                self.assertIn(after[SD, ""], ("1.0", "2.0"))
        self.every_failure([(SD, "notes", V1)], lambda d: install(d, "notes", V2), check)

    def test_a_rollback_says_what_happened(self):
        def check(told, now, after, n):
            if told["state"] == "done":
                self.assertEqual((now, after[SD, ""]), ("1.0", "1.0"))
            elif n == 1:
                self.assertEqual((told["state"], now, after[SD, ""]), ("failed", "2.0", "2.0"))
            else:
                self.assertIn(now, ("2.0", None))
                self.assertEqual(after[SD, ""], "2.0")
        self.every_failure([(SD, "notes", V2), (SD, "notes.prev", V1)], lambda d: ask(d, "rollback", "notes"), check)


class TheStartAfterACut(Case):
    def test_everything_arrived_but_nobody_confirmed_it(self):
        """The manifest is the first file that is sent: that it is there says nothing."""
        for files in (V1, {k: v for k, v in V1.items() if k != "main.lua"}, {}):
            self.lay((SD, "notes.new", files))
            self.d("boot")
            self.assertEqual(self.seen(), {})

    def test_an_app_that_an_older_firmware_installed_stays(self):
        """It has no mark of any kind: only what the installer left behind is looked at."""
        self.lay((SD, "notes", V2), (SD, "notes.prev", V1))
        self.d("boot")
        self.assertEqual(self.seen(), {(SD, ""): "2.0", (SD, ".prev"): "1.0"})
        self.lay((INTERNAL, "notes", V1))
        self.d("boot")
        self.assertEqual(self.seen(), {(INTERNAL, ""): "1.0"})

    def test_an_older_firmware_was_cut_between_its_two_renames(self):
        """It had no mark for a confirmed one, so the new version is not known to be whole: the one from before comes back."""
        self.lay((SD, "notes.prev", V1), (SD, "notes.new", V2))
        self.d("boot")
        self.assertEqual(self.seen(), {(SD, ""): "1.0"})

    def test_the_place_in_the_folder_does_not_matter(self):
        """More apps, and more leftovers, than one look at the folder holds."""
        self.d("wipe")
        others = {"app%02d" % i: package("app%02d" % i, "1.0") for i in range(20)}
        for name, files in others.items():
            self.d.put(SD, name, files)
        for i in range(20):
            self.d.put(SD, "gone%02d.new" % i, {"app.cbor": b"x"})
            self.d.put(SD, "back%02d.ready" % i, package("back%02d" % i, "2.0"))
        self.d("boot")
        self.assertEqual(self.d.folders(SD), {**others, **{"back%02d" % i: package("back%02d" % i, "2.0") for i in range(20)}})


class SomebodyElseAsks(Case):
    """The settings page removes or rolls back an app while the Hub sends another one."""

    def test_what_arrived_whole_is_still_an_install_in_progress(self):
        self.lay((SD, "other2", package("other2", "1.0")))
        self.d("boot")
        begin(self.d, "notes", V1)
        self.assertTrue(self.d.call("chunk", {"offset": 0, "data": b"".join(V1.values())})["ok"])
        r = self.d("ask remove other")
        self.assertEqual((r["rc"], r["error"].split(":")[0]), (-1, "busy"))
        self.assertTrue(self.d.call("commit")["ok"])
        self.d("step")
        self.assertEqual(self.d.call("status")["state"], "done")

    def test_a_sender_that_went_away_does_not_block_the_page(self):
        for part in (b"".join(V1.values()), b"".join(V1.values())[:10]):
            self.lay((SD, "zap", package("zap", "1.0")))
            self.d("boot")
            begin(self.d, "notes", V1)
            self.d.call("chunk", {"offset": 0, "data": part})
            self.d("wait 61000")
            self.assertEqual(self.d("ask remove zap")["rc"], 0)
            self.d("step")
            self.assertEqual((self.d.call("status")["state"], self.d.call("status")["id"]), ("done", "zap"))
            self.assertEqual(self.seen(), {})                                # and what it had sent is gone


if __name__ == "__main__":
    unittest.main()
