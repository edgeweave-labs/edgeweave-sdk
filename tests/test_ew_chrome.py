"""The status bar, the title row and the banner (firmware/ew_system/chrome.c, scene_compose.c) for the size a shell gives (ew_shell.chrome).

Driven through build/fw/chrome-test (tests/c/chrome_test.c): the real chrome code on stubs, with fonts that have the line metrics of the embedded 16, 20 and 28 px fonts.
- a shell that gives nothing gets, element by element, what the code drew when 38 and 16 px were constants (tests/fixtures/chrome_default.json, recorded before the sizes became data);
- a taller bar keeps everything inside itself, nothing overlaps, and the title row, the banner, the tap areas and the app's rectangle start below it."""
import ctypes
import json
import subprocess
import unittest
from pathlib import Path

from tests.support import build
from tests.support_shell import Shell

GOLDEN = Path(__file__).parent / "fixtures" / "chrome_default.json"
BUSY = ("charging bell", "cell roaming charging bell")
TALL, TALL_PX = 46, 20


def draw(bar_h, bar_px, args):
    p = subprocess.run([str(build("build/fw/chrome-test")), str(bar_h), str(bar_px)] + args.split(), stdout=subprocess.PIPE, check=True, timeout=30)
    return json.loads(p.stdout)


def ink(i):
    return i.get("ink", [i["x"], i["y"], i["w"], i["h"]])


class ShellMirror(unittest.TestCase):
    def test_the_ctypes_mirror_of_the_shell_has_the_layout_of_the_header(self):
        p = subprocess.run([str(build("build/fw/chrome-test")), "layout"], stdout=subprocess.PIPE, check=True, timeout=30)
        want = json.loads(p.stdout)
        got = {name: getattr(Shell, name).offset for name, _ in Shell._fields_}
        self.assertEqual(dict(got, sizeof=ctypes.sizeof(Shell)), want)


class Defaults(unittest.TestCase):
    def test_a_shell_without_sizes_gets_the_bar_every_board_had(self):
        for args, want in json.loads(GOLDEN.read_text(encoding="utf-8")).items():
            with self.subTest(args):
                self.assertEqual(draw(0, 0, args), want)
                self.assertEqual(draw(38, 16, args), want)          # the defaults, written out

    def test_only_the_missing_size_is_defaulted(self):
        got = draw(TALL, 0, "bare")
        self.assertEqual(got["rect"], [0, TALL, 480, 800 - TALL])
        self.assertEqual({i["h"] for i in got["items"] if i["k"] == "mask" and i["y"] < 14}, {24})      # a line of the 16 px font


class Taller(unittest.TestCase):
    def test_everything_below_the_bar_moves_by_the_difference(self):
        d = TALL - 38
        old, new = draw(0, 0, "full charging bell back gear banner"), draw(TALL, TALL_PX, "full charging bell back gear banner")
        self.assertEqual(new["rect"], [0, old["rect"][1] + d, 480, old["rect"][3] - d])
        for k in ("gear", "back"):
            x, y, w, h = old[k]
            self.assertEqual(new[k], [x, y + d, w, h], k)
        self.assertEqual((new["bell"][1], new["bell"][3]), (0, TALL))              # the whole height of the bar answers the tap
        below = lambda s, top: [i for i in s["items"] if i["y"] >= top]
        moved = [dict(i, y=i["y"] + d, **({"ink": [i["ink"][0], i["ink"][1] + d] + i["ink"][2:]} if "ink" in i else {})) for i in below(old, 38)]
        self.assertEqual(below(new, TALL), moved)
        self.assertEqual(len(moved), 7)                                            # back, title, gear, rule; the banner's band, text, line

    def test_nothing_in_the_bar_is_cut_or_overlaps(self):
        for args in BUSY:
            with self.subTest(args):
                got = draw(TALL, TALL_PX, "bare " + args)
                white, body, rule = got["items"][0], got["items"][1:-1], got["items"][-1]
                self.assertEqual([white[k] for k in "xywh"], [0, 0, 480, TALL])
                self.assertEqual([rule[k] for k in "xywh"], [0, TALL - 2, 480, 2])
                self.assertEqual(len(body), len(draw(0, 0, "bare " + args)["items"]) - 2)
                for i in body:
                    self.assertGreaterEqual(i["y"], 0, i)
                    self.assertLessEqual(i["y"] + i["h"], TALL - 2, i)             # the whole line box, so descenders too
                    self.assertTrue(0 <= i["x"] and i["x"] + i["w"] <= 480, i)
                spans = sorted((ink(i)[0], ink(i)[0] + ink(i)[2]) for i in body if not (i["k"] == "rect" and i["f"]))      # the battery's fill is inside its frame
                for (_, end), (start, _) in zip(spans, spans[1:]):
                    self.assertGreaterEqual(start, end, spans)

    def test_the_text_is_bigger_and_the_row_stays_centred(self):
        got = draw(TALL, TALL_PX, "bare charging bell")
        texts = [i for i in got["items"] if i["k"] == "mask" and i["h"] == 30]     # a line of the 20 px font
        self.assertEqual(len(texts), 3)                                            # the time, the unread number, the charge
        content = (TALL - 2) / 2
        for i in got["items"][1:-1]:
            y, h = ink(i)[1], ink(i)[3]
            self.assertLessEqual(abs(y + h / 2 - content), 4, i)                   # the default bar's text is 3 px below the centre

    def test_the_roaming_mark_stands_on_the_line_of_the_text(self):
        for size in ((0, 0), (TALL, TALL_PX)):
            got = draw(*size, "bare cell roaming")
            mark = next(i for i in got["items"] if (i["w"], i["h"]) == (9, 9))
            time = next(i for i in got["items"] if i["x"] == 16)
            self.assertEqual(mark["y"] + 9, time["ink"][1] + time["ink"][3])

    def test_fullscreen_has_no_chrome_whatever_the_size(self):
        got = draw(TALL, TALL_PX, "fullscreen")
        self.assertEqual((got["rect"], got["items"]), ([0, 0, 480, 800], []))


if __name__ == "__main__":
    unittest.main()
