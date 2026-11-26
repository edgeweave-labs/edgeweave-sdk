"""The status bar's small icons (runtime/icons/*.art) are one definition with two readers.

runtime/embed.py turns each .art file into the NULL-terminated C arrays of build/rt_embed.c (the status bar, firmware/ew_system/chrome.c) and into the built-in Lua chunk that sets
weave.icon_art (weave.ui, runtime/lua/ui.lua). What this file pins down:
- the Wi-Fi pictures are the owner's pixels (canvas SystemIcons, 2026-11-26), built here from the rules in the words of the owner, not copied from the file;
- both readers see exactly the definition (build/fw/icons-embed-test prints each consumer's rows);
- no other source file carries a second copy of an icon's rows (chrome.c and ui.lua used to).
"""
import re
import subprocess
import unittest
from pathlib import Path

from runtime import embed
from tests.support import ROOT, build

ICONS = ROOT / "runtime" / "icons"


def art(name):
    return embed.parse_art(ICONS / (name + ".art"))


def grid(w, h):
    return [["."] * w for _ in range(h)]


def rows(g):
    return ["".join(r) for r in g]


# ---- the Wi-Fi picture as the owner described it: three arcs and a dot, 16 x 13 (# is ink)
OUTER = ["....########....", "..###......###..", ".##..........##.", "##............##"]
MIDDLE = ["....########....", "...###....###...", "..##........##.."]
INNER = ["......####......", ".....##..##....."]
DOT = ["......####......", "......####......"]


def wifi(outer_dotted, middle_dotted, inner_dotted=False, diagonal=False, sleep=False):
    g = grid(22 if sleep else 16, 13)

    def put(piece, y0, dotted):
        for dy, row in enumerate(piece):
            for x, ch in enumerate(row):
                if ch == "#" and (not dotted or (x + y0 + dy) % 2 == 0):      # the dotted line: a checkerboard, ink where x + y is even
                    g[y0 + dy][x] = "#"
    put(OUTER, 0, outer_dotted)
    put(MIDDLE, 4, middle_dotted)
    put(INNER, 8, inner_dotted)
    put(DOT, 11, False)                                                         # the dot is always solid
    if diagonal:                                                                # 2 px wide, top left to bottom right
        for y in range(13):
            x0 = (36 + 26 * y) // 24
            g[y][x0] = g[y][x0 + 1] = "#"
    if sleep:                                                                   # a 5 x 5 z, one blank column to the right of the 16 wide mark
        for dy, row in enumerate(["#####", "...#.", "..#..", ".#...", "#####"]):
            for dx, ch in enumerate(row):
                if ch == "#":
                    g[dy][17 + dx] = "#"
    return rows(g)


# ---- the borrowed-network picture: NOT from the owner's canvas (NET-2/NET-3 proposed it, the owner confirms or redraws it): the good fan and a 5 x 5 arrow, one blank column to its right
ARROW = ["..#..", "...#.", "#####", "...#.", "..#.."]


def wifi_borrow():
    g = [list(r + "." + (ARROW[y] if y < 5 else "." * 5)) for y, r in enumerate(wifi(False, False))]
    return rows(g)


class WifiPictures(unittest.TestCase):
    def test_the_states_are_what_the_owner_drew_and_the_proposed_borrow_picture(self):
        a = art("wifi")
        self.assertEqual(list(a), ["good", "fair", "weak", "none", "sleep", "borrow"])
        self.assertEqual(a["borrow"], wifi_borrow())                            # three solid arcs and an arrow on the right (proposed, see above)
        self.assertEqual(a["good"], wifi(False, False))                         # three solid arcs
        self.assertEqual(a["fair"], wifi(True, False))                          # the outer arc dotted
        self.assertEqual(a["weak"], wifi(True, True))                           # the outer and the middle arc dotted
        self.assertEqual(a["none"], wifi(True, True, True, diagonal=True))      # every arc dotted and the diagonal
        self.assertEqual(a["sleep"], wifi(True, True, True, sleep=True))        # every arc dotted, no diagonal, a z on the right

    def test_sleep_and_none_are_different_pictures(self):
        a = art("wifi")
        self.assertNotEqual(a["sleep"], a["none"])
        self.assertEqual((len(a["sleep"][0]), len(a["sleep"])), (22, 13))
        self.assertEqual((len(a["borrow"][0]), len(a["borrow"])), (22, 13))
        self.assertNotEqual(a["borrow"], a["sleep"])
        self.assertEqual((len(a["none"][0]), len(a["none"])), (16, 13))

    def test_the_dot_is_solid_in_every_state(self):
        for state, r in art("wifi").items():
            self.assertEqual(r[11][6:10], "####", state)
            self.assertEqual(r[12][6:10], "####", state)


class OneDefinition(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        out = subprocess.run([str(build("build/fw/icons-embed-test"))], capture_output=True, text=True, check=True).stdout
        cls.seen = {"c": {}, "lua": {}}
        for line in out.splitlines():
            consumer, icon, state, idx, row = line.split(" ")
            cls.seen[consumer].setdefault((icon, state), {})[int(idx)] = row

    def test_the_status_bar_and_weave_ui_read_exactly_the_definition(self):
        want = {(p.stem, st): r for p in sorted(ICONS.glob("*.art")) for st, r in art(p.stem).items()}
        self.assertEqual(sorted(want), sorted(self.seen["c"]))
        for consumer in ("c", "lua"):
            self.assertEqual({k: [v[i] for i in sorted(v)] for k, v in self.seen[consumer].items()}, want, consumer)

    def test_no_other_source_carries_a_copy_of_the_rows(self):
        """Three rows of an icon in a row (as quoted strings) anywhere else mean a second copy."""
        sources = [p for d, pats in (("firmware", ("*.c", "*.h", "*.cpp")), ("runtime", ("*.lua", "*.c"))) for pat in pats for p in (ROOT / d).rglob(pat)]
        self.assertTrue(any(p.name == "chrome.c" for p in sources) and any(p.name == "ui.lua" for p in sources))
        for p in sorted(ICONS.glob("*.art")):
            for state, r in art(p.stem).items():
                key = re.compile(r'"%s"\s*,\s*"%s"\s*,\s*"%s"' % tuple(re.escape(x) for x in r[:3]))
                for src in sources:
                    self.assertIsNone(key.search(src.read_text(encoding="utf-8")), "%s has its own copy of %s/%s" % (src.relative_to(ROOT), p.stem, state))


class Embed(unittest.TestCase):
    def test_a_bad_definition_stops_the_build(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            f = Path(d) / "x.art"
            f.write_text("[a]\n##\n#\n", encoding="utf-8")                      # rows of different widths
            with self.assertRaises(SystemExit):
                embed.parse_art(f)
            f.write_text("[a]\n##\n[a]\n##\n", encoding="utf-8")                # a state twice
            with self.assertRaises(SystemExit):
                embed.parse_art(f)


if __name__ == "__main__":
    unittest.main()
