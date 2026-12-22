"""Who holds the bytes of a blob, and that they are given back (docs/design/blob.md): the real blob.c, audio_mic.c, audio_speaker.c and camera_still.c (tests/c/blob_test.c) on an allocator that counts.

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


class BlobStore(unittest.TestCase):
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


if __name__ == "__main__":
    unittest.main()
