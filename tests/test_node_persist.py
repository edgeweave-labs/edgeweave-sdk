"""The picture of the panel in node_core: the baseline in RAM, the deferred store, the marker that survives a power loss.

Driven through build/fw/node-persist-test (tests/c/node_persist_test.c): the real node_core on a fake platform, the SDK's own 96x64 monochrome board
(tests/fixtures/boards/test-epaper-mono.toml), a flash store that outlives the node ("boot" makes a new node on top of it, like a reboot).

What the tests pin down (each of them fails on the old code, where every present read the picture back from flash, wrote it before the panel moved, and saved the state every round):
- a present neither reads nor writes the picture in flash; the diff and the ghost accounting use the packed frame in RAM;
- after a flush the baseline in RAM is byte for byte what the store holds, and the slow write runs without the node lock;
- the marker "the store is behind the panel" is on flash before the panel changes, once per burst; a boot that finds it does a full refresh and counts the ghost debt as high;
- the state blob is written only when it changed.
"""
import json
import subprocess
import sys
import tomllib
import unittest

from contract import cbor
from tests.support import ROOT, build

sys.path.insert(0, str(ROOT / "firmware" / "tools"))
import board_build  # noqa: E402

DRIVER = "build/fw/node-persist-test"

BLANK = {"background": "white", "elements": []}


def rect(x, y, w, h):
    return {"background": "white", "elements": [{"kind": "rect", "x": x, "y": y, "w": w, "h": h, "color": "black", "filled": True}]}


def hexargs(scene, **extra):
    return cbor.dumps(dict({"scene": scene}, **extra)).hex()


class Node:
    """One node-persist-test process; every command answers with the JSON lines it produced (the last one is the answer)."""

    def __init__(self, driver=DRIVER):
        self.proc = subprocess.Popen([str(build(driver))], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def ask(self, line, until):
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        events = []
        while True:
            row = self.proc.stdout.readline()
            if not row:
                raise RuntimeError("node-persist-test ended (%s)" % self.proc.poll())
            e = json.loads(row)
            events.append(e)
            if e["event"] == until:
                return events

    def show(self, scene, **extra):
        return self.ask("show " + hexargs(scene, **extra), "show")

    def flush(self):
        return self.ask("flush", "flush")[-1]

    def store(self):
        return self.ask("store", "store")[-1]

    def boot(self):
        return self.ask("boot", "boot")

    def close(self):
        try:
            self.proc.stdin.write("quit\n")
            self.proc.stdin.close()
        except BrokenPipeError:
            pass
        self.proc.wait(5)
        self.proc.stdout.close()


def kinds(events, name):
    return [e for e in events if e["event"] == name]


def puts(events, key):
    return [e for e in events if e["event"] == "put" and e["key"] == key]


class Base(unittest.TestCase):
    def setUp(self):
        self.node = Node()
        self.addCleanup(self.node.close)


class APresentDoesNotTouchThePictureInFlash(Base):
    def test_present_after_present_reads_and_writes_no_picture(self):
        n = self.node
        n.show(rect(10, 10, 30, 20))                 # the first picture of a blank panel
        s0 = n.store()
        ev = n.show(rect(10, 10, 30, 24))            # a small change: a partial refresh from the baseline in RAM
        ev += n.show(rect(10, 10, 30, 28))
        s1 = n.store()
        self.assertEqual(s1["puts_fb"], 0, "no write of the picture on the way to the panel")
        self.assertEqual(s1["gets_fb"], s0["gets_fb"], "no read of the picture back from flash: the baseline is in RAM")
        self.assertEqual([p["partial"] for p in kinds(ev, "present")], [1, 1])
        first = kinds(ev, "present")[0]["rect"]
        self.assertLess(first[2] * first[3], 96 * 64 // 2, "only the changed outline is driven")

    def test_the_diff_uses_the_frame_in_ram_so_an_unchanged_picture_is_not_refreshed(self):
        n = self.node
        n.show(rect(5, 5, 20, 10))
        before = n.store()["presents"]
        n.show(rect(5, 5, 20, 10))
        self.assertEqual(n.store()["presents"], before, "the same picture: the panel does not move")

    def test_the_state_blob_is_written_only_when_it_changed(self):
        n = self.node
        for i in range(5):
            n.show(rect(5 + i, 5, 20, 10))
        # the state is saved after every local show; the same bytes are written once, not five times
        self.assertLessEqual(n.store()["puts_state"], 1)

    def test_a_board_without_room_for_the_baseline_refreshes_in_full_and_stores_nothing(self):
        n = self.node
        n.proc.stdin.write("no_room\n")
        n.boot()
        ev = n.show(rect(5, 5, 20, 10))
        ev += n.show(rect(5, 5, 20, 14))
        self.assertEqual([p["partial"] for p in kinds(ev, "present")], [0, 0])
        self.assertEqual(n.flush()["rc"], 0)
        self.assertEqual(n.store()["puts_fb"], 0)


class TheMarkerIsOnFlashBeforeThePanelMoves(Base):
    def test_the_marker_is_written_before_the_first_refresh_and_only_once_per_burst(self):
        n = self.node
        ev = n.show(rect(5, 5, 20, 10))
        ev += n.show(rect(5, 5, 20, 14))
        ev += n.show(rect(5, 5, 20, 18))
        order = [e["event"] + (":" + e["key"] if e["event"] == "put" else "") for e in ev if e["event"] in ("put", "present")]
        self.assertEqual(order.count("put:fbmark"), 1)
        self.assertLess(order.index("put:fbmark"), order.index("present"), "the marker first, then the panel")
        self.assertTrue(all(p["marker_on_flash"] == 1 for p in kinds(ev, "present")))

    def test_a_flush_clears_the_marker_and_the_next_burst_writes_it_again(self):
        n = self.node
        n.show(rect(5, 5, 20, 10))
        self.assertEqual(n.store()["mark"], 1)
        self.assertEqual(n.flush()["rc"], 0)
        self.assertEqual(n.store()["mark"], 0)
        ev = n.show(rect(5, 5, 20, 14))
        self.assertEqual(len(puts(ev, "fbmark")), 1)
        self.assertEqual(n.store()["mark"], 1)


class TheFlush(Base):
    def test_the_baseline_in_ram_is_what_the_store_holds_after_a_flush(self):
        n = self.node
        n.show(rect(5, 5, 40, 30))
        n.show(rect(20, 20, 40, 30))                 # a partial refresh: the ledger has debt too
        self.assertTrue(n.store()["pending"])
        self.assertEqual(n.flush()["rc"], 0)
        c = n.ask("compare", "compare")[-1]
        self.assertEqual((c["base_equals_store"], c["ledger_equals_store"]), (1, 1))
        s = n.store()
        self.assertEqual(s["fb_len"], s["packed"] + 24 * 2)         # 768 bytes of picture + 24 tiles of 2 bytes
        self.assertEqual((s["puts_fb"], s["pending"]), (1, 0))

    def test_a_flush_with_nothing_new_writes_nothing(self):
        n = self.node
        n.show(rect(5, 5, 40, 30))
        n.flush()
        before = n.store()["puts_fb"]
        self.assertEqual(n.flush()["rc"], 0)
        self.assertEqual(n.store()["puts_fb"], before)

    def test_the_slow_write_runs_without_the_node_lock(self):
        n = self.node
        n.show(rect(5, 5, 40, 30))
        ev = n.ask("flush", "flush")
        self.assertEqual([p["lock_depth"] for p in puts(ev, "fb")], [0])

    def test_a_refusing_store_keeps_the_flush_pending_and_the_marker_set(self):
        n = self.node
        n.show(rect(5, 5, 40, 30))
        n.proc.stdin.write("fail_fb 1\n")
        r = n.flush()
        self.assertEqual((r["rc"], r["pending"]), (-1, 1))
        self.assertEqual(n.store()["mark"], 1)
        r = n.flush()
        self.assertEqual((r["rc"], r["pending"]), (0, 0))
        self.assertEqual(n.store()["mark"], 0)

    def test_a_refresh_that_runs_during_the_write_leaves_the_flush_pending_and_the_marker_set(self):
        n = self.node
        n.show(rect(5, 5, 40, 30))
        n.proc.stdin.write("hook_show %s\n" % hexargs(rect(30, 30, 40, 20)))
        r = n.flush()
        self.assertEqual(r["rc"], 0)
        self.assertEqual(r["pending"], 1, "the store is behind again: a present ran while it was written")
        self.assertEqual(n.store()["mark"], 1)
        self.assertEqual(n.flush()["pending"], 0)
        self.assertEqual(n.store()["mark"], 0)
        c = n.ask("compare", "compare")[-1]
        self.assertEqual((c["base_equals_store"], c["ledger_equals_store"]), (1, 1))

    def test_a_deep_sleep_flushes_first(self):
        n = self.node
        n.show(rect(5, 5, 40, 30))
        ev = n.ask("cycle", "cycle")
        order = [e["event"] + (":" + e["key"] if e["event"] == "put" else "") for e in ev if e["event"] in ("put", "deep_sleep")]
        self.assertIn("put:fb", order)
        self.assertLess(order.index("put:fb"), order.index("deep_sleep"))
        self.assertEqual(n.store()["pending"], 0)


class AfterAReboot(Base):
    def test_a_flushed_picture_is_the_baseline_of_the_next_boot(self):
        n = self.node
        n.show(rect(5, 5, 40, 30))
        n.flush()
        n.boot()
        ev = n.show(rect(5, 5, 40, 34))
        pr = kinds(ev, "present")
        self.assertEqual([p["partial"] for p in pr], [1], "restored from the store: a small change is a partial refresh")

    def test_a_boot_after_a_power_loss_in_the_refresh_does_a_full_refresh_and_counts_the_debt_as_high(self):
        n = self.node
        n.show(rect(5, 5, 40, 30))
        n.flush()                                    # the store is the panel, the marker is clear
        n.show(rect(30, 30, 40, 30))                 # the marker is written, the panel starts to change ... the power fails
        ev = n.ask("boot_at_present", "boot")
        self.assertEqual(kinds(ev, "boot")[0]["from_present"], 1)
        s = n.show(rect(30, 30, 40, 34))
        self.assertEqual([p["partial"] for p in kinds(s, "present")], [0], "the stored picture was not the panel: full")

    def test_the_boot_log_says_why_the_first_refresh_is_a_full_one(self):
        n = self.node
        n.show(rect(5, 5, 40, 30))
        n.flush()
        n.show(rect(30, 30, 40, 30))
        n.ask("boot_at_present", "boot")
        ev = n.show(rect(31, 31, 40, 30))
        self.assertTrue(any("behind the panel" in e["line"] for e in kinds(ev, "log")))

    def test_the_ledger_is_high_debt_after_a_power_loss_and_zero_after_the_full_refresh(self):
        n = self.node
        n.show(rect(5, 5, 40, 30))
        n.flush()
        n.show(rect(30, 30, 40, 30))
        n.ask("boot_at_present", "boot")
        n.ask("restore", "restore")                  # the first call after a boot restores the picture
        self.assertEqual(n.ask("ghost", "ghost")[-1]["max"], 0xFFFF)     # the path of "a picture without a ledger"
        n.show(rect(31, 31, 40, 30))                                      # the full refresh washes it
        self.assertEqual(n.ask("ghost", "ghost")[-1]["max"], 0)

    def test_a_power_loss_with_a_clear_marker_keeps_the_partial_refresh_and_the_ledger(self):
        n = self.node
        n.show(rect(5, 5, 40, 30))
        n.show(rect(10, 10, 40, 30))                 # partial: debt in the ledger
        n.flush()
        debt = n.ask("ghost", "ghost")[-1]["max"]
        self.assertGreater(debt, 0)
        n.boot()
        n.ask("restore", "restore")
        self.assertEqual(n.ask("ghost", "ghost")[-1]["max"], debt)

    def test_the_forced_full_refresh_survives_a_second_boot_before_any_refresh(self):
        n = self.node
        n.show(rect(5, 5, 40, 30))
        n.flush()
        n.show(rect(30, 30, 40, 30))
        n.ask("boot_at_present", "boot")             # first boot after the loss: nothing is shown yet
        n.ask("cycle", "cycle")                      # a round that fails: the state is saved, the panel is untouched
        s = n.show(rect(31, 31, 40, 30))
        self.assertEqual([p["partial"] for p in kinds(s, "present")], [0])


class AWholePageRefreshAtOnceIsABaselineToo(Base):
    """present_full is what the hold of a sleeping screen does: the picture goes to the panel without waiting for the end of the round. The baseline is "what the panel shows",
    so it moves with every refresh, whichever code path made it."""

    def test_a_partial_refresh_after_it_is_compared_with_the_new_picture(self):
        n = self.node
        n.ask("full_draw 5 5 40 30", "full_draw")                 # the panel now shows a black block (a full refresh); the store has never seen it
        ev = n.show(rect(5, 5, 40, 34))                            # the same block, 4 rows taller
        pr = kinds(ev, "present")
        self.assertEqual([p["partial"] for p in pr], [1])
        self.assertLessEqual(pr[0]["rect"][3], 8, "only the new rows are driven; against the old (blank) baseline it would be the whole block")

    def test_it_pays_the_ghost_debt_of_the_page_and_marks_the_store_as_behind(self):
        n = self.node
        n.show(rect(5, 5, 40, 30))
        n.show(rect(10, 10, 40, 30))                               # partial: some debt
        self.assertGreater(n.ask("ghost", "ghost")[-1]["max"], 0)
        n.flush()
        ev = n.ask("full_draw 0 0 10 10", "full_draw")
        self.assertEqual(n.ask("ghost", "ghost")[-1]["max"], 0, "a whole-page refresh washes the page")
        self.assertEqual(len(puts(ev, "fbmark")), 1)
        self.assertEqual(n.store()["mark"], 1)
        self.assertTrue(n.store()["pending"])
        self.assertEqual(n.flush()["rc"], 0)
        c = n.ask("compare", "compare")[-1]
        self.assertEqual((c["base_equals_store"], c["ledger_equals_store"]), (1, 1))


class ADeepSleepIsAReboot(Base):
    """A deep sleep loses the PSRAM, the baseline with it. The first round after the wake restores it from the store before anything is shown (fb_restore), so a board that wakes up,
    refreshes once and sleeps again (E1002, epd154g) keeps its partial refreshes and its ledger, and writes the picture once per wake, as before."""

    def test_wake_restores_the_baseline_from_flash_and_the_refresh_is_the_same_as_without_the_sleep(self):
        n = self.node
        n.show(rect(5, 5, 40, 30))
        steady = kinds(n.show(rect(5, 5, 40, 34)), "present")[0]      # what an awake device does with the next small change
        n.ask("cycle", "cycle")                                        # the round ends: deep sleep (the store is flushed first)
        n.boot()                                                       # the wake: a new node, the RAM is gone
        gets = n.store()["gets_fb"]
        self.assertEqual(gets, 0)
        ev = n.show(rect(5, 5, 40, 38))
        woke = kinds(ev, "present")[0]
        self.assertGreaterEqual(n.store()["gets_fb"], 1, "the baseline was read back from flash")
        self.assertEqual((woke["partial"], woke["rect"][3] <= 8), (steady["partial"], True), "same mode as before the sleep, only the new rows")

    def test_a_wake_that_refreshes_once_writes_the_picture_once(self):
        n = self.node
        n.show(rect(5, 5, 40, 30))
        n.ask("cycle", "cycle")
        s = n.store()
        self.assertEqual((s["presents"], s["puts_fb"]), (1, 1))
        n.boot()                                                       # (a third failed round in a row would draw the offline marker: two rounds are enough)
        n.show(rect(5, 5, 40, 34))
        n.ask("cycle", "cycle")
        s = n.store()
        self.assertEqual((s["presents"], s["puts_fb"]), (1, 1), "one refresh, one write per wake (as before); the ledger is stored with it")
        n.boot()
        n.ask("restore", "restore")
        self.assertGreater(n.ask("ghost", "ghost")[-1]["max"], 0, "the ledger came back with the picture")


class PowerLossBetweenTheRefreshAndTheFlush(Base):
    def test_a_power_loss_or_panic_after_the_show_returned_is_found_at_the_next_boot(self):
        n = self.node
        n.show(rect(5, 5, 40, 30))
        n.flush()                                                     # the store is the panel
        n.show(rect(20, 20, 40, 30))                                  # the refresh finished, the flush has not run: a panic, a pulled battery ...
        self.assertTrue(n.store()["pending"])
        self.assertEqual(n.store()["mark"], 1)                        # the marker was on flash before the panel moved
        n.boot()                                                      # ... the next boot
        restore = n.ask("restore", "restore")
        s = n.store()
        self.assertEqual((s["panel_unsure"], s["stale"]), (1, 1), "the stored picture is not trusted")
        self.assertEqual(n.ask("ghost", "ghost")[-1]["max"], 0xFFFF, "the debt is high")
        ev = n.show(rect(21, 21, 40, 30))
        self.assertEqual([p["partial"] for p in kinds(ev, "present")], [0], "the next refresh is a full one")
        self.assertTrue(any("behind the panel" in e["line"] for e in kinds(restore, "log")))
        self.assertEqual(n.ask("ghost", "ghost")[-1]["max"], 0)

    def test_after_that_full_refresh_and_a_flush_the_next_boot_trusts_the_store_again(self):
        n = self.node
        n.show(rect(5, 5, 40, 30))
        n.boot()                                                      # power loss: marker set, never flushed
        n.show(rect(5, 5, 40, 34))                                    # full refresh
        n.flush()
        n.boot()
        n.show(rect(5, 5, 40, 38))
        self.assertEqual([p["partial"] for p in kinds(n.show(rect(5, 5, 40, 40)), "present")], [1])


class TheTimingOfAPresentIsLogged(Base):
    def test_one_log_line_splits_the_cycle_into_diff_ghost_mark_and_pack(self):
        n = self.node
        n.proc.stdin.write("step 3\n")
        n.show(rect(5, 5, 40, 30))
        ev = n.show(rect(5, 5, 40, 34))
        lines = [e["line"] for e in kinds(ev, "log") if e["line"].startswith("epd cycle ")]
        self.assertEqual(len(lines), 1, lines)
        self.assertRegex(lines[0], r"^epd cycle diff=\d+ms plan=\d+ms mark=\d+ms \| after the refresh ghost=\d+ms pack=\d+ms$")

    def test_the_flush_logs_snapshot_and_write(self):
        n = self.node
        n.show(rect(5, 5, 40, 30))
        ev = n.ask("flush", "flush")
        lines = [e["line"] for e in kinds(ev, "log") if e["line"].startswith("epd persist:")]
        self.assertEqual(len(lines), 1, lines)
        self.assertRegex(lines[0], r"^epd persist: \d+ bytes snapshot=\d+ms write=\d+ms rc=0$")


class TheRamOutlivesThePause(unittest.TestCase):
    """A node that stays awake does not sleep between two rounds, it waits: the picture in RAM is still the one on the panel. It was read back from the store all the same, which on a board that keeps no
    picture is an empty page, and the offline marker of the third failed round put that page on the panel."""

    def rounds(self, deep):
        n = Node()
        self.addCleanup(n.close)
        n.ask("deep %d" % deep, "deep")
        n.proc.stdin.write("fail_fb 1000\n")                            # no store for the picture (this command answers nothing)
        n.boot()
        n.show(rect(10, 20, 30, 20))
        self.assertEqual(n.ask("px 20 30", "px")[-1]["v"], 1)
        presents = []
        for _ in range(4):
            presents += kinds(n.ask("cycle", "cycle"), "present")
        return n.ask("px 20 30", "px")[-1]["v"], len(presents)

    def test_the_offline_marker_goes_on_the_picture_that_is_there(self):
        self.assertEqual(self.rounds(0), (1, 1))                        # one refresh, for the marker

    def test_a_node_that_really_slept_has_only_its_store(self):
        self.assertEqual(self.rounds(1)[0], 0)


class WhoKeepsAPicture(unittest.TestCase):
    """One place decides whether the picture of a board is kept (firmware/tools/board_build.py picture_bytes): it gives the board the partition for it, and node_core writes to it. They had a rule each: a screen
    that lights itself had no partition, and node_core stored its picture all the same, in the settings partition."""

    def test_a_screen_that_lights_itself_writes_no_picture_and_no_marker(self):
        n = Node("build/fw/node-persist-lit-test")
        self.addCleanup(n.close)
        for i in range(3):
            n.show(rect(i, 0, 10, 10))
            self.assertEqual(n.flush()["pending"], 0)
        n.ask("deep 1", "deep")
        n.boot()
        n.show(rect(5, 5, 10, 10))
        n.ask("cycle", "cycle")                                   # a deep sleep: the last moment to write
        st = n.store()
        self.assertEqual((st["puts_fb"], st["puts_mark"], st["fb_len"], st["mark"]), (0, 0, -1, -1))
        self.assertGreater(st["presents"], 0)
        self.assertEqual(st["needed"], 128 * 128)                 # and no memory is held for a picture nobody keeps

    def test_what_is_stored_is_what_the_partition_is_made_for(self):
        n = Node()
        self.addCleanup(n.close)
        n.show(rect(0, 0, 10, 10))
        n.flush()
        for name, stored in (("test-epaper-mono", n.store()["fb_len"]), ("test-solo", 0)):
            board = tomllib.loads((ROOT / "tests" / "fixtures" / "boards" / (name + ".toml")).read_text(encoding="utf-8"))
            self.assertEqual(board_build.picture_bytes(board), stored, name)

    def test_the_kit_never_puts_a_picture_into_the_settings(self):
        kit = (ROOT / "firmware/idf/kit/components/ew_node_idf/ew_node_idf.c").read_text(encoding="utf-8")
        put = kit[kit.index("static int p_put("):kit.index("nvs_set_blob")]
        self.assertRegex(put, r'strcmp\(key, "fb"\) == 0\) \{[^}]*#if EW_HAS_FBSTORE\s*return fbstore_put\(buf, len\);\s*#else\s*return -1;')


if __name__ == "__main__":
    unittest.main()
