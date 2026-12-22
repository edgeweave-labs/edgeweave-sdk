"""Who holds the bytes of a blob, and that they are given back (docs/design/blob.md): the real blob.c, audio_mic.c, audio_speaker.c, camera_still.c and capture.c (tests/c/blob_test.c) on an allocator that counts.

The numbers are those of a board with a 30 second microphone: a recording reserves 960,000 bytes when it starts and the store has room for 1.5 MB and four blobs. So a reservation that is not given back
is seen at the next `start`. Every reply carries what the store accounts for (`blobs`, `held`) and what is really allocated (`blocks`, `bytes`): the two have to be the same.
"""
import json
import subprocess
import unittest

from contract import cbor
from tests.support import build

LONGEST = 960_000


class Device:
    def __init__(self):
        self.proc = subprocess.Popen([str(build("build/fw/blob-test"))], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def __call__(self, line):
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        self.now = json.loads(self.proc.stdout.readline())
        return cbor.loads(bytes.fromhex(self.now["out"])) if self.now["out"] else None

    def close(self):
        self.proc.stdin.close()
        self.proc.stdout.close()
        return self.proc.wait(timeout=10)


class Case(unittest.TestCase):
    def setUp(self):
        self.d = Device()
        self.addCleanup(lambda: self.assertEqual(self.d.close(), 0))        # 5 = something is still allocated after ew_blob_free_all

    def holds(self, blobs, size):
        n = self.d.now
        self.assertEqual((n["blobs"], n["held"], n["blocks"], n["bytes"]), (blobs, size, blobs if size else 0, size))

    def record(self, samples, fail=False):
        self.assertTrue(self.d("start")["ok"], self.d.now)
        self.holds_reservation = self.d.now["held"]
        self.d("feed %d" % samples)
        if fail:
            self.d("fail")
            self.d("step")
        r = self.d("stop")
        self.assertEqual(self.d.now["mic_open"], 0)
        return r


class BlobStore(Case):
    def test_a_blob_that_the_app_holds_cannot_be_sealed_again(self):
        """Whoever fills a blob seals it, once. Sealed again with another length its bytes would be given back under the app that holds it."""
        blob = self.record(5000)["blob"]["$blob"]
        self.d("seal %d" % blob)
        self.holds(1, 10000)
        self.assertTrue(self.d("play %d" % blob)["ok"])
        self.d("end")

    # ---- nothing was recorded
    def test_a_recording_that_fails_at_once_gives_its_reservation_back_before_stop(self):
        self.assertTrue(self.d("start")["ok"])
        self.holds(1, LONGEST)
        self.d("fail")
        self.d("step")
        self.holds(1, 0)                                       # it waits for `stop`, without a byte

    def test_a_recording_without_a_sample_has_no_blob_and_leaves_nothing(self):
        for fail in (True, False):
            with self.subTest(fail=fail):
                r = self.record(0, fail)
                self.assertEqual(r, {"ok": True, "seconds": 0.0, "samples": 0, "rate": 16000})        # contract: `blob` is optional
                self.holds(0, 0)

    def test_any_number_of_empty_recordings_leaves_the_store_open(self):
        for i in range(10):                                    # more than the four blobs of the store
            self.record(0, fail=i % 2 == 0)
        self.assertTrue(self.record(16000)["ok"])
        self.holds(1, 32000)

    # ---- a part was recorded
    def test_a_recording_that_breaks_off_keeps_what_it_has_and_gives_the_rest_back(self):
        r = self.record(5000, fail=True)
        self.assertEqual((r["blob"]["size"], r["samples"]), (10000, 5000))
        self.holds(1, 10000)
        self.assertTrue(self.d("start")["ok"])                 # and the next one has its room

    def test_one_sample_and_the_longest_recording(self):
        self.assertEqual(self.record(1)["blob"]["size"], 2)
        self.holds(1, 2)
        self.d("end")
        r = self.record(LONGEST // 2 + 777)                    # more than fits: it stops at its reservation
        self.assertEqual(r["blob"]["size"], LONGEST)
        self.holds(1, LONGEST)

    def test_a_block_that_cannot_be_made_smaller_is_still_accounted_for_in_full(self):
        self.d("noshrink 1")
        r = self.record(100)
        self.assertEqual(r["blob"]["size"], 200)
        self.holds(1, LONGEST)
        self.assertIn("not enough room", self.d("start")["error"])
        self.d("end")
        self.holds(0, 0)

    def test_an_empty_recording_is_given_back_even_when_blocks_cannot_be_made_smaller(self):
        self.d("noshrink 1")
        self.record(0, fail=True)
        self.holds(0, 0)

    # ---- the ways out that never reach a seal
    def test_no_memory_and_the_end_of_the_session_leave_nothing(self):
        self.d("nomem 1")
        self.assertEqual(self.d("start")["error"], "no_memory")
        self.holds(0, 0)
        self.d("nomem 0")
        self.d("start")
        self.d("feed 5000")
        self.d("step")
        self.d("end")                                          # while it records
        self.holds(0, 0)
        self.assertEqual(self.d.now["mic_open"], 0)
        self.d("start")
        self.d("fail")
        self.d("step")
        self.d("end")                                          # after it failed, before `stop`
        self.holds(0, 0)
        self.assertTrue(self.d("start")["ok"])

    def test_a_playback_takes_the_bytes_and_gives_them_back_when_it_is_over(self):
        r = self.record(3000)
        self.assertTrue(self.d("play %d" % r["blob"]["$blob"])["ok"])
        n = self.d.now
        self.assertEqual((n["blobs"], n["blocks"], n["bytes"]), (0, 1, 6000))        # the speaker's now, not the store's
        self.d("spk_end")
        self.d("step")
        self.holds(0, 0)

    def test_a_camera_shot_without_a_picture_or_without_room_leaves_nothing(self):
        self.d("take 0")
        self.d("step")
        self.assertEqual(self.d("get")["error"], "failed: error")
        self.holds(0, 0)
        self.d("take 2000000")                                 # more than the store may hold
        self.d("step")
        self.assertEqual(self.d("get")["error"], "failed: no_memory")
        self.holds(0, 0)
        self.d("take 5000")
        self.d("step")
        self.assertEqual(self.d("get")["bytes"], 5000)
        self.holds(1, 5000)


class TheAppActsInItsLevelEvent(Case):
    """A `level` event is a turn of the app, and what the app does in it is done when the turn returns: the recording may have been taken (stop), or be gone with its session.
    The step that delivered the event went on with the recording it had before the turn."""

    def test_stop_in_the_handler_gives_the_whole_recording(self):
        self.d("onlevel stop")
        self.assertTrue(self.d("start")["ok"])
        self.d("feed 16000")                                 # one second: one level event
        r = self.d("step")                                   # the reply to the app's stop
        self.assertEqual(self.d.now["events"], 1)
        self.assertEqual((r["ok"], r["samples"]), (True, 16000), r)
        self.holds(1, 32000)                                 # the app's blob still has its bytes
        self.assertEqual(self.d.now["mic_open"], 0)          # closed once
        self.d("onlevel 0")
        self.assertTrue(self.d("play %d" % r["blob"]["$blob"])["ok"], self.d.now)
        self.d("spk_end")
        self.d("step")
        self.holds(0, 0)

    def test_a_session_that_ends_in_the_handler_takes_the_recording_with_it(self):
        for _ in range(6):                                   # more often than the store has places
            self.d("onlevel die")
            self.assertTrue(self.d("start")["ok"], self.d.now)
            self.d("feed 16000")
            self.d("step")
            self.holds(0, 0)
            self.assertEqual(self.d.now["mic_open"], 0)
            self.d("onlevel 0")
            self.assertTrue(self.d("start")["ok"], self.d.now)   # the next app is not told that a recording is going on
            self.assertTrue(self.d("cancel")["ok"])
            self.holds(0, 0)
        self.assertTrue(self.d("screen")["ok"], self.d.now)  # and the other kinds of blob have room
        self.holds(1, self.d.now["held"])

    def test_the_longest_recording_ends_in_the_step_whose_level_event_ended_the_session(self):
        self.d("onlevel die")
        self.assertTrue(self.d("start 1")["ok"])
        self.d("feed 16000")                                 # the event and the end of the recording fall into the same step
        self.d("step")
        self.holds(0, 0)
        self.assertEqual(self.d.now["mic_open"], 0)


class APlaybackThatEndsBehindAnOverlay(Case):
    """An app that waits for `ended` to play the next clip waited for ever when the clip ran out while an overlay was open."""

    def setUp(self):
        super().setUp()
        self.d("session 7")
        self.d("hear 1")

    def clip(self):
        self.assertTrue(self.d("play %d" % self.record(3000)["blob"]["$blob"])["ok"], self.d.now)

    def test_the_app_is_told_when_it_runs_again(self):
        for how, why in (("spk_end", "done"), ("spk_cut", "preempted")):
            with self.subTest(why=why):
                before = self.d.now["events"]
                self.clip()
                self.d("session 8")
                self.d(how)
                self.assertIsNone(self.d("step"))               # not the overlay's news
                self.holds(0, 0)
                self.d("end")
                self.d("session 7")
                self.assertEqual(self.d("step"), {"why": why})
                self.assertIsNone(self.d("step"))               # once
                self.assertEqual(self.d.now["events"], before + 1)

    def test_what_the_overlay_plays_itself_is_the_overlays(self):
        self.clip()
        self.d("session 8")
        self.d("spk_end")
        self.d("step")
        self.clip()
        self.d("spk_cut")
        self.assertEqual(self.d("step"), {"why": "preempted"})
        self.d("end")
        self.d("session 7")
        self.assertEqual(self.d("step"), {"why": "done"})

    def test_old_news_does_not_end_the_next_clip(self):
        for act in ("play", "hush"):
            with self.subTest(act=act):
                self.clip()
                rec = self.record(3000)["blob"]["$blob"]
                self.d("session 8")
                self.d("spk_end")
                self.d("step")
                self.d("session 7")
                self.assertTrue(self.d("%s %d" % (act, rec))["ok"])
                self.assertIsNone(self.d("step"))
                self.d("end")

    def test_an_app_that_is_gone_is_not_told_and_neither_is_the_next(self):
        self.clip()
        self.d("session 8")
        self.d("spk_end")
        self.d("step")
        self.d("session 7")
        self.d("end")                                          # stopped without a turn (an app that is removed, the lock)
        self.assertIsNone(self.d("step"))


class TheAppActsInItsDoneEvent(Case):
    """The same for a camera shot: the driver is given back before the app is told, so what the app starts in that turn is the next shot and not the one that is about to be ended."""

    def test_the_next_shot_can_be_taken_in_the_handler_and_ends_with_a_picture(self):
        self.d("onlevel get")
        self.assertTrue(self.d("take 5000")["ok"])
        for i in range(3):
            self.assertEqual(self.d("step"), {"ok": True})     # the reply to the `take` in the handler
            self.assertEqual(self.d.now["events"], i + 1)
            got = cbor.loads(bytes.fromhex(self.d.now["got"]))
            self.assertEqual((got["ok"], got["bytes"]), (True, 5000), got)
            self.d("discard camera %d" % got["blob"]["$blob"])

    def test_a_session_that_ends_in_the_handler_leaves_the_camera_free(self):
        for _ in range(6):
            self.d("onlevel die")
            self.assertTrue(self.d("take 5000")["ok"], self.d.now)
            self.d("step")
            self.holds(0, 0)


class AnotherSessionRunsMeanwhile(Case):
    """The widget pass runs an app in the place of the home screen for a moment, an overlay for longer. What stops then is the other session: a recording, a playback or a shot belongs to the one that started it."""

    def test_a_pass_waits_for_a_recording_and_then_runs(self):
        self.d("start")
        self.d("feed 5000")
        self.d("pass")
        self.assertEqual((self.d.now["passes"], self.d.now["mic_open"]), (0, 1))
        r = self.d("stop")
        self.assertEqual((r["ok"], r.get("samples")), (True, 5000), r)
        self.d("pass")
        self.assertEqual(self.d.now["passes"], 1)
        self.holds(1, 10000)

    def test_a_pass_waits_for_a_playback_and_for_a_shot(self):
        rec = self.record(1000)["blob"]["$blob"]
        self.d("play %d" % rec)
        self.d("pass 1")
        self.assertEqual((self.d.now["passes"], self.d.now["playing"]), (0, 1))
        self.d("spk_end")
        self.d("step")
        self.d("take 5000")
        self.d("pass 1")
        self.assertEqual(self.d.now["passes"], 0)
        self.d("step")
        self.assertEqual(self.d("get")["bytes"], 5000)
        self.d("pass")
        self.assertEqual(self.d.now["passes"], 1)

    def test_what_waits_to_be_taken_is_still_there_after_a_pass(self):
        for does in range(4):                                  # also when the app of the pass asks for it, or cancels
            with self.subTest(does=does):
                self.d("start 1")
                self.d("feed 16000")
                self.d("step")                                 # as long as it may be: waits for `stop`
                self.d("take 5000")
                self.d("step")                                 # waits for `get`
                passes = self.d.now["passes"]
                r = self.d("pass %d" % does)
                self.assertEqual(self.d.now["passes"], passes + 1)
                if does >= 2:
                    self.assertEqual((r["ok"], r["error"].split(":")[0]), (False, "not_recording" if does == 2 else "not_ready"), r)
                r = self.d("stop")
                self.assertEqual((r["ok"], r.get("samples")), (True, 16000), r)
                self.assertEqual(self.d("get").get("bytes"), 5000)
                self.d("end")
                self.holds(0, 0)

    def test_an_overlay_that_closes_leaves_the_playback_of_the_app_under_it(self):
        rec = self.record(1000)["blob"]["$blob"]
        self.d("play %d" % rec)
        self.d("session 8")
        self.d("end")
        self.d("session 7")
        self.assertEqual(self.d.now["playing"], 1)
        self.d("end")
        self.assertEqual(self.d.now["playing"], 0)
        self.holds(0, 0)


class Discard(Case):
    """An app lets go of what it does not want: `discard` with the handle (every kind that hands one out), `cancel` for a recording that it has not taken yet."""

    OK = {"ok": True}

    def shot(self, size=5000):
        self.d("take %d" % size)
        self.d("step")
        return self.d("get")["blob"]["$blob"]

    def refused(self, line, code):
        before = self.d.now and (self.d.now["blobs"], self.d.now["bytes"])
        r = self.d(line)
        self.assertFalse(r["ok"], r)
        self.assertEqual(r["error"].split(":")[0], code, r)
        self.assertEqual((self.d.now["blobs"], self.d.now["bytes"]), before)          # nothing was let go

    def test_a_long_recording_that_nobody_wants_makes_room_for_the_next(self):
        rec = self.record(20 * 16000)                          # 640,000 bytes: with the 960,000 of the next reservation more than the store may hold
        self.assertEqual(self.d("start")["error"], "busy: not enough room for blobs")
        self.assertEqual(self.d("discard mic %d" % rec["blob"]["$blob"]), self.OK)
        self.holds(0, 0)
        self.assertEqual(self.record(16000)["blob"]["size"], 32000)

    def test_the_pictures_of_the_camera_and_of_the_screen_go_the_same_way(self):
        self.assertEqual(self.d("discard camera %d" % self.shot()), self.OK)
        self.holds(0, 0)
        pic = self.d("screen")
        self.assertTrue(pic["ok"], pic)
        self.assertEqual(pic["blob"]["type"], "image/1bpp")
        self.holds(1, pic["blob"]["size"])
        self.assertEqual(self.d("discard capture %d" % pic["blob"]["$blob"]), self.OK)
        self.holds(0, 0)

    def test_one_of_several_goes_and_the_others_stay(self):
        shot, rec = self.shot(), self.record(100)["blob"]["$blob"]
        self.assertEqual(self.d("discard mic %d" % rec), self.OK)
        self.holds(1, 5000)
        self.assertTrue(self.d("upload %d" % shot) is None)    # and is still whole: it may be sent

    def test_a_handle_that_was_used_or_never_was_is_no_such_blob(self):
        rec = self.record(100)["blob"]["$blob"]
        self.refused("discard mic %d" % (rec + 1), "no_such_blob")
        self.refused("discard mic 0", "no_such_blob")
        self.d("discard mic %d" % rec)
        self.refused("discard mic %d" % rec, "no_such_blob")   # twice
        rec = self.record(100)["blob"]["$blob"]
        self.d("play %d" % rec)
        self.refused("discard mic %d" % rec, "no_such_blob")   # the speaker's now: it goes on playing
        self.d("end")

    def test_only_the_session_that_holds_a_blob_may_discard_it(self):
        rec = self.record(100)["blob"]["$blob"]
        self.d("session 8")                                    # an overlay over the app
        self.refused("discard mic %d" % rec, "no_such_blob")
        self.d("session 7")
        self.assertEqual(self.d("discard mic %d" % rec), self.OK)
        self.holds(0, 0)

    def test_a_blob_that_is_being_sent_is_busy_until_the_hub_has_it(self):
        first, second = self.record(100)["blob"]["$blob"], self.shot()
        other = self.shot(300)
        self.d("upload %d %d" % (first, second))
        self.refused("discard mic %d" % first, "busy")
        self.refused("discard camera %d" % second, "busy")     # its turn has not come, but the call names it
        self.d("discard camera %d" % other)                    # the call does not name this one
        self.d("sent")
        self.refused("discard mic %d" % first, "no_such_blob")
        self.refused("discard camera %d" % second, "busy")
        self.d("sent")
        self.refused("discard camera %d" % second, "no_such_blob")

    def test_without_a_handle_nothing_goes(self):
        self.record(100)
        for kind in ("mic", "camera", "capture"):
            with self.subTest(kind=kind):
                self.refused("bare %s" % kind, "bad_args")

    def test_a_recording_that_runs_or_has_ended_by_itself_is_cancelled_without_a_stop(self):
        self.d("start")
        self.d("feed 5000")
        self.d("step")
        self.assertEqual(self.d("cancel"), self.OK)            # while it records
        self.holds(0, 0)
        self.assertEqual(self.d.now["mic_open"], 0)
        self.assertEqual(self.d("stop")["error"], "not_recording: no recording was started")
        self.d("start")
        self.d("feed %d" % (LONGEST // 2))
        self.d("step")                                         # it reached its longest: it waits for `stop`
        self.holds(1, LONGEST)
        self.assertEqual(self.d("cancel"), self.OK)
        self.holds(0, 0)
        self.assertTrue(self.d("start")["ok"])

    def test_cancel_leaves_a_recording_that_was_taken_alone(self):
        self.assertEqual(self.d("cancel"), self.OK)            # nothing to cancel is not an error
        self.record(100)
        self.assertEqual(self.d("cancel"), self.OK)
        self.holds(1, 200)


if __name__ == "__main__":
    unittest.main()
