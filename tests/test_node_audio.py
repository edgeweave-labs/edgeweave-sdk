"""audio.mic / audio.speaker streaming on node_core (lite nodes without on-device blob storage).

Driven through build/fw/node-audio-test (tests/c/node_audio_test.c): the real node_core
on a fake platform, the SDK's own fixture board with mic+speaker
(tests/fixtures/boards/test-audio.toml). The fake mic plays a deterministic
script (sample i is (i mod 32767) - 16383, so order and contiguity are checkable).
"""
import json
import subprocess
import unittest

from contract import cbor
from tests.support import build

DRIVER = "build/fw/node-audio-test"

CHUNK_SAMPLES = 1600
CHUNK_BYTES = CHUNK_SAMPLES * 2


def samples(start, n):
    return bytes(b for i in range(start, start + n) for b in
                 (((i & 0x7FFF) - 16383) & 0xFFFF).to_bytes(2, "little", signed=False))


def hexargs(**kw):
    return cbor.dumps(kw).hex()


class Node:
    """One node-audio-test process; every command answers with the JSON lines it produced."""

    def __init__(self):
        self.proc = subprocess.Popen([str(build(DRIVER))], stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, text=True)

    def ask(self, line, until="call"):
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        events = []
        while True:
            row = self.proc.stdout.readline()
            if not row:
                raise RuntimeError("node-audio-test ended (%s)" % self.proc.poll())
            e = json.loads(row)
            events.append(e)
            if e["event"] == until:
                return events

    def call(self, cap, method, **args):
        hexargs_s = cbor.dumps(args).hex() if args else "-"
        evs = self.ask("call %s %s %s" % (cap, method, hexargs_s))
        call = evs[-1]
        assert call["event"] == "call", call
        out = cbor.loads(bytes.fromhex(call["out"])) if call["out"] else {}
        pubs = [e for e in evs if e["event"] == "publish"]
        return call["rc"], out, pubs

    def tick(self, ms):
        self.proc.stdin.write("tick %d\n" % ms)
        self.proc.stdin.flush()

    def drip(self, on):
        self.proc.stdin.write("mic_drip %d\n" % (1 if on else 0))
        self.proc.stdin.flush()

    def send(self, line):
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()

    def drivers(self):
        return self.ask("drivers", until="drivers")[-1]

    def close(self):
        try:
            self.proc.stdin.write("quit\n")
            self.proc.stdin.flush()
        except BrokenPipeError:
            pass
        self.proc.wait(5)
        self.proc.stdout.close()


class AudioTests(unittest.TestCase):
    def setUp(self):
        self.n = Node()
        self.n.ask("tick 0", until="boot")
        self.addCleanup(self.n.close)

    def test_record_three_chunks_in_order(self):
        rc, out, _ = self.n.call("mic", "start", max_seconds=5)
        self.assertEqual(rc, 0)
        self.assertEqual(out, {"ok": True, "max_seconds": 5})
        want = 0
        for _ in range(3):
            rc, out, _ = self.n.call("mic", "read", timeout_ms=1000)
            self.assertEqual(rc, 0)
            self.assertEqual(out.get("ok"), True)
            self.assertEqual(out.get("pcm"), samples(want, CHUNK_SAMPLES))
            want += CHUNK_SAMPLES
        rc, out, _ = self.n.call("mic", "stop")
        self.assertEqual(rc, 0)
        self.assertEqual(out.get("ok"), True)

    def test_start_while_recording_is_busy(self):
        rc, out, _ = self.n.call("mic", "start", max_seconds=5)
        self.assertEqual(out.get("ok"), True)
        rc, out, _ = self.n.call("mic", "start", max_seconds=5)
        self.assertEqual(out, {"ok": False, "error": "busy: a recording is going on"})
        rc, out, _ = self.n.call("mic", "stop")
        self.assertEqual(out.get("ok"), True)

    def test_read_timeout_then_flow_again(self):
        self.n.call("mic", "start", max_seconds=5)
        self.n.drip(False)
        rc, out, _ = self.n.call("mic", "read", timeout_ms=100)
        self.assertEqual(out, {"ok": True, "timeout": True})
        self.n.drip(True)
        rc, out, _ = self.n.call("mic", "read", timeout_ms=100)
        self.assertEqual(out.get("pcm"), samples(0, CHUNK_SAMPLES))
        self.n.call("mic", "stop")

    def test_auto_stop_publishes_ended_and_read_refuses(self):
        self.n.call("mic", "start", max_seconds=1)
        self.n.tick(1000)
        rc, out, pubs = self.n.call("mic", "read", timeout_ms=100)
        ended = [p for p in pubs if p["cap"] == "mic" and p["data"] == "ended"]
        self.assertEqual(len(ended), 1)
        self.assertEqual(cbor.loads(bytes.fromhex(ended[0]["cbor"])), {"why": "max"})
        self.assertEqual(out, {"ok": False, "error": "not_recording: nothing was started"})
        # 自動停過的 stop 照常成功（Hub 手上的塊就是整段錄音）。
        rc, out, _ = self.n.call("mic", "stop")
        self.assertEqual(out.get("ok"), True)

    def test_level_is_published_about_once_a_second(self):
        self.n.call("mic", "start", max_seconds=5)
        self.n.tick(1200)
        rc, out, pubs = self.n.call("mic", "read", timeout_ms=100)
        self.assertEqual(out.get("ok"), True)
        levels = [p for p in pubs if p["cap"] == "mic" and p["data"] == "level"]
        self.assertEqual(len(levels), 1)
        lv = cbor.loads(bytes.fromhex(levels[0]["cbor"]))
        self.assertEqual(lv["level"], 42)
        self.assertGreaterEqual(lv["seconds"], 1.0)
        self.n.call("mic", "stop")

    def test_stop_without_start_is_not_recording(self):
        rc, out, _ = self.n.call("mic", "stop")
        self.assertEqual(out, {"ok": False, "error": "not_recording: nothing was started"})

    def test_bad_args(self):
        rc, out, _ = self.n.call("mic", "start", max_seconds=0)
        self.assertEqual(out.get("ok"), False)
        rc, out, _ = self.n.call("mic", "start", max_seconds=99999)
        self.assertEqual(out.get("ok"), False)
        rc, out, _ = self.n.call("mic", "read")
        self.assertEqual(out, {"ok": False, "error": "not_recording: nothing was started"})
        self.n.call("mic", "start", max_seconds=5)
        rc, out, _ = self.n.call("mic", "read", timeout_ms=99999)
        self.assertEqual(out.get("ok"), False)
        self.n.call("mic", "stop")

    def test_speaker_streams_chunks_in_order(self):
        rc, out, _ = self.n.call("speaker", "play", volume=80)
        self.assertEqual(rc, 0)
        self.assertEqual(out.get("ok"), True)
        for seq in range(3):
            rc, out, _ = self.n.call("speaker", "chunk", seq=seq,
                                     pcm=samples(seq * CHUNK_SAMPLES, CHUNK_SAMPLES))
            self.assertEqual(rc, 0)
            self.assertEqual(out, {"ok": True, "received": seq + 1})
        rc, out, _ = self.n.call("speaker", "stop")
        self.assertEqual(out.get("ok"), True)

    def test_speaker_chunk_out_of_order_and_busy(self):
        self.n.call("speaker", "play")
        rc, out, _ = self.n.call("speaker", "chunk", seq=0, pcm=samples(0, 10))
        self.assertEqual(out.get("ok"), True)
        rc, out, _ = self.n.call("speaker", "chunk", seq=0, pcm=samples(0, 10))
        self.assertIn("bad_seq", out.get("error", ""))
        rc, out, _ = self.n.call("speaker", "chunk", seq=1, pcm=b"")
        self.assertIn("bad_chunk", out.get("error", ""))
        rc, out, _ = self.n.call("speaker", "chunk", seq=1, pcm=b"\x00\x01\x02")
        self.assertIn("bad_chunk", out.get("error", ""))
        self.n.call("speaker", "stop")
        self.n.call("mic", "start", max_seconds=5)
        rc, out, _ = self.n.call("speaker", "chunk", seq=0, pcm=samples(0, 10))
        self.assertIn("busy", out.get("error", ""))
        rc, out, _ = self.n.call("speaker", "play")
        self.assertIn("busy", out.get("error", ""))
        self.n.call("mic", "stop")

    def test_speaker_play_with_blob_is_refused(self):
        rc, out, _ = self.n.call("speaker", "play", blob={"$blob": 7})
        self.assertIn("no_such_blob", out.get("error", ""))

    def test_speaker_volume(self):
        rc, out, _ = self.n.call("speaker", "set_volume", percent=70)
        self.assertEqual(out.get("ok"), True)
        rc, out, _ = self.n.call("speaker", "set_volume", percent=101)
        self.assertEqual(out.get("ok"), False)

    # ---- a playback has an end, and a driver that fails ends what it did (contract: SpeakerEnded, MicEnded)

    def ended(self, pubs, cap):
        return [cbor.loads(bytes.fromhex(p["cbor"]))["why"] for p in pubs if p["cap"] == cap and p["data"] == "ended"]

    def test_a_playback_without_more_chunks_ends_with_done_and_the_next_one_starts_at_zero(self):
        for seq in range(2):
            self.n.call("speaker", "chunk", seq=seq, pcm=samples(0, 10))
        self.n.tick(400)
        _, out, pubs = self.n.call("speaker", "chunk", seq=2, pcm=samples(0, 10))          # a gap that is shorter than the idle time: still the same playback
        self.assertEqual((out.get("received"), self.ended(pubs, "speaker")), (3, []))
        self.n.tick(600)
        _, out, pubs = self.n.call("speaker", "chunk", seq=0, pcm=samples(0, 10))
        self.assertEqual(self.ended(pubs, "speaker"), ["done"])
        self.assertEqual(out, {"ok": True, "received": 1})
        self.assertEqual(self.n.drivers()["spk_stops"], 1)

    def test_a_playback_that_was_stopped_reports_no_end(self):
        self.n.call("speaker", "chunk", seq=0, pcm=samples(0, 10))
        _, _, pubs = self.n.call("speaker", "stop")
        self.n.tick(5000)
        _, _, later = self.n.call("speaker", "play")
        self.assertEqual(self.ended(pubs + later, "speaker"), [])

    def test_a_speaker_that_fails_ends_the_playback_with_error(self):
        self.n.call("speaker", "chunk", seq=0, pcm=samples(0, 10))
        self.n.send("broken 1")
        _, out, pubs = self.n.call("speaker", "chunk", seq=1, pcm=samples(0, 10))
        self.assertIn("speaker_failed", out["error"])
        self.assertEqual(self.ended(pubs, "speaker"), ["error"])
        self.n.send("broken 0")
        self.assertEqual(self.n.call("speaker", "chunk", seq=0, pcm=samples(0, 10))[1], {"ok": True, "received": 1})

    def test_a_recording_takes_the_line_from_a_playback(self):
        self.n.call("speaker", "chunk", seq=0, pcm=samples(0, 10))
        _, out, pubs = self.n.call("mic", "start", max_seconds=5)
        self.assertEqual((out.get("ok"), self.ended(pubs, "speaker")), (True, ["preempted"]))
        self.assertEqual(self.n.drivers()["spk_stops"], 1)

    def test_a_microphone_that_fails_ends_the_recording_with_error(self):
        self.n.call("mic", "start", max_seconds=5)
        self.n.send("broken 1")
        _, out, pubs = self.n.call("mic", "read")
        self.assertIn("mic_failed", out["error"])
        self.assertEqual(self.ended(pubs, "mic"), ["error"])
        self.assertEqual(self.n.drivers()["mic_on"], 0)
        self.assertIn("not_recording", self.n.call("mic", "read")[1]["error"])
        self.n.send("broken 0")
        self.assertEqual(self.n.call("mic", "start", max_seconds=5)[1].get("ok"), True)

    def test_every_wait_of_the_contract_is_taken_and_the_node_never_blocks_its_link_that_long(self):
        self.n.call("mic", "start", max_seconds=5)
        self.n.drip(False)
        self.assertEqual(self.n.call("mic", "read", timeout_ms=30000)[1], {"ok": True, "timeout": True})
        self.assertEqual(self.n.drivers()["mic_waited"], 5000)
        self.assertFalse(self.n.call("mic", "read", timeout_ms=30001)[1]["ok"])

    def test_a_lost_link_closes_the_microphone_and_the_speaker(self):
        self.n.call("speaker", "chunk", seq=0, pcm=samples(0, 10))
        self.n.send("round")
        self.assertEqual(self.n.drivers()["spk_stops"], 1)
        self.n.call("mic", "start", max_seconds=3600)
        self.n.send("round")
        self.assertEqual(self.n.drivers()["mic_on"], 0)
        self.assertIn("not_recording", self.n.call("mic", "read")[1]["error"])


if __name__ == "__main__":
    unittest.main()
